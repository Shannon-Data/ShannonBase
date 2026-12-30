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

   The fundmental code for imcs.

   Copyright (c) 2023, 2024, 2025 Shannon Data AI and/or its affiliates.
*/
#include "storage/rapid_engine/imcs/row0row.h"

#include <limits.h>

#include "sql/field.h"                    //Field
#include "sql/field_common_properties.h"  // is_numeric_type
#include "sql/sql_class.h"
#include "sql/table.h"  //TABLE

#include "storage/innobase/include/mach0data.h"

#include "storage/rapid_engine/imcs/imcs.h"  // imcs:pool
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/trx/transaction.h"  // TransactionJournal
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Imcs {
namespace {
// Returns 1 when converted, 0 when the column keeps its packed image, and -1
// when the record image could not be decoded.
int ToNativeDecimalSlot(Field *field, const uchar *data, size_t len, uchar *slot, uint8_t *slot_len) {
  if (field == nullptr || field->type() != MYSQL_TYPE_NEWDECIMAL) return 0;

  const uint8_t width = Utils::Decimal::WidthForField(field);
  if (width == 0) return 0;

  const auto *decimal = down_cast<Field_new_decimal *>(field);
  int128_t scaled{0};
  if (!Utils::Decimal::DecodePackedToScaled(data, len, decimal->precision, decimal->decimals(), &scaled)) return -1;

  Utils::Decimal::Store(scaled, width, slot);
  *slot_len = width;
  return 1;
}
}  // namespace

RowBuffer::ColumnValue::ColumnValue() : data(nullptr), length(0), type(MYSQL_TYPE_NULL) {
  std::memset(&flags, 0, sizeof(flags));
}

RowBuffer::ColumnValue::ColumnValue(const ColumnValue &other)
    : length(other.length), flags(other.flags), type(other.type) {
  if (other.flags.is_zero_copy) {
    // Zero-copy, directly copy pointer
    data = other.data;
  } else if (other.owned_buffer) {
    // Deep copy
    owned_buffer = std::make_unique<uchar[]>(length);
    std::memcpy(owned_buffer.get(), other.data, length);
    data = owned_buffer.get();
  } else {
    data = nullptr;
  }
}

RowBuffer::ColumnValue::ColumnValue(ColumnValue &&other) noexcept
    : data(other.data),
      length(other.length),
      flags(other.flags),
      owned_buffer(std::move(other.owned_buffer)),
      type(other.type) {
  other.data = nullptr;
  other.length = 0;
}

RowBuffer::ColumnValue &RowBuffer::ColumnValue::operator=(const ColumnValue &other) {
  if (this != &other) {
    length = other.length;
    flags = other.flags;
    type = other.type;

    if (other.flags.is_zero_copy) {
      data = other.data;
      owned_buffer.reset();
    } else if (other.owned_buffer) {
      owned_buffer = std::make_unique<uchar[]>(length);
      std::memcpy(owned_buffer.get(), other.data, length);
      data = owned_buffer.get();
    } else {
      data = nullptr;
      owned_buffer.reset();
    }
  }

  return *this;
}

RowBuffer::ColumnValue &RowBuffer::ColumnValue::operator=(ColumnValue &&other) noexcept {
  if (this != &other) {
    data = other.data;
    length = other.length;
    flags = other.flags;
    owned_buffer = std::move(other.owned_buffer);
    type = other.type;

    other.data = nullptr;
    other.length = 0;
  }

  return *this;
}

void RowBuffer::set_column_zero_copy(uint32 col_idx, const uchar *data, size_t length, enum_field_types type) {
  if (col_idx >= m_num_columns) return;

  ColumnValue &col = m_columns[col_idx];
  col.data = data;
  col.length = length;
  col.type = type;
  col.flags.is_zero_copy = 1;
  col.flags.is_null = (length == UNIV_SQL_NULL) ? 1 : 0;
  col.owned_buffer.reset();
}

void RowBuffer::set_column_copy(uint32 col_idx, const uchar *data, size_t length, enum_field_types type) {
  if (col_idx >= m_num_columns) return;

  ColumnValue &col = m_columns[col_idx];
  col.length = length;
  col.type = type;
  col.flags.is_zero_copy = 0;
  col.flags.is_null = (length == UNIV_SQL_NULL || data == nullptr) ? 1 : 0;

  if (!col.flags.is_null) {
    // Allocate buffer and copy
    col.owned_buffer = std::make_unique<uchar[]>(length);
    std::memset(col.owned_buffer.get(), 0x0, length);
    std::memcpy(col.owned_buffer.get(), data, length);
    col.data = col.owned_buffer.get();

    m_is_all_zero_copy = false;
  } else {
    col.data = nullptr;
    col.owned_buffer.reset();
  }
}

void RowBuffer::clear() {
  m_row_id = INVALID_ROW_ID;

  for (auto &col : m_columns) {
    col.data = nullptr;
    col.length = 0;
    col.flags.is_null = 1;
    col.owned_buffer.reset();
  }

  m_is_all_zero_copy = true;
}

RowBuffer::FieldDataInfo RowBuffer::extract_field_data(const Rapid_load_context *context, Field *fld, size_t col_idx,
                                                       uchar *rowdata, ulong *col_offsets, ulong *null_byte_offsets,
                                                       ulong *null_bitmasks, bool use_offpage_data1) {
  FieldDataInfo info{nullptr, 0, false, false};
  // Determine data source pointer
  uchar *base_ptr{nullptr};
  base_ptr = rowdata + col_offsets[col_idx];
  info.is_null = (fld->is_nullable()) ? is_field_null(col_idx, rowdata, null_byte_offsets, null_bitmasks) : false;

  if (info.is_null) return info;

  // Extract data based on field type (unified logic)
  switch (fld->type()) {
    case MYSQL_TYPE_BLOB:
    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_LONG_BLOB:
    case MYSQL_TYPE_GEOMETRY:
    case MYSQL_TYPE_JSON:
    case MYSQL_TYPE_VECTOR: {
      // COPY_INFO UPDATE captures off-page (out-of-line) blob data for record[0]
      // (the new row) into m_offpage_data1, separately from m_offpage_data0
      // (record[1]/old row, or the sole row for INSERT/DELETE). Reading the
      // wrong map here falls through to the raw-pointer path below and
      // dereferences a pointer into the primary engine's blob heap, which is
      // freed once the originating statement ends -- by the time the async
      // propagation worker runs, that is a use-after-free.
      const auto *offpage = use_offpage_data1 ? context->m_offpage_data1 : context->m_offpage_data0;
      bool resolved_off_page{false};
      if (offpage && offpage->size()) {  // in propagation mode, in hook mode.
        auto it = offpage->find(col_idx);
        if (it != offpage->end()) {
          info.data_len = it->second.first;
          info.data_ptr = it->second.second.get();
          resolved_off_page = true;
        }
      }

      if (!resolved_off_page && context != nullptr && context->m_detached_row_image) {
        // No captured bytes for an off-page column of a detached row image.
        // The in-row pointer below points into a blob heap that died with the
        // capturing statement, so reading it is a use-after-free. Refuse.
        info.unresolved_off_page = true;
        break;
      }

      if (!resolved_off_page) {
        // Read BLOB data directly from the MySQL record buffer instead of relying on Field_blob::get_blob_data() (which
        // returns the field's internal String::ptr that may be stale on cloned fields).
        auto bfld = down_cast<Field_blob *>(fld);
        uint pack_len = bfld->pack_length_no_ptr();
        size_t data_len{0};
        switch (pack_len) {
          case 1:
            data_len = base_ptr[0];
            break;
          case 2:
            data_len = uint2korr(base_ptr);
            break;
          case 3:
            data_len = uint3korr(base_ptr);
            break;
          case 4:
            data_len = uint4korr(base_ptr);
            break;
        }

        uchar *blob_ptr{nullptr};
        std::memcpy(&blob_ptr, base_ptr + pack_len, sizeof(uchar *));
        info.data_ptr = blob_ptr;
        info.data_len = data_len;
      }

      break;
    }
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_VAR_STRING: {
      uint extra_offset = (fld->field_length > 255 ? 2 : 1);
      info.data_len = (extra_offset == 1) ? mach_read_from_1(base_ptr) : mach_read_from_2_little_endian(base_ptr);
      info.data_ptr = base_ptr + extra_offset;
      break;
    }
    default: {  // Fixed-length types (numeric, date, etc.)
      info.data_ptr = base_ptr;
      info.data_len = fld->pack_length();
      break;
    }
  }

  return info;
}

int RowBuffer::copy_from_mysql_fields(const Rapid_load_context *context, uchar *rowdata,
                                      const std::vector<FieldMetadata> &fields, ulong *col_offsets,
                                      ulong *null_byte_offsets, ulong *null_bitmasks, bool use_offpage_data1) {
  if (fields.size() != m_num_columns) return HA_ERR_GENERIC;

  for (size_t idx = 0; idx < fields.size(); idx++) {
    Field *fld = fields[idx].source_fld;
    // A NOT_SECONDARY column has no CU -- Imcu::insert_row() skips it and the
    // scan path never reads this slot -- so extracting it is wasted work, and
    // for an off-page column it is worse than that: the capture side records no
    // bytes for it, which used to leave the in-row pointer as the only source.
    // That pointer belongs to a blob heap freed with the capturing statement.
    if (fld == nullptr || fld->is_flag_set(NOT_SECONDARY_FLAG)) continue;

    auto info = extract_field_data(context, fld, idx, rowdata, col_offsets, null_byte_offsets, null_bitmasks,
                                   use_offpage_data1);
    if (info.unresolved_off_page) {
      my_error(ER_SECONDARY_ENGINE, MYF(0),
               "Rapid change propagation received a row image whose out-of-line column data was not captured");
      return HA_ERR_GENERIC;
    }

    if (info.is_null) {
      set_column_null(idx);
    } else {
      uchar native[16];
      uint8_t native_len{0};
      const int converted = ToNativeDecimalSlot(fld, info.data_ptr, info.data_len, native, &native_len);
      if (converted < 0) return HA_ERR_GENERIC;

      if (converted > 0)
        set_column_copy(idx, native, native_len, fld->type());
      else  // Copy mode (safe)
        set_column_copy(idx, info.data_ptr, info.data_len, fld->type());
    }
  }

  return ShannonBase::SHANNON_SUCCESS;
}

int RowBuffer::zero_copy_from_mysql_fields(const Rapid_load_context *context, uchar *rowdata,
                                           const std::vector<FieldMetadata> &fields, ulong *col_offsets,
                                           ulong *null_byte_offsets, ulong *null_bitmasks, bool use_offpage_data1) {
  if (fields.size() != m_num_columns) return HA_ERR_GENERIC;

  for (size_t idx = 0; idx < fields.size(); idx++) {
    Field *fld = fields[idx].source_fld;
    // A NOT_SECONDARY column has no CU -- Imcu::insert_row() skips it and the
    // scan path never reads this slot -- so extracting it is wasted work, and
    // for an off-page column it is worse than that: the capture side records no
    // bytes for it, which used to leave the in-row pointer as the only source.
    // That pointer belongs to a blob heap freed with the capturing statement.
    if (fld == nullptr || fld->is_flag_set(NOT_SECONDARY_FLAG)) continue;

    auto info = extract_field_data(context, fld, idx, rowdata, col_offsets, null_byte_offsets, null_bitmasks,
                                   use_offpage_data1);
    if (info.unresolved_off_page) {
      my_error(ER_SECONDARY_ENGINE, MYF(0),
               "Rapid change propagation received a row image whose out-of-line column data was not captured");
      return HA_ERR_GENERIC;
    }

    if (info.is_null) {
      set_column_null(idx);
    } else {
      uchar native[16];
      uint8_t native_len{0};
      const int converted = ToNativeDecimalSlot(fld, info.data_ptr, info.data_len, native, &native_len);
      if (converted < 0) return HA_ERR_GENERIC;

      if (converted > 0)
        set_column_copy(idx, native, native_len, fld->type());
      else  // Zero-copy mode (references caller's buffer directly)
        set_column_zero_copy(idx, info.data_ptr, info.data_len, fld->type());
    }
  }

  return ShannonBase::SHANNON_SUCCESS;
}

}  // namespace Imcs
}  // namespace ShannonBase
