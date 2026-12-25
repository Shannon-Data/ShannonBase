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
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "my_inttypes.h"
#include "sql/field.h"
#include "sql/table.h"

#include "storage/rapid_engine/populate/log_commons.h"

class THD;
class COPY_INFO;

namespace ShannonBase {
namespace Populate {
bool resolve_change_partitions(TABLE *table, change_record_buff_t &record, const uchar *old_row, const uchar *new_row);

// Volatile rendezvous only: no file, append, redo flush or durable commit marker.
// The gate orders notification/enqueue, apply, outcomes and checkpoint freezing.
class NotificationTracker {
 public:
  // RESET reuses filenames. Keep existing trackers disabled until a fresh load;
  // clearing outstanding transactions here would falsely certify quiescence.
  static void source_reset() noexcept { s_source_epoch.fetch_add(1, std::memory_order_acq_rel); }

  std::recursive_mutex &mutex() const { return m_mutex; }

  uint64_t notify(uint64_t transaction) {
    std::lock_guard lock(m_mutex);
    if (disabled_locked()) return 0;

    const auto seq = ++m_last;
    try {
      m_pending.insert(seq);
    } catch (const std::bad_alloc &) {
      m_last = seq - 1;
      return 0;
    }
    try {
      m_active.try_emplace(transaction, std::chrono::steady_clock::now());
    } catch (const std::bad_alloc &) {
      m_pending.erase(seq);
      m_last = seq - 1;
      return 0;
    }
    return seq;
  }

  // Caller holds source MDL excluding writers across load and publication.
  void initialize(const BinlogPosition &position) {
    std::lock_guard lock(m_mutex);
    if (!disabled_locked() && m_active.empty() && m_pending.empty()) m_position = position;
  }
  void committed(uint64_t transaction, const BinlogPosition &position);
  void advance_quiescent(const BinlogPosition &position);
  void aborted(uint64_t transaction) {
    std::lock_guard lock(m_mutex);
    m_active.erase(transaction);
  }

  void applied(uint64_t sequence) {
    std::lock_guard lock(m_mutex);
    m_pending.erase(sequence);
  }

  void invalidate() {
    std::lock_guard lock(m_mutex);
    m_disabled = true;
  }

  bool disabled() const {
    std::lock_guard lock(m_mutex);
    return disabled_locked();
  }
  bool quiescent() const {
    std::lock_guard lock(m_mutex);
    return !disabled_locked() && m_active.empty() && m_pending.empty();
  }

  bool needs_checkpoint() {
    std::lock_guard lock(m_mutex);
    return !disabled_locked() && m_position.valid() && m_last != m_checkpointed;
  }

  BinlogPosition position() const {
    std::lock_guard lock(m_mutex);
    return m_position;
  }
  uint64_t sequence() const {
    std::lock_guard lock(m_mutex);
    return m_last;
  }

  void checkpoint_published(uint64_t boundary) {
    std::lock_guard lock(m_mutex);
    m_checkpointed = boundary;
  }
  void reset();
  std::string checkpoint_blockers();

 private:
  bool disabled_locked() const noexcept {
    return m_disabled || m_source_epoch != s_source_epoch.load(std::memory_order_acquire);
  }

  inline static std::atomic<uint64_t> s_source_epoch{0};
  uint64_t m_source_epoch{s_source_epoch.load(std::memory_order_acquire)};
  mutable std::recursive_mutex m_mutex;
  std::unordered_set<uint64_t> m_pending;
  std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> m_active;
  BinlogPosition m_position;
  uint64_t m_last{0}, m_checkpointed{~uint64_t{0}};
  bool m_disabled{false};
};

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
