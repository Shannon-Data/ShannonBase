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

   Copyright (c) 2023, 2024, Shannon Data AI and/or its affiliates.

   The fundmental code for imcs.
*/
/**
 * The specification of IMCU, pls ref:
 * https://github.com/Shannon-Data/ShannonBase/issues/8
 * ------------------------------------------------+
 * |  | CU1 | | CU2 |                     |  CU |  |
 * |  |     | |     |  IMCU1              |     |  |
 * |  |     | |     |                     |     |  |
 * +-----------------------------------------------+
 * ------------------------------------------------+
 * |  | CU1 | | CU2 |                     |  CU |  |
 * |  |     | |     |  IMCU2              |     |  |
 * |  |     | |     |                     |     |  |
 * +-----------------------------------------------+
 * ...
 *  * ------------------------------------------------+
 * |  | CU1 | | CU2 |                     |  CU |  |
 * |  |     | |     |  IMCUN              |     |  |
 * |  |     | |     |                     |     |  |
 * +-----------------------------------------------+
 *
 */
#ifndef __SHANNONBASE_ROW0ROW_H__
#define __SHANNONBASE_ROW0ROW_H__

#include <array>
#include <atomic>  //std::atomic<T>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "field_types.h"  //for MYSQL_TYPE_XXX
#include "my_inttypes.h"
#include "my_list.h"    //for LIST
#include "sql/table.h"  //for TABLE

#include "storage/rapid_engine/compress/algorithms.h"
#include "storage/rapid_engine/imcs/predicate.h"
#include "storage/rapid_engine/imcs/table0meta.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/utils/concurrent.h"  //asio

class Field;
namespace ShannonBase {
namespace Imcs {
class RpdTable;
class Imcu;
struct TableMetadata;

/**
 * RowBuffer (Row Buffer)
 *
 * Purpose:
 * 1. Store one row of query result data
 * 2. Support zero-copy optimization (directly pointing to CU data)
 * 3. Handle type conversion and formatting
 *
 * Usage Scenarios:
 * - SELECT query result buffering
 * - UPDATE/INSERT input buffering
 * - Temporary buffering for row-level operations
 */
class RowBuffer {
 public:
  /**
   * Column Value Wrapper
   * - Supports both zero-copy and copy modes
   */
  struct SHANNON_ALIGNAS ColumnValue {
    const uchar *data;              // Data pointer (may point to CU internal data or owned buffer)
    size_t length;                  // Data length
    struct SHANNON_ALIGNAS Flags {  // Flags
      uint8_t is_null : 1;          // Whether NULL
      uint8_t is_zero_copy : 1;     // Whether zero-copy (directly points to CU)
      uint8_t is_encoded : 1;       // Whether encoded (dictionary ID)
      uint8_t needs_decode : 1;     // Whether needs decoding
      uint8_t reserved : 4;
    } flags;
    std::unique_ptr<uchar[]> owned_buffer;  // Owned buffer (used when not zero-copy)
    enum_field_types type;                  // Column metadata

    ColumnValue();
    ColumnValue(const ColumnValue &other);
    ColumnValue(ColumnValue &&other) noexcept;
    ColumnValue &operator=(const ColumnValue &other);
    ColumnValue &operator=(ColumnValue &&other) noexcept;
  };

  /**
   * Constructor
   * @param num_columns: Number of columns
   * @param field_metadata: Field metadata (optional)
   */
  RowBuffer(size_t num_columns, const std::vector<Field *> *field_metadata = nullptr)
      : m_row_id(INVALID_ROW_ID),
        m_num_columns(num_columns),
        m_is_all_zero_copy(true),
        m_field_metadata(field_metadata) {
    m_columns.resize(num_columns);
  }

  RowBuffer(const RowBuffer &other)
      : m_row_id(other.m_row_id),
        m_num_columns(other.m_num_columns),
        m_is_all_zero_copy(other.m_is_all_zero_copy),
        m_field_metadata(other.m_field_metadata) {
    m_columns = other.m_columns;  // Utilize ColumnValue's copy constructor
  }

  RowBuffer(RowBuffer &&other) noexcept
      : m_row_id(other.m_row_id),
        m_columns(std::move(other.m_columns)),
        m_num_columns(other.m_num_columns),
        m_is_all_zero_copy(other.m_is_all_zero_copy),
        m_field_metadata(other.m_field_metadata) {
    other.m_row_id = ShannonBase::INVALID_ROW_ID;
    other.m_num_columns = 0;
  }

  RowBuffer &operator=(const RowBuffer &) = default;
  RowBuffer &operator=(RowBuffer &&) noexcept = default;
  virtual ~RowBuffer() = default;

  // Column Value Reading
  /**
   * Get column value
   * @param col_idx: Column index
   * @return: Column value (read-only)
   */
  inline const ColumnValue *get_column(uint32 col_idx) const {
    if (col_idx >= m_num_columns) return nullptr;
    return &m_columns[col_idx];
  }

  /**
   * Get column value (mutable)
   */
  inline ColumnValue *get_column_mutable(uint32 col_idx) {
    if (col_idx >= m_num_columns) return nullptr;
    return &m_columns[col_idx];
  }

  void set_row_id(row_id_t row_id) { m_row_id = row_id; }
  row_id_t get_row_id() const { return m_row_id; }

