/**
   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is also distributed with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have included with MySQL.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

   Copyright (c) 2023, Shannon Data AI and/or its affiliates.

   The fundmental code for imcs. It's based on mysql executor iterators.
*/
/** The basic iterator class for IMCS. All specific iterators are all inherited
 * from this.
 */

#include "storage/rapid_engine/executor/iterators/iterator.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "my_time.h"
#include "mysql/strings/m_ctype.h"  // my_wildcmp
#include "sql/debug_sync.h"
#include "sql/field.h"
#include "sql/item.h"
#include "sql/item_cmpfunc.h"
#include "sql/item_func.h"
#include "sql/opt_trace.h"
#include "sql/sql_class.h"
#include "sql/table.h"  // TABLE
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/executor/iterators/table_scan_iterator.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/optimizer/optimizer.h"
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
void CardinalityObservation::RecordDeferredRead(size_t deferred_bytes_per_row, size_t input_rows, size_t kept_rows,
                                                bool decided, bool enabled, size_t dictionary_columns) {
  m_deferred_recorded = true;
  m_deferred_bytes_per_row = deferred_bytes_per_row;
  m_deferred_input_rows = input_rows;
  m_deferred_kept_rows = kept_rows;
  m_deferred_dictionary_columns = dictionary_columns;
  m_deferred_decided = decided;
  m_deferred_enabled = enabled;
}

void CardinalityObservation::Finish(THD *thd, const char *operator_name, size_t rows) {
  if (m_finished || m_invalid) return;

  m_finished = true;
  if (thd->is_error() || thd->killed || !thd->opt_trace.is_started()) return;

  Opt_trace_object wrapper(&thd->opt_trace);
  Opt_trace_object observation(&thd->opt_trace, "rapid_cardinality_observation");
  observation.add_alnum("operator", operator_name).add("actual_rows", static_cast<ulonglong>(rows));

  const bool valid = std::isfinite(m_estimate) && m_estimate >= 0.0;
  observation.add("estimate_known", valid);
  if (valid) {
    observation.add("estimated_rows", m_estimate);

    // Clamp both sides to one: empty results remain finite and inspectable.
    const double actual = std::max(1.0, static_cast<double>(rows));
    const double estimated = std::max(1.0, m_estimate);
    observation.add("q_error", std::max(actual, estimated) / std::min(actual, estimated));
  }

  // The two-phase read decision is the other half of what the operator did.
  if (m_deferred_recorded) {
    Opt_trace_object deferred(&thd->opt_trace, "rapid_late_materialization");
    const double observed = m_deferred_input_rows == 0 ? 0.0
                                                       : static_cast<double>(m_deferred_kept_rows) /
                                                             static_cast<double>(m_deferred_input_rows);
    const double break_even =
        m_deferred_bytes_per_row == 0
            ? 0.5
            : static_cast<double>(m_deferred_bytes_per_row) /
                  (static_cast<double>(m_deferred_bytes_per_row) + static_cast<double>(kLateSecondPassCost));
    deferred.add("enabled", m_deferred_enabled)
        .add("decided", m_deferred_decided)
        .add("deferred_bytes_per_row", static_cast<ulonglong>(m_deferred_bytes_per_row))
        .add("dictionary_columns", static_cast<ulonglong>(m_deferred_dictionary_columns))
        .add("input_rows", static_cast<ulonglong>(m_deferred_input_rows))
        .add("kept_rows", static_cast<ulonglong>(m_deferred_kept_rows))
        .add("observed_selectivity", observed)
        .add("break_even_selectivity", break_even);
  }
}

ColumnChunk::ColumnChunk(Field *mysql_fld, size_t chunk_size, ResMgmt::BoundedMemoryResource *memory)
    : m_memory(memory), m_source_fld(mysql_fld), m_current_size(0), m_chunk_size(chunk_size), m_native_slots(true) {
  if (mysql_fld) {
    m_type = mysql_fld->type();
    m_field_width = Utils::Util::normalized_length(mysql_fld);
    m_field_index = static_cast<uint16_t>(mysql_fld->field_index());
    m_table = mysql_fld->table;
    m_varlen_capable = Utils::Util::is_off_page(mysql_fld);
  }

  initialize_buffers();
}

ColumnChunk::ColumnChunk(Field *mysql_fld, size_t chunk_size, size_t field_width,
                         ResMgmt::BoundedMemoryResource *memory)
    : m_memory(memory),
      m_source_fld(mysql_fld),
      m_field_width(field_width),
      m_current_size(0),
      m_chunk_size(chunk_size),
      m_native_slots(false) {
  if (mysql_fld) {
    m_type = mysql_fld->type();
    m_field_index = static_cast<uint16_t>(mysql_fld->field_index());
    m_table = mysql_fld->table;
    // Row-image chunks still need a varlen slot for off-page columns: the
    // record image only holds a pointer to a buffer the source reuses, so the
    // payload must be copied into the chunk arena to survive the build phase.
    m_varlen_capable = Utils::Util::is_off_page(mysql_fld);
  }

  initialize_buffers();
}

ColumnChunk ColumnChunk::Deferred(Field *mysql_fld) {
  ColumnChunk chunk(mysql_fld, 0);
  chunk.defer();
  return chunk;
}

void ColumnChunk::defer() noexcept {
  m_deferred = true;
  m_current_size = 0;
  m_payload_size = 0;
  m_varlen_payloads = false;
}

size_t ColumnChunk::storage_bytes_for(size_t capacity) const noexcept {
  if (capacity == 0 || m_field_width == 0) return 0;

  if (capacity > std::numeric_limits<size_t>::max() / m_field_width) return std::numeric_limits<size_t>::max();

  const size_t data_bytes = capacity * m_field_width;
  const size_t null_bytes = (capacity + 7) / 8;
  if (data_bytes > std::numeric_limits<size_t>::max() - null_bytes - sizeof(bit_array_t))
    return std::numeric_limits<size_t>::max();

  return data_bytes + null_bytes + sizeof(bit_array_t);
}

ColumnChunk::PayloadBuffer ColumnChunk::allocate_payload(size_t capacity) {
  PayloadDeleter deleter;
  deleter.memory = m_memory;
  deleter.bytes = capacity;
  auto *data = static_cast<uchar *>(m_memory ? m_memory->try_allocate(capacity, alignof(uchar))
                                             : deleter.pool.try_allocate(capacity, alignof(uchar)));
  if (data == nullptr) return PayloadBuffer(nullptr, PayloadDeleter{});
  return PayloadBuffer(data, std::move(deleter));
}

