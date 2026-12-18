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
#include "storage/rapid_engine/utils/decimal64.h"
#include "storage/rapid_engine/utils/utils.h"

namespace {
// Per-row cost of the second pass, in bytes: a two-phase read pays off only above
// a width / (width + cost) survival rate.
constexpr size_t kLateSecondPassCost = 16;
}  // namespace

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
    : m_memory(memory), m_source_fld(mysql_fld), m_current_size(0), m_chunk_size(chunk_size) {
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
      m_chunk_size(chunk_size) {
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

size_t ColumnChunk::memory_bytes() const noexcept {
  const size_t storage = storage_bytes_for(m_chunk_size);
  if (storage > std::numeric_limits<size_t>::max() - sizeof(*this)) return std::numeric_limits<size_t>::max();
  const size_t base = storage == 0 ? sizeof(*this) : storage + sizeof(*this);
  if (m_payload_capacity > std::numeric_limits<size_t>::max() - base) return std::numeric_limits<size_t>::max();
  return base + m_payload_capacity;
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
  if (additional > std::numeric_limits<size_t>::max() - m_payload_size) return false;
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
  static const uchar kEmpty = 0;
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

  size_t actual_idx = m_current_size++;
  if (actual_idx >= m_chunk_size) {
    --m_current_size;
    return false;
  }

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
        case 4: {
          uint32_t value;
          std::memcpy(&value, data, sizeof(value));
          std::memcpy(dest, &value, sizeof(value));
          return true;
        }
        case 8: {
          uint64_t value;
          std::memcpy(&value, data, sizeof(value));
          std::memcpy(dest, &value, sizeof(value));
          return true;
        }
        default:
          break;
      }
    }
    if (copy_len > 0) std::memcpy(dest, data, copy_len);
    if (copy_len < m_field_width) std::memset(dest + copy_len, 0, m_field_width - copy_len);
  }

  return true;
}

bool ColumnChunk::add_batch(const std::vector<std::pair<const uchar *, size_t>> &data_batch,
                            const std::vector<bool> &null_flags) {
  // A chunk whose buffers could not be allocated stays unusable.
  if ((data_batch.size() != null_flags.size()) || !valid()) return false;

  size_t batch_size = data_batch.size();
  if (batch_size == 0) return true;

  // Reserve the range [start_idx, start_idx + batch_size). ColumnChunk is single-consumer.
  size_t start_idx = m_current_size;
  if (start_idx + batch_size > m_chunk_size) return false;
  m_current_size = start_idx + batch_size;

  for (size_t i = 0; i < batch_size; ++i) {
    size_t idx = start_idx + i;

    if (null_flags[i]) {
      set_null(idx);
    } else {
      ShannonBase::Utils::Util::bit_array_reset(m_null_mask.get(), idx);
      const uchar *src_data = data_batch[i].first;
      size_t src_length = data_batch[i].second;
      if (!src_data) {
        m_current_size = start_idx;
        return false;
      }

      const size_t copy_len = std::min(src_length, m_field_width);
      uchar *dest = m_cols_buffer.get() + (idx * m_field_width);
      if (copy_len > 0) std::memcpy(dest, src_data, copy_len);
      if (copy_len < m_field_width) std::memset(dest + copy_len, 0, m_field_width - copy_len);
    }
  }

  return true;
}

bool ColumnChunk::append_from(const ColumnChunk &source, size_t source_row) {
  if (!valid() || !source.valid() || source_row >= source.size()) return false;
  if (source.width() != width() || source.table() != table() || source.field_index() != field_index()) return false;
  const bool is_null = source.nullable_fast(source_row);
  if (source.has_varlen_payloads()) {
    const uchar *payload = nullptr;
    size_t length = 0;
    if (!source.varlen_value(source_row, &payload, &length)) return false;
    return add_varlen(payload, length, is_null);
  }
  return add(is_null ? nullptr : source.data_fast(source_row), is_null ? 0 : source.width(), is_null);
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
      const uchar *payload = nullptr;
      size_t length = 0;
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
      const uchar *payload = nullptr;
      size_t length = 0;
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
  }
  for (size_t i = 0; i < count; ++i) {
    const size_t source_row = rows ? rows[i] : i;
    if (source_row >= source.size()) return false;
    const size_t index = start + i;
    if (rows != nullptr)
      std::memcpy(m_cols_buffer_data + index * m_field_width, source.data_fast(source_row), m_field_width);
    // Null bits are indexed per row on both sides, so they never move in bulk.
    const uint8_t bit = static_cast<uint8_t>(1u << (index & 7));
    if (source.nullable_fast(source_row))
      m_null_mask_data[index >> 3] |= bit;
    else
      m_null_mask_data[index >> 3] &= static_cast<uint8_t>(~bit);
  }
  m_current_size += count;
  return true;
}

size_t ColumnChunk::count_non_null(size_t from, size_t count) const {
  if (!valid() || from > size() || count > size() - from) return 0;
  size_t non_null = 0;
  for (size_t i = 0; i < count; ++i)
    if (!nullable_fast(from + i)) ++non_null;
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
    size_t payload_used = 0;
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

size_t ColumnChunk::compact() {
  if (!m_cols_buffer || !m_null_mask) return 0;

  size_t current_size = m_current_size;
  size_t write_idx = 0;

  for (size_t read_idx = 0; read_idx < current_size; ++read_idx) {
    if (!nullable(read_idx)) {
      if (write_idx != read_idx) {
        std::memcpy(mutable_data(write_idx), data(read_idx), m_field_width);
      }
      ++write_idx;
    }
  }

  m_current_size = write_idx;

  if (m_null_mask && m_null_mask->data) {
    const size_t null_mask_size = (m_chunk_size + 7) / 8;
    std::memset(m_null_mask->data, 0, null_mask_size);
  }

  return write_idx;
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
 * @brief Precision (total digits) of a DECIMAL field, 0 otherwise.
 */
static uint get_decimal_precision(Field *field) {
  if (field && field->type() == MYSQL_TYPE_NEWDECIMAL) {
    Field_new_decimal *dec_field = static_cast<Field_new_decimal *>(field);
    return dec_field->precision;
  }
  return 0;
}

/**
 * @brief True when the DECIMAL fits int64_t exactly (precision <= 18).
 */
static bool can_use_int64_for_decimal(Field *field) {
  if (!field || field->type() != MYSQL_TYPE_NEWDECIMAL) return false;

  return get_decimal_precision(field) <= 18;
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
    // Unreachable while callers stay behind can_use_int64_for_decimal(); guard
    // anyway so an unrepresentable scale cannot become a division by zero.
    *dec = val_dec;
    return;
  }
  longlong2decimal(scale_factor, &scale_factor_dec);

  // Divide using MySQL API
  decimal_div(&val_dec, &scale_factor_dec, dec, scale);
}

namespace {

constexpr size_t kIntegerSumBatchRows = 4096;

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
  char text[DECIMAL_MAX_PRECISION + 4];
  char *end = text + sizeof(text), *cursor = end;
  const bool negative = value < 0;
  uint128_t magnitude = negative ? static_cast<uint128_t>(-(value + 1)) + 1 : static_cast<uint128_t>(value);
  unsigned digits = 0;
  do {
    if (scale != 0 && digits == scale) *--cursor = '.';
    *--cursor = static_cast<char>('0' + static_cast<int>(magnitude % 10));
    magnitude /= 10;
    ++digits;
  } while (magnitude != 0 || digits <= scale);
  if (negative) *--cursor = '-';

  my_decimal result;
  if (str2my_decimal(E_DEC_FATAL_ERROR, cursor, end - cursor, &my_charset_bin, &result) > 1)
    int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &result);
  return result;
}