  // Column Value Setting (Zero-Copy)
  /**
   * Set column value (zero-copy mode)
   * - Directly points to CU data
   * - High performance, but requires ensuring CU lifecycle
   *
   * @param col_idx: Column index
   * @param data: Data pointer (points to CU internal)
   * @param length: Data length
   * @param type: Data type
   */
  void set_column_zero_copy(uint32 col_idx, const uchar *data, size_t length, enum_field_types type = MYSQL_TYPE_NULL);

  // Column Value Setting (Copy)
  /**
   * Set column value (copy mode)
   * - Deep copy data to owned buffer
   * - Safe, but has performance overhead
   *
   * @param col_idx: Column index
   * @param data: Data pointer
   * @param length: Data length
   * @param type: Data type
   */
  void set_column_copy(uint32 col_idx, const uchar *data, size_t length, enum_field_types type = MYSQL_TYPE_NULL);

  /**
   * Set NULL column
   */
  void set_column_null(uint32 col_idx) {
    if (col_idx >= m_num_columns) return;

    ColumnValue &col = m_columns[col_idx];
    col.data = nullptr;
    col.length = UNIV_SQL_NULL;
    col.flags.is_null = 1;
    col.owned_buffer.reset();
  }

  /**
   * Check if column is NULL
   */
  inline bool is_column_null(uint32 col_idx) const {
    if (col_idx >= m_num_columns) return true;
    return m_columns[col_idx].flags.is_null == 1;
  }

  /**
   * Get column data pointer
   */
  inline const uchar *get_column_data(uint32 col_idx) const {
    if (col_idx >= m_num_columns) return nullptr;
    return m_columns[col_idx].data;
  }

  /**
   * Get column data length
   */
  inline size_t get_column_length(uint32 col_idx) const {
    if (col_idx >= m_num_columns) return 0;
    return m_columns[col_idx].length;
  }

  // Batch Operations
  /**
   * Clear all column values
   */
  void clear();
  void reset() { clear(); }

  void resize(size_t num_columns, const std::vector<Field *> *field_metadata = nullptr) {
    clear();
    if (num_columns != m_num_columns) {
      m_num_columns = num_columns;
      m_columns.clear();
      m_columns.resize(num_columns);
    }
    m_field_metadata = field_metadata;
    m_is_all_zero_copy = true;
  }

  /**
   * Read data from MySQL Field array
   * @param fields: MySQL Field array
   * @param num_fields: Number of fields
   * @param[in] rowdata Row data buffer.
   * @param[in] col_offsets Column offsets.
   * @param[in] null_byte_offsets Null byte offsets.
   * @param[in] null_bitmasks Null bitmasks.
   */
  // use_offpage_data1 selects context->m_offpage_data1 instead of
  // m_offpage_data0 for out-of-line BLOB/JSON/VECTOR data. COPY_INFO UPDATE
  // notifications carry the new row's off-page data in m_offpage_data1;
  // reading the wrong map falls back to a raw pointer into the primary
  // engine's blob heap, which is a use-after-free once the worker thread
  // processes the record asynchronously.
  int copy_from_mysql_fields(const Rapid_load_context *context, uchar *rowdata,
                             const std::vector<FieldMetadata> &fields, ulong *col_offsets, ulong *null_byte_offsets,
                             ulong *null_bitmasks, bool use_offpage_data1 = false);

  int zero_copy_from_mysql_fields(const Rapid_load_context *context, uchar *rowdata,
                                  const std::vector<FieldMetadata> &fields, ulong *col_offsets,
                                  ulong *null_byte_offsets, ulong *null_bitmasks, bool use_offpage_data1 = false);

  // Statistics and Debugging
  /**
   * Get number of columns
   */
  inline size_t get_num_columns() const { return m_num_columns; }

  /**
   * Whether all columns are zero-copy
   */
  inline bool is_all_zero_copy() const { return m_is_all_zero_copy; }

  /**
   * Get owned memory size (excluding zero-copy parts)
   */
  inline size_t get_owned_memory_size() const {
    size_t total = 0;
    for (const auto &col : m_columns) {
      if (col.owned_buffer) total += col.length;
    }
    return total;
  }

  inline bool is_field_null(int field_index, const uchar *rowdata, const ulong *null_byte_offsets,
                            const ulong *null_bitmasks) {
    ulong byte_offset = null_byte_offsets[field_index];
    ulong bitmask = null_bitmasks[field_index];
    // gets null byte.
    uchar null_byte = rowdata[byte_offset];
    // check null bit.
    return (null_byte & bitmask) != 0;
  }

 private:
  // Internal helper to extract field data from different sources
  struct FieldDataInfo {
    uchar *data_ptr;
    uint32 data_len;
    bool is_null;
    // Set when an off-page column of a detached row image has no captured
    // bytes. The value cannot be reconstructed without dereferencing a
    // dangling pointer, so the caller must fail rather than guess.
    bool unresolved_off_page{false};
  };

  FieldDataInfo extract_field_data(const Rapid_load_context *context, Field *fld, size_t col_idx, uchar *rowdata,
                                   ulong *col_offsets, ulong *null_byte_offsets, ulong *null_bitmasks,
                                   bool use_offpage_data1 = false);
  // Row ID
  row_id_t m_row_id{0};

  // Column value array
  std::vector<ColumnValue> m_columns;

  // Number of columns
  size_t m_num_columns{0};

  // Whether all columns are zero-copy
  bool m_is_all_zero_copy{false};

  // Field metadata (optional, for type conversion)
  const std::vector<Field *> *m_field_metadata;
};

}  // namespace Imcs
}  // namespace ShannonBase
#endif  //__SHANNONBASE_ROW0ROW_H__