bool ColumnChunk::ensure_payload(size_t additional) {
  if (additional == 0) return true;

  if (additional > UINT32_MAX - m_payload_size) return false;

  const size_t needed = m_payload_size + additional;
  if (needed <= m_payload_capacity) return true;

  size_t capacity = std::max<size_t>(64, m_payload_capacity);
  while (capacity < needed) {
    if (capacity > std::numeric_limits<size_t>::max() / 2) return false;

    capacity *= 2;
  }

  auto next = allocate_payload(capacity);
  if (!next) return false;

  if (m_payload_size != 0) std::memcpy(next.get(), m_payload.get(), m_payload_size);
  m_payload = std::move(next);
  m_payload_capacity = capacity;
  return true;
}

bool ColumnChunk::write_varlen_slot(size_t index, const uchar *data, size_t length, bool null) {
  if (!valid() || index >= m_chunk_size || m_field_width < 2 * sizeof(uint32_t)) return false;

  if (!null && data == nullptr && length != 0) return false;

  if (length > std::numeric_limits<uint32_t>::max()) return false;

  uchar *slot = m_cols_buffer_data + index * m_field_width;
  const uint8_t bit = static_cast<uint8_t>(1u << (index & 7));
  if (null) {
    std::memset(slot, 0, 2 * sizeof(uint32_t));
    m_null_mask_data[index >> 3] |= bit;
    return true;
  }

  if (!ensure_payload(length)) return false;

  const uint32_t offset = static_cast<uint32_t>(m_payload_size);
  if (length != 0) std::memcpy(m_payload.get() + m_payload_size, data, length);
  m_payload_size += length;
  m_null_mask_data[index >> 3] &= static_cast<uint8_t>(~bit);
  std::memset(slot, 0, m_field_width);
  std::memcpy(slot, &offset, sizeof(offset));
  const uint32_t len32 = static_cast<uint32_t>(length);
  std::memcpy(slot + sizeof(offset), &len32, sizeof(len32));
  m_varlen_payloads = true;
  return true;
}

bool ColumnChunk::add_varlen(const uchar *data, size_t length, bool null) {
  if (!m_varlen_capable || !valid()) return false;

  const size_t index = m_current_size;
  if (index >= m_chunk_size) return false;

  if (!write_varlen_slot(index, data, length, null)) return false;

  m_current_size = index + 1;
  m_varlen_payloads = true;
  return true;
}

bool ColumnChunk::set_varlen(size_t index, const uchar *data, size_t length, bool null) {
  if (!m_varlen_capable || !valid() || index >= m_current_size) return false;

  if (!write_varlen_slot(index, data, length, null)) return false;

  m_varlen_payloads = true;
  return true;
}

bool ColumnChunk::varlen_value(size_t row, const uchar **data, size_t *length) const noexcept {
  if (!m_varlen_payloads || row >= m_current_size || !m_cols_buffer || m_field_width < 2 * sizeof(uint32_t))
    return false;

  if (nullable_fast(row)) {
    *data = nullptr;
    *length = 0;
    return true;
  }

  const uchar *slot = data_fast(row);
  uint32_t offset{0}, len{0};
  std::memcpy(&offset, slot, sizeof(offset));
  std::memcpy(&len, slot + sizeof(offset), sizeof(len));
  if (static_cast<size_t>(offset) > m_payload_size || static_cast<size_t>(len) > m_payload_size - offset) return false;

  static const uchar kEmpty{0};
  *data = len == 0 ? &kEmpty : m_payload.get() + offset;
  *length = len;
  return true;
}

ColumnChunk::ColumnChunk(const ColumnChunk &other)
    : m_source_fld(nullptr),
      m_field_index(0),
      m_table(nullptr),
      m_type(MYSQL_TYPE_NULL),
      m_field_width(0),
      m_current_size(0),
      m_chunk_size(0) {
  copy_from(other);
}

// Copy assignment operator
ColumnChunk &ColumnChunk::operator=(const ColumnChunk &other) {
  if (this != &other) {
    ColumnChunk temp(other);
    swap(temp);
  }

  return *this;
}

ColumnChunk::ColumnChunk(ColumnChunk &&other) noexcept
    : m_memory(other.m_memory),
      m_source_fld(other.m_source_fld),
      m_field_index(other.m_field_index),
      m_table(other.m_table),
      m_type(other.m_type),
      m_field_width(other.m_field_width),
      m_current_size(other.m_current_size),
      m_chunk_size(other.m_chunk_size),
      m_cols_buffer(std::move(other.m_cols_buffer)),
      m_cols_buffer_data(other.m_cols_buffer_data),
      m_null_mask(std::move(other.m_null_mask)),
      m_null_mask_data(other.m_null_mask_data),
      m_reduce_mask(other.m_reduce_mask),
      m_reduction(other.m_reduction),
      m_deferred(other.m_deferred),
      m_varlen_capable(other.m_varlen_capable),
      m_varlen_payloads(other.m_varlen_payloads),
      m_native_slots(other.m_native_slots),
      m_payload(std::move(other.m_payload)),
      m_payload_size(other.m_payload_size),
      m_payload_capacity(other.m_payload_capacity) {
  other.m_source_fld = nullptr;
  other.m_type = MYSQL_TYPE_NULL;
  other.m_field_width = 0;
  other.m_field_index = 0;
  other.m_table = nullptr;
  other.m_current_size = 0;
  other.m_chunk_size = 0;
  other.m_cols_buffer_data = nullptr;
  other.m_null_mask_data = nullptr;
  other.m_reduce_mask = 0;
  other.m_reduction.reset();
  other.m_deferred = false;
  other.m_varlen_capable = false;
  other.m_varlen_payloads = false;
  other.m_native_slots = true;
  other.m_payload_size = 0;
  other.m_payload_capacity = 0;
}

ColumnChunk &ColumnChunk::operator=(ColumnChunk &&other) noexcept {
  if (this != &other) {
    ColumnChunk temp(std::move(other));
    swap(temp);
  }

  return *this;
}