bool fast_decimal_layout(const ColumnChunk &chunk, Utils::Decimal64Layout *layout) {
  Field *source_field = chunk.source_field();
  if (!can_use_int64_for_decimal(source_field)) return false;
  if (!Utils::BuildDecimal64Layout(get_decimal_precision(source_field), get_decimal_scale(source_field), layout))
    return false;
  return chunk.width() == layout->total_bytes;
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
    source_field->pack(const_cast<uchar *>(source_field->data_ptr()), chunk.data(row), chunk.width());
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
    bool simd_safe = false;
    if (source_field->is_unsigned()) {
      uint64_t max_value = 0;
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
      source_field->pack(const_cast<uchar *>(source_field->data_ptr()), chunk.data(row), width);
      my_decimal value;
      source_field->val_decimal(&value);
      add_decimal(&total, value);
    }
  }
  return total;
}

template <>
my_decimal ColumnChunkOper::genericSum<my_decimal>(const ColumnChunk &chunk, size_t row_count) {
  return scalar_sum_as_decimal(chunk, row_count);
}

template <>
my_decimal ColumnChunkOper::genericMin<my_decimal>(const ColumnChunk &chunk, size_t row_count) {
  my_decimal min_val;
  bool found = false;

  Field *source_field = chunk.source_field();
  for (size_t i = 0; i < row_count; ++i) {
    if (chunk.nullable(i))
      source_field->set_null();
    else {
      source_field->set_notnull();
      const uchar *row_data = chunk.data(i);
      size_t data_len = chunk.width();
      source_field->pack(const_cast<uchar *>(source_field->data_ptr()), row_data, data_len);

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
my_decimal ColumnChunkOper::genericMax<my_decimal>(const ColumnChunk &chunk, size_t row_count) {
  my_decimal max_val;
  bool found = false;

  Field *source_field = chunk.source_field();
  for (size_t i = 0; i < row_count; ++i) {
    // Skip NULL values, process non-NULL values
    if (chunk.nullable(i))
      source_field->set_null();
    else {
      source_field->set_notnull();
      const uchar *row_data = chunk.data(i);
      size_t data_len = chunk.width();
      source_field->pack(const_cast<uchar *>(source_field->data_ptr()), row_data, data_len);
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

template <>
size_t ColumnChunkOper::genericFilter<my_decimal>(const ColumnChunk &chunk, size_t row_count,
                                                  std::function<bool(my_decimal)> predicate,
                                                  std::vector<size_t> &output_indices) {
  size_t count = 0;
  Field *source_field = chunk.source_field();

  for (size_t i = 0; i < row_count; ++i) {
    // Skip NULL values correctly
    if (chunk.nullable(i))
      source_field->set_null();
    else {
      source_field->set_notnull();
      const uchar *row_data = chunk.data(i);
      size_t data_len = chunk.width();
      source_field->pack(const_cast<uchar *>(source_field->data_ptr()), row_data, data_len);
      my_decimal val;
      source_field->val_decimal(&val);

      if (predicate(val)) {
        output_indices.push_back(i);
        count++;
      }
    }
  }
  return count;
}

/**
 * @brief my_decimal specialization: Sum operation
 */
template <>
my_decimal ColumnChunkOper::Sum<my_decimal>(const ColumnChunk &chunk, size_t row_count) {
  Field *source_field = chunk.source_field();
  if (source_field != nullptr &&
      (source_field->type() == MYSQL_TYPE_LONG || source_field->type() == MYSQL_TYPE_LONGLONG))
    return sum_integer_chunk_as_decimal(chunk, row_count);

  my_decimal result;
  if (row_count == 0 || !chunk.valid() || source_field == nullptr) {
    int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &result);
    return result;
  }

  Utils::Decimal64Layout layout;
  if (fast_decimal_layout(chunk, &layout)) {
    int128_t sum = 0;
    for (size_t i = 0; i < row_count; ++i) {
      if (chunk.nullable_fast(i)) continue;
      int64_t value;
      if (!Utils::DecodePackedDecimal64(chunk.data_fast(i), layout, &value))
        return genericSum<my_decimal>(chunk, row_count);
      sum += value;
    }
    return decimal_from_scaled_int128(sum, get_decimal_scale(source_field));
  }

  return genericSum<my_decimal>(chunk, row_count);
}

/**
 * @brief my_decimal specialization: Min operation
 */
template <>
my_decimal ColumnChunkOper::Min<my_decimal>(const ColumnChunk &chunk, size_t row_count) {
  Field *source_field = chunk.source_field();
  my_decimal result;
  if (row_count == 0 || !chunk.valid() || source_field == nullptr) {
    int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &result);
    return result;
  }

  Utils::Decimal64Layout layout;
  if (fast_decimal_layout(chunk, &layout)) {
    bool found = false;
    int64_t best = 0;
    for (size_t i = 0; i < row_count; ++i) {
      if (chunk.nullable_fast(i)) continue;
      int64_t value;
      if (!Utils::DecodePackedDecimal64(chunk.data_fast(i), layout, &value))
        return genericMin<my_decimal>(chunk, row_count);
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

  return genericMin<my_decimal>(chunk, row_count);
}

/**
 * @brief my_decimal specialization: Max operation
 */
template <>
my_decimal ColumnChunkOper::Max<my_decimal>(const ColumnChunk &chunk, size_t row_count) {
  Field *source_field = chunk.source_field();
  my_decimal result;
  if (row_count == 0 || !chunk.valid() || source_field == nullptr) {
    int2my_decimal(E_DEC_FATAL_ERROR, 0, false, &result);
    return result;
  }

  Utils::Decimal64Layout layout;
  if (fast_decimal_layout(chunk, &layout)) {
    bool found = false;
    int64_t best = 0;
    for (size_t i = 0; i < row_count; ++i) {
      if (chunk.nullable_fast(i)) continue;
      int64_t value;
      if (!Utils::DecodePackedDecimal64(chunk.data_fast(i), layout, &value))
        return genericMax<my_decimal>(chunk, row_count);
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

  return genericMax<my_decimal>(chunk, row_count);
}

/**
 * @brief my_decimal specialization: Filter operation
 */
template <>
size_t ColumnChunkOper::Filter<my_decimal>(const ColumnChunk &chunk, size_t row_count,
                                           std::function<bool(my_decimal)> predicate,
                                           std::vector<size_t> &output_indices) {
  // Filter operation for my_decimal is not suitable for direct SIMD, use scalar implementation
  return genericFilter<my_decimal>(chunk, row_count, predicate, output_indices);
}

/**
 * @brief my_decimal specialization: Average operation
 */
template <>
double ColumnChunkOper::Average<my_decimal>(const ColumnChunk &chunk, size_t row_count) {
  my_decimal sum = Sum<my_decimal>(chunk, row_count);
  size_t non_null_count = CountNonNull(chunk, row_count);

  if (non_null_count == 0) return 0.0;

  // Convert my_decimal to double using MySQL API
  double sum_val = 0.0;
  decimal2double(&sum, &sum_val);

  return sum_val / non_null_count;
}

VectorizedFilterIterator::VectorizedFilterIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source,
                                                   Item *condition, double estimated_rows)
    : RowIterator(thd),
      m_reservation(
          ResMgmt::reserve_query_memory(thd, ResMgmt::QueryMemoryOperator::kBatchTransport,
                                        std::min<size_t>(Utils::Util::hash_join_memory_budget(thd), 256 * 1024))),
      m_memory(m_reservation.bytes()),
      m_source(std::move(source)),
      m_condition(condition),
      m_condition_fields(&m_memory),
      m_condition_chunk_map(&m_memory),
      m_condition_decode(&m_memory),
      m_selection(&m_memory),
      m_input_selection(&m_memory),
      m_null_tables(&m_memory),
      m_batch_nulls(&m_memory),
      m_lookahead_nulls(&m_memory),
      m_simd_selection(&m_memory),
      m_lookahead_chunks(&m_memory),
      m_cardinality(estimated_rows) {}

bool VectorizedFilterIterator::CollectConditionFields() {
  m_condition_fields.clear();
  if (m_condition == nullptr) return false;
  bool failed = false;
  WalkItem(m_condition, enum_walk::POSTFIX, [this, &failed](Item *item) -> bool {
    if (item == nullptr || item->type() != Item::FIELD_ITEM) return false;
    Field *field = down_cast<Item_field *>(item)->field;
    if (field != nullptr &&
        std::find(m_condition_fields.begin(), m_condition_fields.end(), field) == m_condition_fields.end()) {
      if (!ShannonBase::Utils::Grow(m_condition_fields, m_condition_fields.size() + 1)) {
        failed = true;
        return true;
      }
      m_condition_fields.push_back(field);
    }
    return false;
  });
  return failed;
}

void VectorizedFilterIterator::CompileDictionaryPredicate(Item *condition, bool like_only) {
  if (!condition || m_dictionary_predicate || condition->is_non_deterministic()) return;
  if (condition->type() == Item::COND_ITEM) {
    auto *cond = down_cast<Item_cond *>(condition);
    if (cond->functype() != Item_func::COND_AND_FUNC) return;
    List_iterator<Item> children(*cond->argument_list());
    while (Item *child = children++) {
      CompileDictionaryPredicate(child, like_only);
      if (m_dictionary_predicate) return;
    }
    return;
  }
  if (condition->type() != Item::FUNC_ITEM) return;
  auto *func = down_cast<Item_func *>(condition);
  auto *match = func;
  if (func->functype() == Item_func::NOT_FUNC) {
    if (func->argument_count() != 1 || func->arguments()[0]->type() != Item::FUNC_ITEM) return;
    match = down_cast<Item_func *>(func->arguments()[0]);
    if (match->functype() != Item_func::LIKE_FUNC) return;
  }
  if (like_only && match->functype() != Item_func::LIKE_FUNC) return;
  switch (match->functype()) {
    case Item_func::LIKE_FUNC:
    case Item_func::EQ_FUNC:
    case Item_func::NE_FUNC:
    case Item_func::LT_FUNC:
    case Item_func::LE_FUNC:
    case Item_func::GT_FUNC:
    case Item_func::GE_FUNC:
      break;
    default:
      return;
  }
  if (match->argument_count() < 2) return;
  Field *field = nullptr;
  for (uint i = 0; i < 2; ++i) {
    Item *arg = match->arguments()[i]->real_item();
    if (arg->type() == Item::FIELD_ITEM) field = down_cast<Item_field *>(arg)->field;
  }
  if (!field || !Utils::Util::is_string(field->type()) || !Dictionary(field)) return;
  auto predicate = Optimizer::Optimizer::convert_item_to_predicate(thd(), condition);
  if (!predicate || predicate->is_compound() || !Optimizer::Utils::is_storage_index_predicate_safe(predicate.get()))
    return;
  m_dictionary_predicate = std::move(predicate);
  m_dictionary_field = field;
  m_dictionary_residual = condition != m_condition;
}

bool VectorizedFilterIterator::EvaluateDictionaryPredicateBatch(const std::pmr::vector<ColumnChunk> &chunks,
                                                                size_t rows) {
  if (!m_dictionary_predicate) return false;
  const ColumnChunk *column = nullptr;
  for (const auto &chunk : chunks)
    if (chunk.valid() && chunk.source_field() == m_dictionary_field) column = &chunk;
  if (!column || column->width() != sizeof(uint32_t)) return false;
  if (!m_dictionary_cache) m_dictionary_cache = Dictionary(m_dictionary_field);
  const auto &dictionary = m_dictionary_cache;
  if (!dictionary) return false;
  auto *predicate = static_cast<Imcs::Simple_Predicate *>(m_dictionary_predicate.get());
  std::shared_ptr<const std::vector<uint8_t>> mask;
  const size_t max_mask_entries = m_filter_invocations > 1 ? (size_t{1} << 20) : (size_t{1} << 16);
  if (dictionary->size() <= max_mask_entries) {
    const uint64_t generation = dictionary->generation();
    if (m_dictionary_mask_source != dictionary || m_dictionary_mask_generation != generation) {
      m_dictionary_mask = predicate->dictionary_mask(dictionary, max_mask_entries);
      m_dictionary_mask_source = dictionary;
      m_dictionary_mask_generation = generation;
    }
    mask = m_dictionary_mask;
  }
  m_selection.clear();
  if (!ShannonBase::Utils::Reserve(m_selection, rows)) {
    AllocationError("Rapid dictionary predicate selection allocation failed");
    return false;
  }
  size_t masked = 0, scalar = 0;
  for (size_t logical = 0; logical < rows; ++logical) {
    const size_t row = m_input_selection.empty() ? logical : m_input_selection[logical];
    if (column->nullable_fast(row)) continue;
    uint32_t id;
    std::memcpy(&id, column->data_fast(row), sizeof(id));
    bool matched;
    if (mask && id < mask->size()) {
      ++masked;
      matched = (*mask)[id];
    } else {
      ++scalar;
      const std::string_view borrowed = dictionary->get_view(id);
      if (borrowed.data() != nullptr) {
        matched = predicate->evaluate(reinterpret_cast<const uchar *>(borrowed.data()), borrowed.size()) ==
                  Imcs::TruthValue::TRUE_VALUE;
      } else {
        const auto length = dictionary->get(id, m_condition_decode.data(), m_condition_decode.size());
        if (!length) {
          AllocationError("Rapid dictionary predicate could not decode a value");
          return false;
        }
        matched = predicate->evaluate(reinterpret_cast<const uchar *>(m_condition_decode.data()), *length) ==
                  Imcs::TruthValue::TRUE_VALUE;
      }
    }
    if (matched) m_selection.push_back(row);
  }
  if (predicate->has_mysql_like()) {
    RAPID_COUNT(query_like_mask_rows_total, masked);
    RAPID_COUNT(query_like_scalar_rows_total, scalar);
    RAPID_COUNT(query_vectorized_like_rows_total, rows);
  } else {
    RAPID_COUNT(query_dictionary_predicate_rows_total, masked);
  }
  if (m_dictionary_residual) {
    const size_t candidates = m_selection.size();
    size_t kept = 0;
    for (uint32_t row : m_selection) {
      if (MaterializeConditionRow(chunks, row)) {
        AllocationError("Rapid dictionary predicate could not restore residual fields");
        return false;
      }
      const bool matched = m_condition->val_int() != 0 && !m_condition->null_value;
      if (thd()->is_error()) return false;
      if (matched) m_selection[kept++] = row;
    }
    m_selection.resize(kept);
    m_stats.scalar_fallback_rows += candidates;
    RAPID_COUNT(query_scalar_expression_rows_total, candidates);
  }
  return true;
}

void VectorizedFilterIterator::CompileSimplePredicate() {
  m_simple_predicate = SimplePredicate{};
  if (m_condition == nullptr || m_condition->type() != Item::FUNC_ITEM) return;

  auto *func = down_cast<Item_func *>(m_condition);
  if (func->argument_count() != 2) return;

  SimplePredicateOp op = SimplePredicateOp::NONE;
  switch (func->functype()) {
    case Item_func::EQ_FUNC:
      op = SimplePredicateOp::EQ;
      break;
    case Item_func::NE_FUNC:
      op = SimplePredicateOp::NE;
      break;
    case Item_func::LT_FUNC:
      op = SimplePredicateOp::LT;
      break;
    case Item_func::LE_FUNC:
      op = SimplePredicateOp::LE;
      break;
    case Item_func::GT_FUNC:
      op = SimplePredicateOp::GT;
      break;
    case Item_func::GE_FUNC:
      op = SimplePredicateOp::GE;
      break;
    default:
      return;
  }

  Item *left = func->arguments()[0]->real_item();
  Item *right = func->arguments()[1]->real_item();
  Item_field *field_item = nullptr;
  Item *constant = nullptr;
  bool reversed = false;
  if (left->type() == Item::FIELD_ITEM && right->const_item()) {
    field_item = down_cast<Item_field *>(left);
    constant = right;
  } else if (right->type() == Item::FIELD_ITEM && left->const_item()) {
    field_item = down_cast<Item_field *>(right);
    constant = left;
    reversed = true;
  } else {
    return;
  }

  Field *field = field_item->field;
  if (field == nullptr || field->is_unsigned()) return;
  if (field->type() != MYSQL_TYPE_LONG && field->type() != MYSQL_TYPE_LONGLONG) return;

  // Do not guess MySQL coercion for string/decimal/temporal constants. Those
  // stay on Item::val_int() row semantics; the fast kernel is intentionally
  // limited to an integer field compared with an integer constant.
  switch (constant->data_type()) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG:
    case MYSQL_TYPE_YEAR:
      break;
    default:
      return;
  }

  const longlong constant_value = constant->val_int();
  if (constant->null_value || constant->unsigned_flag || thd()->is_error()) return;

  if (reversed) {
    switch (op) {
      case SimplePredicateOp::LT:
        op = SimplePredicateOp::GT;
        break;
      case SimplePredicateOp::LE:
        op = SimplePredicateOp::GE;
        break;
      case SimplePredicateOp::GT:
        op = SimplePredicateOp::LT;
        break;
      case SimplePredicateOp::GE:
        op = SimplePredicateOp::LE;
        break;
      default:
        break;
    }
  }

  m_simple_predicate.op = op;
  m_simple_predicate.field = field;
  m_simple_predicate.integer_constant = constant_value;
  m_simple_predicate.valid = true;
}

bool VectorizedFilterIterator::EvaluateSimplePredicateBatch(const std::pmr::vector<ColumnChunk> &chunks, size_t rows) {
  if (!m_simple_predicate.valid || m_simple_predicate.chunk_idx >= chunks.size()) return false;
  const ColumnChunk &chunk = chunks[m_simple_predicate.chunk_idx];
  if (!chunk.valid() || rows > chunk.size()) return false;

  m_selection.clear();
  if (!ShannonBase::Utils::Reserve(m_selection, rows) || !ShannonBase::Utils::Reserve(m_simd_selection, rows)) {
    AllocationError("Rapid filter selection allocation failed");
    return false;
  }
  Utils::SIMD::CompareOp op;
  switch (m_simple_predicate.op) {
    case SimplePredicateOp::EQ:
      op = Utils::SIMD::CompareOp::EQ;
      break;
    case SimplePredicateOp::NE:
      op = Utils::SIMD::CompareOp::NE;
      break;
    case SimplePredicateOp::LT:
      op = Utils::SIMD::CompareOp::LT;
      break;
    case SimplePredicateOp::LE:
      op = Utils::SIMD::CompareOp::LE;
      break;
    case SimplePredicateOp::GT:
      op = Utils::SIMD::CompareOp::GT;
      break;
    case SimplePredicateOp::GE:
      op = Utils::SIMD::CompareOp::GE;
      break;
    default:
      return false;
  }

  if (!m_input_selection.empty()) {
    const bool int32 = m_simple_predicate.field->type() == MYSQL_TYPE_LONG && chunk.width() == sizeof(int32_t);
    const bool int64 = m_simple_predicate.field->type() == MYSQL_TYPE_LONGLONG && chunk.width() == sizeof(int64_t);
    if (!int32 && !int64) return false;
    for (uint32_t physical : m_input_selection) {
      if (chunk.nullable_fast(physical)) continue;
      int64_t value;
      if (int32) {
        int32_t raw;
        std::memcpy(&raw, chunk.data_fast(physical), sizeof(raw));
        value = raw;
      } else
        std::memcpy(&value, chunk.data_fast(physical), sizeof(value));
      if (Utils::SIMD::compare_scalar<int64_t>(value, m_simple_predicate.integer_constant, op))
        m_selection.push_back(physical);
    }
    m_stats.scalar_fallback_rows += rows;
    return true;
  }
  if (m_simple_predicate.field->type() == MYSQL_TYPE_LONG && chunk.width() == sizeof(int32_t)) {
    if (m_simple_predicate.integer_constant < std::numeric_limits<int32_t>::min() ||
        m_simple_predicate.integer_constant > std::numeric_limits<int32_t>::max())
      return false;
    m_simd_selection.clear();
    const auto *data = reinterpret_cast<const int32_t *>(chunk.data_fast(0));
    Kernels::FilterCompareInt32(data, chunk.get_null_mask()->data, rows,
                                static_cast<int32_t>(m_simple_predicate.integer_constant), op, m_simd_selection);
    if (!ShannonBase::Utils::Reserve(m_selection, m_simd_selection.size())) return false;
    for (size_t row : m_simd_selection) m_selection.push_back(static_cast<uint32_t>(row));
  } else if (m_simple_predicate.field->type() == MYSQL_TYPE_LONGLONG && chunk.width() == sizeof(int64_t)) {
    m_simd_selection.clear();
    const auto *data = reinterpret_cast<const int64_t *>(chunk.data_fast(0));
    Kernels::FilterCompareInt64(data, chunk.get_null_mask()->data, rows,
                                static_cast<int64_t>(m_simple_predicate.integer_constant), op, m_simd_selection);
    if (!ShannonBase::Utils::Reserve(m_selection, m_simd_selection.size())) return false;
    for (size_t row : m_simd_selection) m_selection.push_back(static_cast<uint32_t>(row));
  } else {
    return false;
  }

  if (Kernels::CompareUsesSimd(m_simple_predicate.field->type() == MYSQL_TYPE_LONG, op))
    m_stats.simd_rows += rows;
  else
    m_stats.scalar_fallback_rows += rows;
  return true;
}

VectorizedFilterIterator::FilterParallelSource::FilterParallelSource(ResMgmt::BoundedMemoryResource *memory)
    : programs(memory) {}

bool VectorizedFilterIterator::FilterParallelSource::Compile(Item *condition) {
  if (!condition || condition->is_non_deterministic()) return false;
  if (condition->type() == Item::COND_ITEM &&
      down_cast<Item_cond *>(condition)->functype() == Item_func::COND_AND_FUNC) {
    for (Item &part : *down_cast<Item_cond *>(condition)->argument_list())
      if (!Compile(&part)) return false;
    return true;
  }
  programs.emplace_back(programs.get_allocator().resource());
  return programs.back().Compile(condition);
}

size_t VectorizedFilterIterator::FilterParallelSource::tasks() const { return child->tasks(); }

void VectorizedFilterIterator::FilterParallelSource::CommitStats() { child->CommitStats(); }

size_t VectorizedFilterIterator::FilterParallelSource::extra_scratch_bytes() const {
  size_t bytes = child->extra_scratch_bytes() + 64 * 1024;
  for (const auto &program : programs) bytes += program.row_bytes() * 1024 + 4096;
  return bytes;
}

bool VectorizedFilterIterator::FilterParallelSource::needs_serial_retry() const {
  return Morsel::ParallelSource::needs_serial_retry() || retry.load() || child->needs_serial_retry();
}

bool VectorizedFilterIterator::FilterParallelSource::ExecuteImpl(THD *worker, ResMgmt::BoundedMemoryResource *memory,
                                                                 const std::atomic<bool> &cancelled,
                                                                 const Consumer &consume) {
  std::pmr::vector<VectorizedExpression> expressions(memory);
  for (const auto &program : programs) {
    expressions.emplace_back(memory);
    if (!expressions.back().CopyProgram(program)) return true;
  }
  std::pmr::vector<uint32_t> kept(memory);
  return child->Execute(worker, memory, cancelled,
                        [&](const std::pmr::vector<ColumnChunk> &chunks, size_t rows,
                            const std::pmr::vector<uint32_t> &selection, const std::pmr::vector<uint64_t> &ordinals) {
                          const size_t count = selection.empty() ? rows : selection.size();
                          for (auto &expression : expressions)
                            if (!expression.Evaluate(chunks, count, &selection)) {
                              retry.store(true);
                              return true;
                            }
                          kept.clear();
                          for (size_t i = 0; i < count; ++i) {
                            bool matches = true;
                            for (const auto &expression : expressions) matches &= expression.Matches(i);
                            if (matches) kept.push_back(selection.empty() ? i : selection[i]);
                          }
                          return !kept.empty() && consume(chunks, rows, kept, ordinals);
                        });
}

std::unique_ptr<Morsel::ParallelSource> VectorizedFilterIterator::CreateParallelSource(
    ResMgmt::BoundedMemoryResource *memory, const std::pmr::vector<Field *> &fields) {
  if (!m_batch_source || m_stats.rows_in != 0 || m_lookahead_count != 0) return {};
  for (auto *field : m_condition_fields)
    if (std::find(fields.begin(), fields.end(), field) == fields.end()) return {};
  auto source = std::make_unique<FilterParallelSource>(memory);
  if (!source->Compile(m_condition)) return {};
  source->child = m_batch_source->CreateParallelSource(memory, fields);
  return source->child ? std::move(source) : nullptr;
}

bool VectorizedFilterIterator::Init() {
  if (m_filter_invocations < 2) ++m_filter_invocations;
  m_cardinality.Reset();
  m_replayed_row = false;
  DBUG_EXECUTE_IF("rapid_iterator_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid iterator allocation failure");
    return true;
  });

  // Buffered rows and scratch buffers never survive an execution.
  m_lookahead_start = 0;
  m_lookahead_count = 0;
  for (ColumnChunk &chunk : m_lookahead_chunks) chunk.clear();
  m_condition_chunk_map.clear();
  m_selection.clear();
  m_input_selection.clear();
  m_batch_nulls.clear();
  m_lookahead_nulls.clear();
  m_simd_selection.clear();

  m_stats = VectorizedOperatorStats{};
  // A re-Init must not inherit the previous execution's two-phase decision.
  m_late_input_rows = 0;
  m_late_kept_rows = 0;
  m_late_width = 0;
  m_late_dictionary_columns = 0;
  m_late_decided = false;
  m_late_disabled = false;

  if (m_source->Init()) return true;

  m_batch_source = dynamic_cast<BatchReadable *>(m_source.get());
  if (m_batch_source == nullptr) m_batch_source = dynamic_cast<BatchReadable *>(m_source->real_iterator());
  // Implementing BatchReadable does not mean this execution can serve a batch.
  if (m_batch_source != nullptr && !m_batch_source->SupportsBatchRead()) m_batch_source = nullptr;
  // A nested-loop inner filter is Init()ed once per outer row. Its condition,
  // fields and dictionary source do not change, so compile them only once.
  const bool cacheable = m_condition == nullptr || !m_condition->is_non_deterministic();
  const bool need_compile =
      !cacheable || !m_condition_compiled || m_compiled_condition != m_condition || m_compiled_source != m_batch_source;
  if (need_compile) {
    if (m_batch_source && (!m_reservation || CollectConditionFields()))
      return AllocationError("Rapid filter condition fields allocation failed");

    // Pick the cheapest predicate evaluator this condition allows.
    m_dictionary_predicate.reset();
    m_dictionary_field = nullptr;
    m_dictionary_mask.reset();
    m_dictionary_mask_source.reset();
    m_dictionary_mask_generation = 0;
    m_dictionary_residual = false;
    if (m_condition && !m_condition->is_non_deterministic()) {
      CompileDictionaryPredicate(m_condition, true);
      CompileDictionaryPredicate(m_condition, false);
    }
    CompileSimplePredicate();
    m_expression.Compile(m_simple_predicate.valid ? nullptr : m_condition);
    m_condition_compiled = cacheable;
    m_compiled_condition = m_condition;
    m_compiled_source = m_batch_source;
    m_dictionary_cache = (m_dictionary_predicate && m_batch_source) ? Dictionary(m_dictionary_field) : nullptr;
  }

  return false;
}

// Materializes one chunk value into its Field: a dictionary code or a packed image.
bool VectorizedFilterIterator::StoreChunkValue(Field *field, const ColumnChunk &chunk, size_t row, bool pack_image) {
  if (auto dictionary = Dictionary(field)) {
    if (!ShannonBase::Utils::Reserve(m_condition_decode, field->pack_length())) return false;
    m_condition_decode.resize(field->pack_length());

    uint32_t code;
    std::memcpy(&code, chunk.data_fast(row), sizeof(code));
    const auto length = dictionary->get(code, m_condition_decode.data(), m_condition_decode.size());
    if (!length) return false;

    Utils::ColumnMapGuard write_guard(field->table, Utils::ColumnMapGuard::TYPE::WRITE);
    return field->store(m_condition_decode.data(), *length, field->charset()) == TYPE_OK;
  }

  if (pack_image) {
    field->pack(const_cast<uchar *>(field->data_ptr()), chunk.data_fast(row), chunk.width());
  } else {
    std::memcpy(field->field_ptr(), chunk.data_fast(row), chunk.width());
  }
  return true;
}

int VectorizedFilterIterator::Read() {
  if (m_lookahead_count) {
    const size_t row = m_lookahead_start;
    const uint64_t flags = m_lookahead_nulls[row];
    for (size_t bit = 0; bit < m_null_tables.size(); ++bit) {
      m_null_tables[bit]->set_found_row();
      if (flags & (uint64_t{1} << bit)) m_null_tables[bit]->set_null_row();
    }
    for (const auto &chunk : m_lookahead_chunks) {
      if (!chunk.valid()) continue;
      Field *field = chunk.source_field();
      if (field->table->has_null_row()) continue;
      if (chunk.nullable_fast(row)) {
        field->set_null();
        continue;
      }
      field->set_notnull();
      if (!StoreChunkValue(field, chunk, row, false))
        return AllocationError("Rapid filter could not decode its replay row");
    }
    ++m_lookahead_start;
    --m_lookahead_count;
    m_replayed_row = true;
    return 0;
  }
  m_replayed_row = false;
  for (;;) {
    const int result = m_source->Read();
    if (result != 0) {
      if (result == -1) m_cardinality.Finish(thd(), "filter", m_stats.rows_out);
      return result;
    }
    ++m_stats.rows_in;
    if (m_condition == nullptr) {
      ++m_stats.rows_out;
      return 0;
    }

    const bool matched = m_condition->val_int() != 0;
    if (thd()->is_error()) return 1;
    if (matched && !m_condition->null_value) {
      ++m_stats.rows_out;
      return 0;
    }
    m_source->UnlockRow();
  }
}

void VectorizedFilterIterator::SetNullRowFlag(bool is_null_row) { m_source->SetNullRowFlag(is_null_row); }

void VectorizedFilterIterator::StartPSIBatchMode() { m_source->StartPSIBatchMode(); }

void VectorizedFilterIterator::EndPSIBatchModeIfStarted() { m_source->EndPSIBatchModeIfStarted(); }

void VectorizedFilterIterator::UnlockRow() {
  if (!m_replayed_row) m_source->UnlockRow();
}

bool VectorizedFilterIterator::BuildConditionChunkMap(const std::pmr::vector<ColumnChunk> &chunks) {
  m_condition_chunk_map.clear();
  if (!ShannonBase::Utils::Reserve(m_condition_chunk_map, m_condition_fields.size())) {
    AllocationError("Rapid filter condition map allocation failed");
    return false;
  }
  for (Field *field : m_condition_fields) {
    size_t found = std::numeric_limits<size_t>::max();
    for (size_t idx = 0; idx < chunks.size(); ++idx) {
      if (!chunks[idx].valid()) continue;
      if (chunks[idx].table() == field->table && chunks[idx].field_index() == field->field_index()) {
        found = idx;
        break;
      }
    }
    if (found == std::numeric_limits<size_t>::max()) {
      // A parameter from the outer side remains bound in its TABLE buffer.
      // A missing column of a local table is a projection mismatch, not a parameter.
      bool local = false;
      for (const auto &chunk : chunks) local |= chunk.valid() && chunk.table() == field->table;
      if (local) return false;
      m_condition_chunk_map.push_back(found);
      continue;
    }
    if (Utils::Util::is_off_page(field)) return false;
    if (Utils::Util::is_string(field->type()) && Dictionary(field)) {
      if (!ShannonBase::Utils::Reserve(m_condition_decode, field->pack_length())) {
        AllocationError("Rapid filter dictionary decode allocation failed");
        return false;
      }
      if (m_condition_decode.size() < field->pack_length()) m_condition_decode.resize(field->pack_length());
    } else if (chunks[found].width() != field->pack_length())
      return false;
    m_condition_chunk_map.push_back(found);
    if (m_simple_predicate.valid && m_simple_predicate.field == field) m_simple_predicate.chunk_idx = found;
  }
  return true;
}

bool VectorizedFilterIterator::MaterializeConditionRow(const std::pmr::vector<ColumnChunk> &chunks, size_t row) {
  if (m_condition_chunk_map.size() != m_condition_fields.size()) return true;
  // A NULL from an outer join may belong to a NOT NULL marker column. Such
  // fields have no null bit; restore the table-level flag, just as the join's
  // scalar row materializer does. Clear it before materializing each new row.
  for (size_t i = 0; i < m_condition_fields.size(); ++i)
    if (m_condition_chunk_map[i] != std::numeric_limits<size_t>::max()) m_condition_fields[i]->table->reset_null_row();
  for (size_t i = 0; i < m_condition_fields.size(); ++i) {
    Field *field = m_condition_fields[i];
    if (m_condition_chunk_map[i] == std::numeric_limits<size_t>::max()) continue;
    const ColumnChunk &chunk = chunks[m_condition_chunk_map[i]];
    if (row >= chunk.size()) return true;
    if (chunk.nullable_fast(row)) {
      if (field->is_nullable())
        field->set_null();
      else
        field->table->set_null_row();
      continue;
    }
    field->set_notnull();
    if (!StoreChunkValue(field, chunk, row, true)) return true;

    m_stats.bytes_copied += chunk.width();
  }
  ++m_stats.row_materializations;
  return false;
}

bool VectorizedFilterIterator::DrainLookahead(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity,
                                              size_t *rows_read) {
  if (rows_read == nullptr || m_lookahead_count == 0) return false;
  const size_t count = std::min(capacity, m_lookahead_count);
  if (col_chunks.size() != m_lookahead_chunks.size() || !ShannonBase::Utils::Reserve(m_batch_nulls, count))
    return false;
  for (size_t col = 0; col < col_chunks.size(); ++col) {
    if (!col_chunks[col].valid()) continue;
    const ColumnChunk &source = m_lookahead_chunks[col];
    if (!source.valid()) return false;
    for (size_t row = 0; row < count; ++row) {
      if (!col_chunks[col].append_from(source, m_lookahead_start + row)) return false;
      if (!source.nullable_fast(m_lookahead_start + row)) m_stats.bytes_copied += source.width();
    }
  }
  if (!ShannonBase::Utils::Reserve(m_batch_nulls, count)) return false;
  m_batch_nulls.assign(m_lookahead_nulls.begin() + m_lookahead_start,
                       m_lookahead_nulls.begin() + m_lookahead_start + count);
  m_lookahead_start += count;
  m_lookahead_count -= count;
  if (m_lookahead_count == 0) {
    m_lookahead_start = 0;
    for (ColumnChunk &chunk : m_lookahead_chunks) chunk.clear();
  }
  *rows_read = count;
  return true;
}

// Row fallback for ReadBatch(): re-materializes each surviving row into the caller's chunks.
int VectorizedFilterIterator::ReadBatchViaRows(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity,
                                               size_t &rows_read) {
  rows_read = 0;
  while (rows_read < capacity) {
    const int result = Read();
    if (result != 0) return result == -1 ? HA_ERR_END_OF_FILE : result;

    for (ColumnChunk &chunk : col_chunks) {
      if (!chunk.valid()) continue;
      Field *field = chunk.source_field();
      if (field == nullptr) return 1;
      const bool is_null = field->is_null();
      if (!chunk.add(is_null ? nullptr : field->field_ptr(), is_null ? 0 : field->pack_length(), is_null)) return 1;
      if (!is_null) m_stats.bytes_copied += field->pack_length();
    }
    uint64_t flags = 0;
    for (size_t bit = 0; bit < m_null_tables.size(); ++bit)
      if (m_null_tables[bit]->has_null_row()) flags |= uint64_t{1} << bit;
    m_batch_nulls.push_back(flags);
    ++rows_read;
  }
  return 0;
}

bool VectorizedFilterIterator::BatchNullRow(TABLE *table, size_t row) const {
  for (size_t bit = 0; bit < m_null_tables.size(); ++bit)
    if (m_null_tables[bit] == table) return row < m_batch_nulls.size() && (m_batch_nulls[row] & (uint64_t{1} << bit));
  return false;
}

int VectorizedFilterIterator::ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  std::pmr::vector<uint32_t> selection(&m_memory);
  const int result = ReadSelectedBatch(chunks, capacity, rows, selection);
  if (result != 0 && result != HA_ERR_END_OF_FILE) return result;
  if (!selection.empty()) {
    if (!ShannonBase::Utils::Reserve(m_selection, selection.size())) return 1;
    m_selection.assign(selection.begin(), selection.end());
    for (auto &chunk : chunks) {
      if (!chunk.valid()) continue;
      size_t bytes = 0;
      if (!chunk.gather_in_place(m_selection, &bytes)) return 1;
      m_stats.bytes_copied += bytes;
    }
  }
  return result;
}

int VectorizedFilterIterator::ReadSelectedBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows,
                                                std::pmr::vector<uint32_t> &selection) {
  const int result = ReadSelectedBatchImpl(chunks, capacity, rows, selection);
  if (result != 0 && result != HA_ERR_END_OF_FILE && !thd()->is_error() && !thd()->killed)
    AllocationError("Rapid filter could not preserve its batch input or predicate");
  return result;
}

namespace {
// Rows to observe before deciding whether the two-phase read pays off at all.
// The size of the columns the first pass skips is measured over this sample and
// turned into a break-even survival rate in ReadSelectedBatchImpl().
constexpr size_t kLateDecisionRows = 8192;
}  // namespace

bool VectorizedFilterIterator::HasDeferredColumn(const std::pmr::vector<ColumnChunk> &chunks) const {
  for (const auto &chunk : chunks) {
    Field *field = chunk.source_field();
    if (field == nullptr) continue;
    if (std::find(m_condition_fields.begin(), m_condition_fields.end(), field) != m_condition_fields.end()) continue;
    return true;
  }
  return false;
}

size_t VectorizedFilterIterator::DeferredBytesPerRow(const std::pmr::vector<ColumnChunk> &chunks) {
  size_t bytes = 0;
  m_late_dictionary_columns = 0;
  for (const auto &chunk : chunks) {
    if (!chunk.valid()) continue;
    Field *field = chunk.source_field();
    if (field == nullptr) continue;
    if (std::find(m_condition_fields.begin(), m_condition_fields.end(), field) != m_condition_fields.end()) continue;
    // Walk what the scan actually moves, not what the column declares. A
    // dictionary-encoded column arrives as a 4-byte code, so deferring it saves
    // the code instead of the value.
    bytes += chunk.width();
    if (chunk.width() == sizeof(uint32_t) && m_batch_source != nullptr && m_batch_source->Dictionary(field) != nullptr)
      ++m_late_dictionary_columns;
  }
  return bytes;
}

int VectorizedFilterIterator::ReadSelectedBatchImpl(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity,
                                                    size_t &rows_read, std::pmr::vector<uint32_t> &selection) {
  selection.clear();
  rows_read = 0;
  if (capacity == 0) return 0;

  // Bound the batch by the row width so the predicate shapes always fit.
  size_t width = 4 * sizeof(uint64_t);
  width += m_expression.row_bytes();
  for (const auto &chunk : col_chunks) {
    if (chunk.valid()) width += chunk.width() + 1;
  }

  m_batch_capacity = SelectBatchRows(width, m_reservation.bytes(), 4);
  if (m_batch_capacity == 0) return AllocationError("Rapid filter batch exceeds its memory budget");

  capacity = std::min(capacity, m_batch_capacity);
  m_replayed_row = true;
  m_batch_nulls.clear();
  m_null_tables.clear();

  // The tables whose null-row flags travel with each output row.
  if (!ShannonBase::Utils::Reserve(m_null_tables, std::min<size_t>(64, col_chunks.size())) ||
      !ShannonBase::Utils::Reserve(m_batch_nulls, capacity))
    return 1;

  for (const auto &chunk : col_chunks) {
    if (!chunk.valid()) continue;
    if (std::find(m_null_tables.begin(), m_null_tables.end(), chunk.table()) == m_null_tables.end()) {
      if (m_null_tables.size() == 64) return 1;
      m_null_tables.push_back(chunk.table());
    }
  }
  if (m_null_tables.size() > 64) return 1;
  if (capacity == 0) return 0;

  // Buffered rows from a previous batch come first.
  if (m_lookahead_count != 0) {
    if (!DrainLookahead(col_chunks, capacity, &rows_read)) return 1;
    ++m_stats.batches;
    return 0;
  }

  // Direct batch input needs every condition field present in the projection.
  const bool direct_batch = m_batch_source != nullptr && BuildConditionChunkMap(col_chunks);
  if (thd()->is_error()) return 1;
  if (!direct_batch) {
    const int result = ReadBatchViaRows(col_chunks, capacity, rows_read);
    if (rows_read != 0) ++m_stats.batches;
    return result;
  }

  for (;;) {
    for (ColumnChunk &chunk : col_chunks) chunk.clear();
    size_t input_rows = 0;
    auto *scan = dynamic_cast<VectorizedTableScanIterator *>(m_batch_source);
    // Two-phase only pays when the predicate rejects most rows and the deferred
    // columns are wide enough to pay for a second pass. The scan cannot see
    // either, so the filter decides here rather than in SupportsLateMaterialization().
    bool late = scan && !m_late_disabled && scan->SupportsLateMaterialization() && HasDeferredColumn(col_chunks);
    m_input_selection.clear();

    // Read one batch, then validate the selection it reports.
    int result = late ? scan->ReadPredicateBatch(col_chunks, capacity, input_rows, m_condition_fields)
                      : m_batch_source->ReadSelectedBatch(col_chunks, capacity, input_rows, m_input_selection);
    // WRONG_COMMAND is a preflight rejection: neither the scan nor the cursor
    // has consumed input. Never retry an execution/completion error, or a
    // partially filled batch, since that would skip or duplicate rows.
    if (late && result == HA_ERR_WRONG_COMMAND && input_rows == 0 && !thd()->is_error() &&
        std::all_of(col_chunks.begin(), col_chunks.end(), [](const auto &chunk) { return chunk.empty(); })) {
      late = false;
      result = m_batch_source->ReadSelectedBatch(col_chunks, capacity, input_rows, m_input_selection);
      DEBUG_SYNC(thd(), "rapid_late_read_fallback");
    }
    if (result != 0 && result != HA_ERR_END_OF_FILE) return result;
    if (!m_input_selection.empty()) {
      if (m_input_selection.size() != input_rows) return 1;
      for (size_t row = 1; row < input_rows; ++row)
        if (m_input_selection[row - 1] >= m_input_selection[row]) return 1;
    }
    const size_t extent = m_input_selection.empty() ? input_rows : size_t(m_input_selection.back()) + 1;
    for (const auto &chunk : col_chunks)
      if (chunk.failed() || (chunk.valid() && chunk.size() < extent &&
                             (!late || std::find(m_condition_fields.begin(), m_condition_fields.end(),
                                                 chunk.source_field()) != m_condition_fields.end())))
        return 1;
    m_stats.rows_in += input_rows;
    ++m_stats.batches;

    // Predicate evaluation: dictionary mask, then SIMD compare, then expression,
    // then scalar row semantics as the last resort.
    bool used_vector_predicate = EvaluateDictionaryPredicateBatch(col_chunks, input_rows);
    if (thd()->is_error()) return 1;
    if (!used_vector_predicate) used_vector_predicate = EvaluateSimplePredicateBatch(col_chunks, input_rows);
    if (!used_vector_predicate && m_expression.Evaluate(col_chunks, input_rows, &m_input_selection)) {
      m_selection.clear();
      if (!ShannonBase::Utils::Reserve(m_selection, input_rows)) return 1;
      for (size_t row = 0; row < input_rows; ++row)
        if (m_expression.Matches(row)) m_selection.push_back(m_input_selection.empty() ? row : m_input_selection[row]);
      used_vector_predicate = true;
      m_stats.expression_batch_rows += input_rows;
      RAPID_COUNT(query_vectorized_expression_rows_total, input_rows);
    }
    if (thd()->is_error()) return 1;
    if (!used_vector_predicate) {
      RAPID_COUNT(query_scalar_expression_rows_total, input_rows);
      m_stats.scalar_fallback_rows += input_rows;
      m_selection.clear();
      if (!ShannonBase::Utils::Reserve(m_selection, input_rows)) return 1;
      for (size_t logical = 0; logical < input_rows; ++logical) {
        const size_t row = m_input_selection.empty() ? logical : m_input_selection[logical];
        if (MaterializeConditionRow(col_chunks, row)) return 1;
        const bool matched = m_condition == nullptr || (m_condition->val_int() != 0 && !m_condition->null_value);
        if (thd()->is_error()) return 1;
        if (matched) m_selection.push_back(static_cast<uint32_t>(row));
      }
    }

    if (late) {
      // A high survival rate makes the second pass a net loss, so decide once the
      // sample is wide enough and then hold the answer for the statement.
      if (m_late_width == 0) m_late_width = DeferredBytesPerRow(col_chunks);
      m_late_input_rows += input_rows;
      m_late_kept_rows += m_selection.size();
      if (!m_late_decided && m_late_input_rows >= kLateDecisionRows) {
        m_late_decided = true;
        if (m_late_width == 0) {
          // Nothing measurable was deferred (every projected column was a
          // dictionary code). Keep the conservative rule rather than decide on
          // a width of zero.
          m_late_disabled = m_late_kept_rows * 2 >= m_late_input_rows;
        } else {
          const uint64_t saved = static_cast<uint64_t>(m_late_width) * m_late_input_rows;
          const uint64_t extra = static_cast<uint64_t>(m_late_width + kLateSecondPassCost) * m_late_kept_rows;
          m_late_disabled = extra >= saved;
        }
      }
      m_cardinality.RecordDeferredRead(m_late_width, m_late_input_rows, m_late_kept_rows, m_late_decided,
                                       !m_late_disabled, m_late_dictionary_columns);
    }

    // Emit the surviving rows together with their null-row flags.
    if (!m_selection.empty()) {
      if (late && scan->CompleteProjection(col_chunks, m_selection)) return 1;
      if (!ShannonBase::Utils::Reserve(selection, m_selection.size())) return 1;
      selection.assign(m_selection.begin(), m_selection.end());
      for (uint32_t physical : m_selection) {
        const size_t logical = m_input_selection.empty()
                                   ? physical
                                   : std::lower_bound(m_input_selection.begin(), m_input_selection.end(), physical) -
                                         m_input_selection.begin();
        uint64_t flags = 0;
        for (size_t bit = 0; bit < m_null_tables.size(); ++bit)
          if (m_batch_source->BatchNullRow(m_null_tables[bit], logical)) flags |= uint64_t{1} << bit;
        m_batch_nulls.push_back(flags);
      }
      rows_read = m_selection.size();
      m_stats.rows_out += rows_read;
      if (result == HA_ERR_END_OF_FILE) m_cardinality.Finish(thd(), "filter", m_stats.rows_out);
      return result;
    }

    if (result == HA_ERR_END_OF_FILE || input_rows == 0) {
      m_cardinality.Finish(thd(), "filter", m_stats.rows_out);
      return HA_ERR_END_OF_FILE;
    }
  }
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
    size_t copied = 0;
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

bool VectorizedFilterIterator::PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row,
                                                 size_t total_rows) {
  if (from_row >= total_rows) return false;
  if (total_rows > m_batch_nulls.size()) return true;
  std::pmr::vector<uint64_t> flags(&m_memory);
  if (!ShannonBase::Utils::Reserve(flags, total_rows - from_row + m_lookahead_count))
    return AllocationError("Rapid filter lookahead flags allocation failed");
  flags.insert(flags.end(), m_batch_nulls.begin() + from_row, m_batch_nulls.begin() + total_rows);
  flags.insert(flags.end(), m_lookahead_nulls.begin() + m_lookahead_start,
               m_lookahead_nulls.begin() + m_lookahead_start + m_lookahead_count);
  if (PushbackBatchTailShared(chunks, from_row, total_rows, &m_lookahead_chunks, &m_lookahead_start, &m_lookahead_count,
                              &m_stats.bytes_copied, &m_memory))
    return true;
  m_lookahead_nulls = std::move(flags);
  m_cardinality.Invalidate();
  return false;
}

}  // namespace Executor
}  // namespace ShannonBase
