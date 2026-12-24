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

   Copyright (c) 2026, Shannon Data AI and/or its affiliates.
*/
#ifndef __SHANNON_LOG_CHANGE_NOTIFICATION_H__
#define __SHANNON_LOG_CHANGE_NOTIFICATION_H__
#include "my_inttypes.h"
#include "sql/field.h"
#include "sql/table.h"

class THD;
class COPY_INFO;

namespace ShannonBase {
namespace Populate {
/**
 * @brief Read and copy BLOB-type off-page data from table
 *
 * The main purpose of this function is to address the storage characteristics of BLOB data types in MySQL:
 * - BLOB fields only store pointers and length information in the row record, actual data is stored in off-page areas
 * - When inserting multiple records consecutively, MySQL may reuse the same memory area for BLOB data
 * - If we only copy pointers from record[0], subsequent operations will overwrite the actual data pointed to
 *
 * The function ensures data integrity through the following steps:
 * 1. Use pre-cached BLOB field indices to avoid traversing all fields
 * 2. Parse BLOB field length prefixes and pointer information
 * 3. Create independent memory copies for each BLOB data
 * 4. Store copied data in off_page_data structure for later use
 *
 * @param table MySQL table structure pointer
 * @param off_page_data Output parameter, stores field indices and corresponding BLOB data copies
 */
inline bool table_has_off_page_blob_data(const TABLE *table) {
  return table != nullptr && table->s != nullptr && table->s->blob_fields > 0;
}

/**
 * Point every Field of @a table at @a record for the lifetime of the guard.
 *
 * Field accessors read through Field::ptr, which is bound to record[0]. A
 * COPY_INFO UPDATE has to capture the *pre*-image too, and that lives in
 * record[1], so the fields have to be walked over there and back. This is the
 * same move_field_offset() idiom the partitioning and trigger code uses.
 */
class RecordImageGuard {
 public:
  RecordImageGuard(TABLE *table, const uchar *record) : m_table(table), m_diff(record - table->record[0]) {
    move(m_diff);
  }

  ~RecordImageGuard() { move(-m_diff); }

  RecordImageGuard(const RecordImageGuard &) = delete;
  RecordImageGuard &operator=(const RecordImageGuard &) = delete;

 private:
  void move(ptrdiff_t diff) {
    if (diff == 0) return;
    // Bound by s->fields rather than a nullptr sentinel: the loop in
    // read_off_page_data() below indexes the same way.
    for (uint idx = 0; idx < m_table->s->fields; ++idx) m_table->field[idx]->move_field_offset(diff);
  }

  TABLE *m_table;
  ptrdiff_t m_diff;
};

// Source facts from after-write hooks. This service owns routing to capture,
// cascade fencing and persistence eligibility; callers know none of those policies.
void notify_insert(THD *, TABLE *, COPY_INFO *);
void notify_update(THD *, TABLE *, const uchar *old_row, const uchar *new_row);
void notify_delete(THD *, TABLE *, const uchar *old_row);
}  // namespace Populate
}  // namespace ShannonBase
#endif