void ColumnChunk::swap(ColumnChunk &other) {
  std::swap(m_memory, other.m_memory);
  std::swap(m_source_fld, other.m_source_fld);
  std::swap(m_type, other.m_type);
  std::swap(m_field_width, other.m_field_width);
  std::swap(m_field_index, other.m_field_index);
  std::swap(m_table, other.m_table);
  std::swap(m_current_size, other.m_current_size);
  std::swap(m_chunk_size, other.m_chunk_size);
  std::swap(m_cols_buffer, other.m_cols_buffer);
  std::swap(m_cols_buffer_data, other.m_cols_buffer_data);
  std::swap(m_null_mask, other.m_null_mask);
  std::swap(m_null_mask_data, other.m_null_mask_data);
  std::swap(m_reduce_mask, other.m_reduce_mask);
  std::swap(m_reduction, other.m_reduction);
  std::swap(m_deferred, other.m_deferred);
  std::swap(m_varlen_capable, other.m_varlen_capable);
  std::swap(m_varlen_payloads, other.m_varlen_payloads);
  std::swap(m_native_slots, other.m_native_slots);
  std::swap(m_payload, other.m_payload);
  std::swap(m_payload_size, other.m_payload_size);
  std::swap(m_payload_capacity, other.m_payload_capacity);
}

ColumnChunk::Buffer ColumnChunk::allocate_buffer(size_t capacity) {
  const size_t bytes = sizeof(bit_array_t) + capacity * m_field_width + (capacity + 7) / 8;
  BufferDeleter deleter;
  deleter.memory = m_memory;
  deleter.bytes = bytes;
  auto *base = static_cast<uchar *>(m_memory ? m_memory->try_allocate(bytes, alignof(bit_array_t))
                                             : deleter.pool.try_allocate(bytes, alignof(bit_array_t)));
  // An empty buffer reports the failure: valid() is false for every caller.
  if (base == nullptr) return Buffer(nullptr, BufferDeleter{});
  auto *data = base + sizeof(bit_array_t);
  new (base) bit_array_t(capacity, data + capacity * m_field_width);
  return Buffer(data, std::move(deleter));
}

bool ColumnChunk::initialize_buffers() {
  if (m_chunk_size == 0 || m_field_width == 0) {
    m_null_mask.reset();
    m_cols_buffer.reset();
    m_cols_buffer_data = nullptr;
    m_null_mask_data = nullptr;
    return true;
  }

  if (m_chunk_size > SIZE_MAX / m_field_width || m_chunk_size > SIZE_MAX - 7) return false;

  const size_t buffer_size = m_chunk_size * m_field_width;
  if (buffer_size > SIZE_MAX - (m_chunk_size + 7) / 8 - sizeof(bit_array_t)) return false;

  auto data = allocate_buffer(m_chunk_size);
  if (!data) {
    // Leave the chunk unusable rather than holding a stale shape.
    m_null_mask.reset();
    m_cols_buffer.reset();
    m_cols_buffer_data = nullptr;
    m_null_mask_data = nullptr;
    m_chunk_size = 0;
    return false;
  }

  auto *descriptor = reinterpret_cast<bit_array_t *>(data.get() - sizeof(bit_array_t));
  m_null_mask.reset();  // Destroy the old descriptor before returning its buffer.
  m_cols_buffer = std::move(data);
  m_null_mask.reset(descriptor);
  m_cols_buffer_data = m_cols_buffer.get();
  m_null_mask_data = m_null_mask->data;
  return true;
}

void ColumnChunk::copy_from(const ColumnChunk &other) {
  m_memory = other.m_memory;
  m_source_fld = other.m_source_fld;
  m_type = other.m_type;
  m_field_width = other.m_field_width;
  m_field_index = other.m_field_index;
  m_table = other.m_table;
  m_chunk_size = other.m_chunk_size;
  m_current_size = other.m_current_size;
  m_reduce_mask = other.m_reduce_mask;
  m_reduction = other.m_reduction;
  m_deferred = other.m_deferred;
  m_varlen_capable = other.m_varlen_capable;
  m_varlen_payloads = other.m_varlen_payloads;
  m_native_slots = other.m_native_slots;

  // A failed allocation leaves this copy invalid; checked by valid().
  if (!initialize_buffers()) return;

  if (other.m_payload_size != 0) {
    auto payload = allocate_payload(other.m_payload_size);
    if (!payload) return;

    std::memcpy(payload.get(), other.m_payload.get(), other.m_payload_size);
    m_payload = std::move(payload);
    m_payload_size = other.m_payload_size;
    m_payload_capacity = other.m_payload_size;
  }

  if (other.m_cols_buffer && m_cols_buffer && m_current_size != 0) {
    const size_t data_size = m_current_size * m_field_width;
    std::memcpy(m_cols_buffer.get(), other.m_cols_buffer.get(), data_size);
  }

  if (other.m_null_mask && m_null_mask && other.m_null_mask->data && m_null_mask->data && m_current_size != 0) {
    const size_t null_mask_size = (m_current_size + 7) / 8;
    std::memcpy(m_null_mask->data, other.m_null_mask->data, null_mask_size);
  }
}

bool ColumnChunk::reset(Field *mysql_fld, size_t chunk_size) {
  if ((mysql_fld == m_source_fld) && (chunk_size == m_chunk_size)) {
    // Fast path: logical reset only. append() overwrites each touched null bit.
    m_current_size = 0;
    m_payload_size = 0;
    m_varlen_payloads = false;
    m_deferred = false;
    return true;
  }

  m_source_fld = mysql_fld;
  m_chunk_size = chunk_size;
  m_native_slots = true;

  if (mysql_fld) {
    m_type = mysql_fld->type();
    m_field_width = Utils::Util::normalized_length(mysql_fld);
    m_field_index = static_cast<uint16_t>(mysql_fld->field_index());
    m_table = mysql_fld->table;
    m_varlen_capable = Utils::Util::is_off_page(mysql_fld);
  } else {
    m_type = MYSQL_TYPE_NULL;
    m_field_width = 0;
    m_field_index = 0;
    m_table = nullptr;
    m_varlen_capable = false;
  }

  m_current_size = 0;
  m_payload_size = 0;
  m_varlen_payloads = false;
  m_deferred = false;
  return initialize_buffers();  // realloc only when necessary
}

bool ColumnChunk::grow(size_t new_capacity) {
  if (new_capacity <= m_chunk_size) return true;

  if (!valid() || m_field_width == 0 || new_capacity > std::numeric_limits<size_t>::max() / m_field_width) return false;

  if (new_capacity > SIZE_MAX - 7 ||
      new_capacity * m_field_width > SIZE_MAX - (new_capacity + 7) / 8 - sizeof(bit_array_t))
    return false;

  const size_t current = m_current_size;
  auto new_buffer = allocate_buffer(new_capacity);
  if (!new_buffer) return false;

  auto *new_null_mask = reinterpret_cast<bit_array_t *>(new_buffer.get() - sizeof(bit_array_t));
  if (current > 0) {
    std::memcpy(new_buffer.get(), m_cols_buffer.get(), current * m_field_width);
    std::memcpy(new_null_mask->data, m_null_mask->data, (current + 7) / 8);
  }

  m_null_mask.reset();
  m_cols_buffer = std::move(new_buffer);
  m_null_mask.reset(new_null_mask);
  m_cols_buffer_data = m_cols_buffer.get();
  m_null_mask_data = m_null_mask->data;
  m_chunk_size = new_capacity;
  return true;
}

