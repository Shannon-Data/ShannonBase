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

   The fundmental code for imcs. IMCS - in memory column store.

   Copyright (c) 2023, 2024, Shannon Data AI and/or its affiliates.
*/

#ifndef __SHANNONBASE_IMCS_H__
#define __SHANNONBASE_IMCS_H__

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "my_inttypes.h"
#include "sql/field.h"
#include "sql/handler.h"

#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/imcs/cu.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/imcs/table0meta.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_types.h"

class ha_innobase;

namespace ShannonBase {
class Rapid_load_context;

namespace Imcs {
class DataTable;

/** An IMCS is consist of CUs. Some chunks are made of a CU. Header and body is
 * two parts of a CU. Header has meta information about this CU, and the body
 * has the read data. All chunks stored consecutively in a CU.  key format of a
 * CU is listed as following: `db_name_str` + "." + `table_name_str` + "." +
 * `field_index`. */
class Imcs : public MemoryObject {
 public:
  // make ctor and dctor private.
  Imcs() = default;
  virtual ~Imcs() = default;

  int initialize();
  int deinitialize();

  // gets initialized flag.
  inline bool initialized() { return m_inited; }

  inline static boost::asio::thread_pool *pool() { return m_imcs_pool.get(); }

  inline static Imcs *instance() {
    std::call_once(one, [&] { m_instance = new Imcs(); });
    return m_instance;
  }

  // get cu at Nth index key
  // Cu *at(std::string_view schema, std::string_view table, size_t indexx);

  /**create all cus needed by source table, and ready to write the data into.*/
  int create_table_memo(const Rapid_load_context *context, const TABLE *source);

  /** Register an already built table (a plain Table or a PartTable) so it becomes queryable. */
  int register_table(std::unique_ptr<RpdTable> table);

  /** load the current table rows data into imcs. the caller's responsible
   for moving to next row */
  int load_table(const Rapid_load_context *context, const TABLE *source);

  /** Run loader(), then finalize the table's statistics and enqueue its checkpoint.
   *  cleanup_on_failure erases the registry entry when the load fails; a partition table an
   *  earlier load built must keep it. */
  int guard_load(const table_id_t &table_id, const char *schema_name, const char *table_name, bool cleanup_on_failure,
                 const std::function<int()> &loader);

  // unload the table rows data from imcs.
  int unload_table(const Rapid_load_context *context, const char *db_name, const char *table_name,
                   bool error_if_not_loaded);

  // unload the table rows data from imcs.
  int unload_table(const Rapid_load_context *context, const table_id_t &table_id, bool error_if_not_loaded);

  // Hand the allocator's free lists back to the OS after an unload has
  // destroyed a table's off-pool memory (chiefly its ART index).
  void release_freed_heap();

  void cleanup(const table_id_t &table_id);

  // Run ColumnStatistics::finalize() for a table that has just finished
  // loading, so the optimizer sees real NDV/histograms on the first query
  // instead of waiting for the background refresh timer.
  void finalize_load_statistics(const table_id_t &table_id);

  bool is_global_state_empty() const;

 public:
  /**
   * Return a loaded RpdTable in the requested form.
   *
   * - Ret = RpdTable *: raw pointer; the caller must prevent concurrent unload (for
   *   example, by holding the table metadata lock).
   * - Ret = std::shared_ptr<ShannonBase::Imcs::RpdTable>: ownership-safe handle for background
   *   tasks that outlive the current lock scope.
   */
  template <typename Ret = RpdTable *>
  inline Ret get_rpd_table(const table_id_t &table_id) {
    static_assert(std::is_same_v<Ret, RpdTable *> || std::is_same_v<Ret, std::shared_ptr<RpdTable>>,
                  "get_rpd_table returns either RpdTable * or std::shared_ptr<RpdTable>");
    std::shared_lock lk(m_table_mutex);
    auto it = m_rpd_tables.find(table_id);
    if (it == m_rpd_tables.end()) return Ret{};

    if constexpr (std::is_same_v<Ret, RpdTable *>) {
      return it->second.get();
    } else {
      return it->second;
    }
  }

  bool has_loaded_tables() {
    std::shared_lock lock(m_table_mutex);
    return !m_rpd_tables.empty();
  }

  /**
   * Iterate over every loaded table.
   *
   * Table pointers are snapshotted under the shared lock before the
   * callback is invoked, so the callback does not hold m_table_mutex
   * and may perform long-running work without blocking writers.
   */
  template <typename Func>
  void for_each_table(Func &&func) {
    std::vector<std::shared_ptr<ShannonBase::Imcs::RpdTable>> snapshot;
    {
      std::shared_lock<std::shared_mutex> lock(m_table_mutex);
      snapshot.reserve(m_rpd_tables.size());
      for (const auto &[id, table] : m_rpd_tables) {
        if (table) snapshot.push_back(table);
      }
    }
    for (auto &t : snapshot) std::forward<Func>(func)(t.get());
  }

  /**
   * Look up a loaded RpdTable by schema + table name.
   * Searches both normal and partitioned table maps.
   *
   * @return A shared_ptr that keeps the table alive after the lock is
   *         released, or nullptr if not found.
   */
  // Allocation-free lookup for notification exception recovery.
  std::shared_ptr<RpdTable> get_rpd_table_by_name(const char *db, const char *tbl);

  std::shared_ptr<RpdTable> get_rpd_table_by_name(const std::string &db, const std::string &tbl) {
    return get_rpd_table_by_name(db.c_str(), tbl.c_str());
  }

 private:
  Imcs(Imcs &&) = delete;
  Imcs(Imcs &) = delete;
  Imcs &operator=(const Imcs &) = delete;
  Imcs &operator=(const Imcs &&) = delete;

  int load_table_impl(const Rapid_load_context *context, const TABLE *source);

  int load_innodb(const Rapid_load_context *context, ha_innobase *file);
  int load_innodb_parallel(const Rapid_load_context *context, ha_innobase *file);

  int erase_rpd_table(const Rapid_load_context *context, const table_id_t &table_id, bool error_if_not_loaded);

 private:
  // Thread context for parallel scanning operations
  typedef struct {
    // if you dont use this, remove the boost_thread and boost_system libs in cmake file.
    // thread id
    std::thread::id tid;
    size_t worker_index{0};

    // this thread work whether done or not.
    std::atomic<bool> scan_done{false};

    // # of rows scan in this thread.
    std::atomic<size_t> n_rows{0};

    // # of column and row len of a row in this thread work.
    std::atomic<ulong> n_cols{0}, row_len{0};
    std::vector<ulong> col_offsets;
    std::vector<ulong> null_byte_offsets;
    std::vector<ulong> null_bitmasks;
  } parall_scan_cookie_t;

  // imcs instance
  static Imcs *m_instance;

  // initialization flag, only once.
  static std::once_flag one;

  // initialization flag.
  std::atomic<uint8> m_inited{0};

  static std::unique_ptr<boost::asio::thread_pool> m_imcs_pool;

  std::shared_mutex m_table_mutex;
  // loaded tables, plain and partitioned alike (both are RpdTable).
  // Use shared_ptr so that for_each_table snapshots keep tables alive
  // even if unload_table() removes them from the map concurrently.
  std::unordered_map<table_id_t, std::shared_ptr<ShannonBase::Imcs::RpdTable>> m_rpd_tables;

  // the current version of imcs.
  uint m_version{SHANNON_RPD_VERSION};

  const char *m_magic = "SHANNON_MAGIC_IMCS";
};
}  // namespace Imcs
}  // namespace ShannonBase
#endif  //__SHANNONBASE_IMCS_H__