bool ColumnChunk::add(const uchar *data, size_t length, bool null) {
  // A chunk whose buffers could not be allocated stays unusable.
  if ((!data && !null) || !valid()) return false;

  if (m_current_size >= m_chunk_size) return false;
  const size_t actual_idx = m_current_size++;

  uchar *dest = m_cols_buffer_data + (actual_idx * m_field_width);
  const size_t byte_index = actual_idx >> 3;
  const uint8_t bit = static_cast<uint8_t>(1u << (actual_idx & 7));
  if (null) {
    // Callers append into a valid chunk, so the mask and its cached data
    // pointer are alive; the guarded bit_array_set() path is not needed here.
    m_null_mask_data[byte_index] |= bit;
  } else {
    m_null_mask_data[byte_index] &= static_cast<uint8_t>(~bit);
    // Integer-width columns dominate analytic payloads. A typed store keeps
    // the per-value copy inline instead of calling the vectorized memcpy
    // routine for 4-8 bytes (26% of one TPC-H query's cycles).
    const size_t copy_len = std::min(length, m_field_width);
    if (copy_len == m_field_width) {
      switch (m_field_width) {
        case 1:
          *dest = *data;
          return true;
        case 2: {
          uint16_t value;
          std::memcpy(&value, data, sizeof(value));
          std::memcpy(dest, &value, sizeof(value));
          return true;
        }
        case 3:
          std::memcpy(dest, data, 3);
          return true;
        case 4: {
          uint32_t value;
          std::memcpy(&value, data, sizeof(value));
          std::memcpy(dest, &value, sizeof(value));
          return true;
        }
        case 7:
          std::memcpy(dest, data, 7);
          return true;
        case 8: {
          uint64_t value;
          std::memcpy(&value, data, sizeof(value));
          std::memcpy(dest, &value, sizeof(value));
          return true;
        }
        case 16:
          std::memcpy(dest, data, 16);
          return true;
        default:
          break;
      }
    }

    if (copy_len > 0) std::memcpy(dest, data, copy_len);
    if (copy_len < m_field_width) std::memset(dest + copy_len, 0, m_field_width - copy_len);
  }

  return true;
}

bool ColumnChunk::append_from(const ColumnChunk &source, size_t source_row) {
  if (!valid() || !source.valid() || source_row >= source.size()) return false;

  if (source.width() != width() || source.table() != table() || source.field_index() != field_index()) return false;

  const bool is_null = source.nullable_fast(source_row);
  if (source.has_varlen_payloads()) {
    const uchar *payload{nullptr};
    size_t length{0};
    if (!source.varlen_value(source_row, &payload, &length)) return false;

    return add_varlen(payload, length, is_null);
  }

  const size_t index = m_current_size;
  if (index >= m_chunk_size) return false;

  // Same layout is already checked above: append the fixed-width slot without
  // repeating valid()/width/null dispatch through add().
  m_current_size = index + 1;
  const size_t byte_index = index >> 3;
  const uint8_t bit = static_cast<uint8_t>(1u << (index & 7));
  if (is_null) {
    m_null_mask_data[byte_index] |= bit;
    return true;
  }

  m_null_mask_data[byte_index] &= static_cast<uint8_t>(~bit);
  const uchar *data = source.data_fast(source_row);
  uchar *dest = m_cols_buffer_data + index * m_field_width;
  switch (m_field_width) {
    case 1:
      *dest = *data;
      return true;
    case 2: {
      uint16_t value;
      std::memcpy(&value, data, sizeof(value));
      std::memcpy(dest, &value, sizeof(value));
      return true;
    }
    case 3:
      std::memcpy(dest, data, 3);
      return true;
    case 4: {
      uint32_t value;
      std::memcpy(&value, data, sizeof(value));
      std::memcpy(dest, &value, sizeof(value));
      return true;
    }
    case 7:
      std::memcpy(dest, data, 7);
      return true;
    case 8: {
      uint64_t value;
      std::memcpy(&value, data, sizeof(value));
      std::memcpy(dest, &value, sizeof(value));
      return true;
    }
    default:
      std::memcpy(dest, data, m_field_width);
      return true;
  }
}

bool ColumnChunk::append_range_from(const ColumnChunk &source, size_t source_row, size_t count) {
  if (count == 0) return true;

  if (!valid() || !source.valid() || source.width() != width() || source.table() != table() ||
      source.field_index() != field_index())
    return false;

  if (source_row > source.size() || count > source.size() - source_row) return false;

  if (count > capacity() - m_current_size) return false;

  if (source.has_varlen_payloads()) {
    for (size_t i = 0; i < count; ++i) {
      const bool is_null = source.nullable_fast(source_row + i);
      const uchar *payload{nullptr};
      size_t length{0};
      if (!source.varlen_value(source_row + i, &payload, &length)) return false;

      if (!add_varlen(payload, length, is_null)) return false;
    }

    return true;
  }

  std::memcpy(m_cols_buffer_data + m_current_size * m_field_width,
              source.m_cols_buffer_data + source_row * m_field_width, count * m_field_width);
  // Row ranges do not align to byte boundaries in the null mask, so the bits
  // move one at a time; that is still a single pass with no data touch.
  for (size_t i = 0; i < count; ++i) {
    const size_t dst = m_current_size + i;
    const uint8_t bit = static_cast<uint8_t>(1u << (dst & 7));
    if (source.nullable_fast(source_row + i))
      m_null_mask_data[dst >> 3] |= bit;
    else
      m_null_mask_data[dst >> 3] &= static_cast<uint8_t>(~bit);
  }

  m_current_size += count;
  return true;
}

namespace {
template <typename T>
struct CopyTag {
  using type = T;
};
}  // namespace

bool ColumnChunk::append_rows_from(const ColumnChunk &source, const uint32_t *rows, size_t count) {
  if (count == 0) return true;

  if (!valid() || !source.valid() || source.width() != width()) return false;

  if (count > capacity() - m_current_size) return false;

  if (rows == nullptr && source.size() < count) return false;

  if (source.has_varlen_payloads()) {
    for (size_t i = 0; i < count; ++i) {
      const size_t source_row = rows ? rows[i] : i;
      if (source_row >= source.size()) return false;

      const bool is_null = source.nullable_fast(source_row);
      const uchar *payload{nullptr};
      size_t length{0};
      if (!source.varlen_value(source_row, &payload, &length)) return false;

      if (!add_varlen(payload, length, is_null)) return false;
    }

    return true;
  }

  const size_t start = m_current_size;
  if (rows == nullptr) {
    // Dense source range: one memcpy. The bytes behind a NULL row stay
    // unspecified, exactly as add() leaves them, because nullable_fast() gates
    // every read of this buffer.
    std::memcpy(m_cols_buffer_data + start * m_field_width, source.m_cols_buffer_data, count * m_field_width);
    const uint8_t *source_mask = source.null_mask_data();
    if ((start & 7) == 0) {
      const size_t full_bytes = count >> 3;
      const size_t tail_bits = count & 7;
      if (full_bytes != 0) std::memcpy(m_null_mask_data + (start >> 3), source_mask, full_bytes);
      if (tail_bits != 0) {
        const uint8_t mask = static_cast<uint8_t>((1u << tail_bits) - 1u);
        uint8_t &dest = m_null_mask_data[(start >> 3) + full_bytes];
        dest = static_cast<uint8_t>((dest & ~mask) | (source_mask[full_bytes] & mask));
      }
    } else {
      for (size_t i = 0; i < count; ++i) {
        const size_t index = start + i;
        const uint8_t bit = static_cast<uint8_t>(1u << (index & 7));
        const uint8_t value = source.nullable_fast(i) ? bit : uint8_t{0};
        uint8_t &dest = m_null_mask_data[index >> 3];
        dest = static_cast<uint8_t>((dest & static_cast<uint8_t>(~bit)) | value);
      }
    }

    m_current_size += count;
    return true;
  }

  // Fixed-width slots dominate join payloads. Dispatch the width once so the
  // per-row copies compile to typed loads/stores instead of libc memcpy calls.
  const auto copy_rows = [&](auto tag) -> bool {
    using T = typename decltype(tag)::type;
    for (size_t i = 0; i < count; ++i) {
      const size_t source_row = rows[i];
      if (source_row >= source.size()) return false;

      T value;
      std::memcpy(&value, source.data_fast(source_row), sizeof(T));
      const size_t index = start + i;
      uchar *dest_ptr = m_cols_buffer_data + index * m_field_width;
      std::memcpy(dest_ptr, &value, sizeof(T));
      const uint8_t bit = static_cast<uint8_t>(1u << (index & 7));
      const uint8_t null_value = source.nullable_fast(source_row) ? bit : uint8_t{0};
      uint8_t &dest_mask = m_null_mask_data[index >> 3];
      dest_mask = static_cast<uint8_t>((dest_mask & static_cast<uint8_t>(~bit)) | null_value);
    }
    return true;
  };

  bool copied{false};
  switch (m_field_width) {
    case 1:
      copied = copy_rows(CopyTag<uint8_t>{});
      break;
    case 2:
      copied = copy_rows(CopyTag<uint16_t>{});
      break;
    case 4:
      copied = copy_rows(CopyTag<uint32_t>{});
      break;
    case 8:
      copied = copy_rows(CopyTag<uint64_t>{});
      break;
    default:
      break;
  }

  if (!copied && m_field_width != 1 && m_field_width != 2 && m_field_width != 4 && m_field_width != 8) {
    for (size_t i = 0; i < count; ++i) {
      const size_t source_row = rows[i];
      if (source_row >= source.size()) return false;

      const size_t index = start + i;
      std::memcpy(m_cols_buffer_data + index * m_field_width, source.data_fast(source_row), m_field_width);
      const uint8_t bit = static_cast<uint8_t>(1u << (index & 7));
      const uint8_t null_value = source.nullable_fast(source_row) ? bit : uint8_t{0};
      uint8_t &dest_mask = m_null_mask_data[index >> 3];
      dest_mask = static_cast<uint8_t>((dest_mask & static_cast<uint8_t>(~bit)) | null_value);
    }
    copied = true;
  }

  if (!copied) return false;
  m_current_size += count;
  return true;
}

size_t ColumnChunk::count_non_null(size_t from, size_t count) const {
  if (!valid() || from > size() || count > size() - from) return 0;

  size_t non_null{0};
  for (size_t i = 0; i < count; ++i) {
    if (!nullable_fast(from + i)) ++non_null;
  }

  return non_null;
}

bool ColumnChunk::GatherRows(const uint32_t *selection, size_t count, size_t *bytes_moved) {
  if (!valid()) return count == 0;

  const size_t old_size = m_current_size;
  if (count > old_size) return false;

  if (bytes_moved != nullptr) *bytes_moved = 0;
  bool identity = count == old_size;
  for (size_t i = 0; identity && i < count; ++i) identity = selection[i] == i;
  if (identity) return true;

  for (size_t i = 0; i < count; ++i) {
    if (selection[i] >= old_size) return false;

    if (i != 0 && selection[i - 1] >= selection[i]) return false;
  }

  if (m_varlen_payloads) {
    size_t payload_used{0};
    for (size_t dst = 0; dst < count; ++dst) {
      const size_t src = selection[dst];
      const bool is_null = nullable_fast(src);
      if (is_null) {
        ShannonBase::Utils::Util::bit_array_set(m_null_mask.get(), dst);
        continue;
      }

      const uchar *slot = data_fast(src);
      uint32_t offset{0}, length{0};
      std::memcpy(&offset, slot, sizeof(offset));
      std::memcpy(&length, slot + sizeof(offset), sizeof(length));
      if (static_cast<size_t>(offset) > m_payload_size || static_cast<size_t>(length) > m_payload_size - offset)
        return false;

      const uchar *payload = m_payload.get() + offset;
      if (payload_used != offset) std::memmove(m_payload.get() + payload_used, payload, length);
      ShannonBase::Utils::Util::bit_array_reset(m_null_mask.get(), dst);
      uchar *dst_slot = m_cols_buffer_data + dst * m_field_width;
      const uint32_t new_offset = static_cast<uint32_t>(payload_used);
      std::memset(dst_slot, 0, m_field_width);
      std::memcpy(dst_slot, &new_offset, sizeof(new_offset));
      std::memcpy(dst_slot + sizeof(new_offset), &length, sizeof(length));
      payload_used += length;
      if (bytes_moved != nullptr) *bytes_moved += length;
    }

    m_payload_size = payload_used;
    m_current_size = count;
    return true;
  }

  for (size_t dst = 0; dst < count; ++dst) {
    const size_t src = selection[dst];
    const bool is_null = nullable_fast(src);
    if (is_null) {
      ShannonBase::Utils::Util::bit_array_set(m_null_mask.get(), dst);
      continue;
    }

    ShannonBase::Utils::Util::bit_array_reset(m_null_mask.get(), dst);
    if (dst != src) {
      std::memmove(m_cols_buffer_data + dst * m_field_width, m_cols_buffer_data + src * m_field_width, m_field_width);
      if (bytes_moved != nullptr) *bytes_moved += m_field_width;
    }
  }

  m_current_size = count;
  return true;
}

/**
 * @brief 10^scale as int64_t, or 0 when it does not fit (scale >= 19).
 */
static int64_t get_scale_factor(uint scale) {
  static const int64_t scale_factors[] = {
      1LL,                    // 10^0
      10LL,                   // 10^1
      100LL,                  // 10^2
      1000LL,                 // 10^3
      10000LL,                // 10^4
      100000LL,               // 10^5
      1000000LL,              // 10^6
      10000000LL,             // 10^7
      100000000LL,            // 10^8
      1000000000LL,           // 10^9
      10000000000LL,          // 10^10
      100000000000LL,         // 10^11
      1000000000000LL,        // 10^12
      10000000000000LL,       // 10^13
      100000000000000LL,      // 10^14
      1000000000000000LL,     // 10^15
      10000000000000000LL,    // 10^16
      100000000000000000LL,   // 10^17
      1000000000000000000LL,  // 10^18
  };

  if (scale < sizeof(scale_factors) / sizeof(scale_factors[0])) return scale_factors[scale];

  return 0;  // 10^scale overflows int64_t; the caller must take its scalar path.
}

/**
 * @brief Scale (decimal places) of a DECIMAL field, 0 otherwise.
 */
static inline uint get_decimal_scale(Field *field) {
  if (field && field->type() == MYSQL_TYPE_NEWDECIMAL) {
    // Field_new_decimal type provides decimals() information
    return field->decimals();
  }

  return 0;
}

/**
 * @brief Convert a scaled int64_t back to my_decimal.
 */
static void int64_to_my_decimal(int64_t val, uint scale, my_decimal *dec) {
  if (scale == 0) {
    // Simple case: no decimal places, direct conversion using MySQL API
    longlong2decimal(val, dec);
    return;
  }

  // Convert int64_t to decimal using MySQL API
  my_decimal val_dec;
  longlong2decimal(val, &val_dec);

  // Divide by scale_factor to restore original scale
  // Example: 12345 / 100 = 123.45 (with scale=2)
  my_decimal scale_factor_dec;
  int64_t scale_factor = get_scale_factor(scale);
  if (scale_factor == 0) {
    // Unreachable while callers keep scale within int64; guard anyway so an
    // unrepresentable scale cannot become a division by zero.
    *dec = val_dec;
    return;
  }

  longlong2decimal(scale_factor, &scale_factor_dec);

  // Divide using MySQL API
  decimal_div(&val_dec, &scale_factor_dec, dec, scale);
}

namespace {

constexpr size_t kIntegerSumBatchRows{4096};

inline int128_t abs_as_int128(int64_t value) {
  return value < 0 ? -static_cast<int128_t>(value) : static_cast<int128_t>(value);
}

inline bool int64_sum_overflow_safe(int64_t min_value, int64_t max_value, size_t count) {
  const int128_t bound = std::max(abs_as_int128(min_value), abs_as_int128(max_value));
  return bound * static_cast<int128_t>(count) <= static_cast<int128_t>(std::numeric_limits<int64_t>::max());
}

inline void add_decimal(my_decimal *total, const my_decimal &delta) {
  my_decimal result;
  my_decimal_add(E_DEC_FATAL_ERROR, &result, total, &delta);
  *total = result;
}

my_decimal decimal_from_scaled_int128(int128_t value, unsigned scale) {
  my_decimal result;
  if (!Utils::Decimal::ScaledToMyDecimal(value, scale, &result)) int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &result);
  return result;
}

// True when the chunk carries native scaled-decimal slots matching its field.
bool native_decimal_width(const ColumnChunk &chunk, uint8_t *width) {
  if (!chunk.holds_native_slots()) return false;

  const uint8_t native_width = Utils::Decimal::WidthForField(chunk.source_field());
  if (native_width == 0 || chunk.width() != native_width) return false;

  *width = native_width;
  return true;
}

}  // namespace

static my_decimal scalar_sum_as_decimal(const ColumnChunk &chunk, size_t row_count) {
  my_decimal total;
  int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &total);

  Field *source_field = chunk.source_field();
  if (source_field == nullptr) return total;

  for (size_t row = 0; row < row_count; ++row) {
    if (chunk.nullable(row)) continue;

    source_field->set_notnull();
    if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(source_field) != 0) {
      if (!Utils::Decimal::StoreSlotToField(source_field, chunk.data(row), chunk.width())) continue;
    } else {
      source_field->pack(const_cast<uchar *>(source_field->data_ptr()), chunk.data(row), chunk.width());
    }
    my_decimal value;
    source_field->val_decimal(&value);
    add_decimal(&total, value);
  }

  return total;
}

static my_decimal sum_integer_chunk_as_decimal(const ColumnChunk &chunk, size_t row_count) {
  my_decimal total;
  int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &total);
  if (row_count == 0 || !chunk.valid()) return total;

  Field *source_field = chunk.source_field();
  if (source_field == nullptr ||
      (source_field->type() != MYSQL_TYPE_LONG && source_field->type() != MYSQL_TYPE_LONGLONG))
    return scalar_sum_as_decimal(chunk, row_count);

  const size_t width = chunk.width();
  const uint8_t *null_mask = chunk.get_null_mask() ? chunk.get_null_mask()->data : nullptr;

  if (source_field->type() == MYSQL_TYPE_LONG && width == sizeof(int32_t)) {
    // Widen INT values before invoking the existing int64 SIMD sum. This
    // avoids the 32-bit SIMD lane overflow in Sum<int32_t>. A 4096-row batch
    // of UINT32_MAX values still fits comfortably in int64.
    std::vector<int64_t> widened(std::min(row_count, kIntegerSumBatchRows));
    for (size_t offset = 0; offset < row_count; offset += kIntegerSumBatchRows) {
      const size_t batch_rows = std::min(kIntegerSumBatchRows, row_count - offset);
      const bool is_unsigned = source_field->is_unsigned();
      for (size_t row = 0; row < batch_rows; ++row) {
        if (chunk.nullable(offset + row)) {
          widened[row] = 0;
          continue;
        }

        if (is_unsigned) {
          uint32_t value;
          memcpy(&value, chunk.data(offset + row), sizeof(value));
          widened[row] = static_cast<int64_t>(value);
        } else {
          int32_t value;
          memcpy(&value, chunk.data(offset + row), sizeof(value));
          widened[row] = static_cast<int64_t>(value);
        }
      }

      const int64_t batch_sum = Utils::SIMD::sum<int64_t>(widened.data(), nullptr, batch_rows);
      my_decimal delta;
      int64_to_my_decimal(batch_sum, 0, &delta);
      add_decimal(&total, delta);
    }

    return total;
  }

  if (source_field->type() != MYSQL_TYPE_LONGLONG || width != sizeof(int64_t))
    return scalar_sum_as_decimal(chunk, row_count);

  for (size_t offset = 0; offset < row_count; offset += kIntegerSumBatchRows) {
    const size_t batch_rows = std::min(kIntegerSumBatchRows, row_count - offset);
    const uint8_t *batch_mask = null_mask ? null_mask + offset / 8 : nullptr;
    const size_t non_null = Utils::SIMD::count_non_null(batch_mask, batch_rows);
    if (non_null == 0) continue;

    const int64_t *data = reinterpret_cast<const int64_t *>(chunk.data(offset));
    bool simd_safe{false};
    if (source_field->is_unsigned()) {
      uint64_t max_value{0};
      for (size_t row = 0; row < batch_rows; ++row) {
        if (chunk.nullable(offset + row)) continue;

        uint64_t value;
        memcpy(&value, chunk.data(offset + row), sizeof(value));
        max_value = std::max(max_value, value);
      }

      simd_safe = static_cast<int128_t>(max_value) * static_cast<int128_t>(non_null) <=
                  static_cast<int128_t>(std::numeric_limits<int64_t>::max());
    } else {
      const int64_t min_value = Utils::SIMD::min<int64_t>(data, batch_mask, batch_rows);
      const int64_t max_value = Utils::SIMD::max<int64_t>(data, batch_mask, batch_rows);
      simd_safe = int64_sum_overflow_safe(min_value, max_value, non_null);
    }

    if (simd_safe) {
      const int64_t batch_sum = Utils::SIMD::sum<int64_t>(data, batch_mask, batch_rows);
      my_decimal delta;
      int64_to_my_decimal(batch_sum, 0, &delta);
      add_decimal(&total, delta);
      continue;
    }

    // Values in this batch could overflow an int64 SIMD lane. Convert only
    // this rare batch through Field::val_decimal and accumulate in DECIMAL.
    for (size_t row = offset; row < offset + batch_rows; ++row) {
      if (chunk.nullable(row)) continue;

      source_field->set_notnull();
      if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(source_field) != 0) {
        if (!Utils::Decimal::StoreSlotToField(source_field, chunk.data(row), width)) continue;
      } else {
        source_field->pack(const_cast<uchar *>(source_field->data_ptr()), chunk.data(row), width);
      }
      my_decimal value;
      source_field->val_decimal(&value);
      add_decimal(&total, value);
    }
  }

  return total;
}

template <>
my_decimal ColumnChunk::genericSum<my_decimal>(size_t row_count) const {
  return scalar_sum_as_decimal(*this, row_count);
}

template <>
my_decimal ColumnChunk::genericMin<my_decimal>(size_t row_count) const {
  my_decimal min_val;
  bool found{false};

  Field *source_field = this->source_field();
  for (size_t i = 0; i < row_count; ++i) {
    if (nullable(i))
      source_field->set_null();
    else {
      source_field->set_notnull();
      const uchar *row_data = data(i);
      size_t data_len = width();
      if (holds_native_slots() && Utils::Decimal::WidthForField(source_field) != 0) {
        if (!Utils::Decimal::StoreSlotToField(source_field, row_data, data_len)) continue;
      } else {
        source_field->pack(const_cast<uchar *>(source_field->data_ptr()), row_data, data_len);
      }

      my_decimal val;
      source_field->val_decimal(&val);
      if (!found || decimal_cmp(&val, &min_val) < 0) {
        min_val = val;
        found = true;
      }
    }
  }

  if (!found) {
    int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &min_val);
  }

  return min_val;
}

template <>
my_decimal ColumnChunk::genericMax<my_decimal>(size_t row_count) const {
  my_decimal max_val;
  bool found{false};

  Field *source_field = this->source_field();
  for (size_t i = 0; i < row_count; ++i) {
    // Skip NULL values, process non-NULL values
    if (nullable(i))
      source_field->set_null();
    else {
      source_field->set_notnull();
      const uchar *row_data = data(i);
      size_t data_len = width();
      if (holds_native_slots() && Utils::Decimal::WidthForField(source_field) != 0) {
        if (!Utils::Decimal::StoreSlotToField(source_field, row_data, data_len)) continue;
      } else {
        source_field->pack(const_cast<uchar *>(source_field->data_ptr()), row_data, data_len);
      }
      my_decimal val;
      source_field->val_decimal(&val);
      if (!found || decimal_cmp(&val, &max_val) > 0) {
        max_val = val;
        found = true;
      }
    }
  }

  if (!found) {
    int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &max_val);
  }

  return max_val;
}

// my_decimal specialization: Sum operation.
template <>
my_decimal ColumnChunk::Sum<my_decimal>(size_t row_count) const {
  Field *source_field = this->source_field();
  if (source_field != nullptr &&
      (source_field->type() == MYSQL_TYPE_LONG || source_field->type() == MYSQL_TYPE_LONGLONG))
    return sum_integer_chunk_as_decimal(*this, row_count);

  my_decimal result;
  if (row_count == 0 || !valid() || source_field == nullptr) {
    int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &result);
    return result;
  }

  uint8_t native_width{0};
  if (native_decimal_width(*this, &native_width)) {
    int128_t sum{0};
    for (size_t i = 0; i < row_count; ++i) {
      if (nullable_fast(i)) continue;

      int128_t value{0};
      if (!Utils::Decimal::Load(data_fast(i), native_width, &value)) return genericSum<my_decimal>(row_count);

      sum += value;
    }

    return decimal_from_scaled_int128(sum, get_decimal_scale(source_field));
  }

  return genericSum<my_decimal>(row_count);
}

// my_decimal specialization: Min operation.
template <>
my_decimal ColumnChunk::Min<my_decimal>(size_t row_count) const {
  Field *source_field = this->source_field();
  my_decimal result;
  if (row_count == 0 || !valid() || source_field == nullptr) {
    int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &result);
    return result;
  }

  uint8_t native_width{0};
  if (native_decimal_width(*this, &native_width)) {
    bool found{false};
    int128_t best{0};
    for (size_t i = 0; i < row_count; ++i) {
      if (nullable_fast(i)) continue;

      int128_t value{0};
      if (!Utils::Decimal::Load(data_fast(i), native_width, &value)) return genericMin<my_decimal>(row_count);

      if (!found || value < best) {
        best = value;
        found = true;
      }
    }

    if (!found)
      int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &result);
    else
      result = decimal_from_scaled_int128(best, get_decimal_scale(source_field));
    return result;
  }

  return genericMin<my_decimal>(row_count);
}

// my_decimal specialization: Max operation.
template <>
my_decimal ColumnChunk::Max<my_decimal>(size_t row_count) const {
  Field *source_field = this->source_field();
  my_decimal result;
  if (row_count == 0 || !valid() || source_field == nullptr) {
    int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &result);
    return result;
  }

  uint8_t native_width{0};
  if (native_decimal_width(*this, &native_width)) {
    bool found{false};
    int128_t best{0};
    for (size_t i = 0; i < row_count; ++i) {
      if (nullable_fast(i)) continue;

      int128_t value{0};
      if (!Utils::Decimal::Load(data_fast(i), native_width, &value)) return genericMax<my_decimal>(row_count);

      if (!found || value > best) {
        best = value;
        found = true;
      }
    }

    if (!found)
      int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &result);
    else
      result = decimal_from_scaled_int128(best, get_decimal_scale(source_field));
    return result;
  }

  return genericMax<my_decimal>(row_count);
}

bool PushbackBatchTailShared(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row, size_t total_rows,
                             std::pmr::vector<ColumnChunk> *lookahead_chunks, size_t *lookahead_start,
                             size_t *lookahead_count, size_t *bytes_copied, ResMgmt::BoundedMemoryResource *memory) {
  if (from_row >= total_rows) return false;

  const size_t tail = total_rows - from_row;
  if (*lookahead_count != 0) {
    // The caller's unused tail precedes any rows already buffered here, so build
    // the combined buffer before committing.
    const size_t pending = *lookahead_count;
    if (tail > std::numeric_limits<size_t>::max() - pending || lookahead_chunks->size() != chunks.size()) return true;

    std::pmr::vector<ColumnChunk> merged(lookahead_chunks->get_allocator());
    if (!ShannonBase::Utils::Reserve(merged, chunks.size()))
      return AllocationError("Rapid lookahead merged descriptors allocation failed");

    size_t copied{0};
    for (size_t col = 0; col < chunks.size(); ++col) {
      const ColumnChunk &source = chunks[col];
      const ColumnChunk &old = (*lookahead_chunks)[col];
      if (source.valid() != old.valid()) return true;

      merged.emplace_back(source.valid() ? source.source_field() : nullptr, source.valid() ? tail + pending : 0,
                          source.valid() ? source.width() : 0, memory);
      if (!source.valid()) continue;

      if (source.size() < total_rows || *lookahead_start > old.size() || pending > old.size() - *lookahead_start)
        return true;

      for (size_t row = from_row; row < total_rows; ++row) {
        if (!merged.back().append_from(source, row))
          return AllocationError("Rapid lookahead merged column allocation failed");

        if (!source.nullable_fast(row)) copied += source.width();
      }

      for (size_t row = *lookahead_start; row < *lookahead_start + pending; ++row) {
        if (!merged.back().append_from(old, row))
          return AllocationError("Rapid lookahead pending column allocation failed");

        if (!old.nullable_fast(row)) copied += old.width();
      }
    }

    *lookahead_chunks = std::move(merged);
    *lookahead_start = 0;
    *lookahead_count = tail + pending;
    if (bytes_copied) *bytes_copied += copied;
    return false;
  }
  // Fast path: reuse the retained buffers when the layout is unchanged.
  bool rebuild = lookahead_chunks->size() != chunks.size();
  for (size_t idx = 0; !rebuild && idx < chunks.size(); ++idx) {
    if (chunks[idx].valid() != (*lookahead_chunks)[idx].valid()) {
      rebuild = true;
      break;
    }

    if (!chunks[idx].valid()) continue;

    rebuild = (*lookahead_chunks)[idx].capacity() < tail || (*lookahead_chunks)[idx].table() != chunks[idx].table() ||
              (*lookahead_chunks)[idx].field_index() != chunks[idx].field_index() ||
              (*lookahead_chunks)[idx].width() != chunks[idx].width();
  }

  if (rebuild) {
    lookahead_chunks->clear();
    if (!ShannonBase::Utils::Reserve(*lookahead_chunks, chunks.size()))
      return AllocationError("Rapid lookahead descriptors allocation failed");
    // Mirror the source width, not Util::normalized_length(): a chunk may hold
    // full MySQL record images (see ColumnChunk's explicit-width constructor),
    // and a narrower lookahead slot would make every append_from() below fail.
    for (const ColumnChunk &source : chunks)
      lookahead_chunks->emplace_back(source.valid() ? source.source_field() : nullptr, source.valid() ? tail : 0,
                                     source.valid() ? source.width() : 0, memory);
  } else {
    for (ColumnChunk &chunk : *lookahead_chunks) chunk.clear();
  }

  for (size_t col = 0; col < chunks.size(); ++col) {
    if (!chunks[col].valid()) continue;

    for (size_t row = from_row; row < total_rows; ++row) {
      if (!(*lookahead_chunks)[col].append_from(chunks[col], row)) {
        // Never truncate the input stream silently on allocation failure.
        *lookahead_start = 0;
        *lookahead_count = 0;
        return AllocationError("Rapid lookahead column allocation failed");
      }

      if (bytes_copied != nullptr && !chunks[col].nullable_fast(row)) *bytes_copied += chunks[col].width();
    }
  }

  *lookahead_start = 0;
  *lookahead_count = tail;
  return false;
}

}  // namespace Executor
}  // namespace ShannonBase
