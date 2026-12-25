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
 * Autopilot Self-Load Management
 *
 * Owns the background self-loader that automatically loads tables into Rapid
 * (IMCS) based on query activity and evicts cold self-loaded tables when memory
 * is needed. Tables loaded explicitly with SECONDARY_LOAD (load_type_t::USER)
 * are never evicted by this subsystem.
 *
 * Components:
 *
 * 1. RpdMirror::Registry (shared with DDL, propagation, recovery and
 *    performance_schema): owns per-table metadata and access statistics --
 *    importance, last-query time, load state/type, estimated size, propagation
 *    health. It outlives the self-loader so rpd_mirror / rpd_tables still report
 *    tables when self-load is disabled.
 *
 * 2. Access statistics: the handler's post-SELECT hook calls
 *    update_table_stats(). Importance is derived from the table's size ratio
 *    and query execution time, blended into the running value with
 *    UPDATE_WEIGHT (0.2). Primary-engine and Rapid executions receive different
 *    weights, and importance decays exponentially per idle day
 *    (IMPORTANCE_DECAY_FACTOR^days, floored to zero below IMPORTANCE_THRESHOLD).
 *
 * 3. Selection and eviction: when rapid_self_load_enabled is ON and the system
 *    is quiet (unless rapid_self_load_skip_quiet_check is ON), the worker runs
 *    at rapid_self_load_interval_seconds. Each pass:
 *      - applies importance decay,
 *      - unloads cold self-loaded tables (zero importance and untouched for
 *        COLD_TABLE_DAYS),
 *      - ranks unloaded tables with importance > 0 by descending importance
 *        (load queue) and loaded self-owned tables by ascending importance
 *        (unload queue),
 *      - loads candidates while retained memory stays under the pool threshold
 *        (memory_pool_size_bytes * self_load_base_relation_fill_percentage),
 *        evicting the least-important self-loaded tables to make room.
 *
 * 4. Execution integration: loads/unloads run under a background session.
 *    Restart recovery in progress blocks self-load; a table whose recovery
 *    image is required/tainted must be reloaded explicitly. Propagation
 *    failures reconcile through reconcile_propagation_state() /
 *    dispatch_propagation_reload().
 *
 * Configuration (system variables):
 * - rapid_self_load_enabled                        (default OFF)
 * - rapid_self_load_interval_seconds               (default 86400 s / 24 h)
 * - rapid_self_load_base_relation_fill_percentage  (default 70%)
 * - rapid_self_load_skip_quiet_check               (default OFF)
 *
 * Monitoring:
 * - performance_schema.rpd_mirror
 * - performance_schema.rpd_tables
 * - performance_schema.rpd_columns / rpd_column_id / rpd_preload_stats
 */

#ifndef __SHANNONBASE_AUTOPILOT_LOADER_H__
#define __SHANNONBASE_AUTOPILOT_LOADER_H__

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>  // once_flag
#include <set>
#include <shared_mutex>
#include <string>
#include <vector>

#include "sql/handler.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_table_info.h"
#include "storage/rapid_engine/include/rapid_types.h"

class Field;
class THD;
class Table_ref;
struct TABLE;
class IB_thread;

namespace ShannonBase {

class Rapid_load_context;

namespace RpdMirror {
enum class LoadMetaStage { BEGIN, END };

bool update_rpd_meta_info(const Rapid_load_context *context, const TABLE *table,
                          LoadMetaStage stage = LoadMetaStage::BEGIN);
/**
 * Backing store of performance_schema.rpd_mirror / performance_schema.rpd_tables:
 * one entry per tracked table.
 *
 * It is written by the DDL hooks, the load/unload path, the change-propagation
 * layer and the self-loader, and read by perfschema, the optimizer and the
 * recovery path.  No single one of those subsystems owns it, so it lives here
 * instead of inside any one of them: a private cache of the self-loader cannot
 * be the public data source of a perfschema table whose rows must survive
 * `rapid_self_load_enabled=OFF` and outlive the self-loader's own lifecycle.
 */
class Registry final {
 public:
  Registry() = delete;

  // Immutable value copy of one RPD Mirror entry.  performance_schema readers
  // (rpd_tables, rpd_mirror) iterate a vector of these instead of borrowing
  // TableInfo* out of the registry: the registry can concurrently unload a
  // table and free the TableInfo while a scan is still in flight.
  struct TableInfoSnapshot {
    uint tid{0};
    std::string schema_name, table_name;

    // Copied out of table_access_stats_t (whose atomics/mutex make it non-copyable).
    uint64_t mysql_access_count{0};
    uint64_t heatwave_access_count{0};
    double importance{1.0};
    std::chrono::system_clock::time_point last_queried_time;
    std::chrono::system_clock::time_point last_queried_time_in_rpd;
    TableInfo::table_access_stats_t::State state{TableInfo::table_access_stats_t::NOT_LOADED};

    std::set<std::string> queried_partitions;
    rpd_table_meta_info_t meta_info;
  };

  /// DDL CREATE TABLE (or SECONDARY_LOAD of an existing table): insert the entry,
  /// or refresh the fields a re-creation can change.  The table becomes
  /// user-owned, so the self-loader will not evict it.
  static int upsert(uint tid, const std::string &schema, const std::string &table, const std::string &secondary_engine,
                    bool is_partition);

  /// Startup seeding from the data dictionary: insert the entry when the table is
  /// not tracked yet, leaving an existing entry alone.
  static void seed(uint tid, const std::string &schema, const std::string &table, const std::string &secondary_engine,
                   bool is_partition, uint64_t estimated_size);

  /// DROP TABLE: forget the table completely.
  static int erase(const std::string &schema, const std::string &table);

  /// SECONDARY_UNLOAD: keep the entry, but stop reporting it as loaded.
  static int mark_unloaded(const std::string &schema, const std::string &table);

  /// Record the lifecycle state and the ownership (user vs self loaded) of a
  /// tracked table.
  static int set_state(const std::string &schema, const std::string &table,
                       TableInfo::table_access_stats_t::State state, ShannonBase::load_type_t load_type);

  /// Quarantine the table carrying in-memory id @a tid: it stays visible in
  /// rpd_tables with a terminal state instead of reading as available.  A no-op
  /// when no entry carries that id.
  static void mark_stale(uint tid, stale_reason_t reason);

  /// Consistent value copy of every entry, sorted by (schema, table).  Callers
  /// iterate the result after the lock is released, so a concurrent unload
  /// cannot invalidate a scan in progress.
  static std::vector<TableInfoSnapshot> snapshot();

  /// Locked entry count, for the perfschema shares' static row-count estimate.
  static size_t count();

  /// Shared handle on one entry, looked up by fully qualified name
  /// ("schema.table"); nullptr when the table is not tracked.
  static std::shared_ptr<TableInfo> find(const std::string &full_name);

  /// Visit every entry under the registry lock.  The callback runs with that lock
  /// held, so it must not call back into the registry.
  template <typename Fn>
  static void for_each(Fn &&fn) {
    std::shared_lock lock(m_mutex);
    for (auto &entry : m_tables) {
      if (entry.second) fn(entry.first, *entry.second);
    }
  }

  /// Like for_each(), but stops at the first entry the callback reports true for.
  template <typename Fn>
  static bool any_of(Fn &&fn) {
    std::shared_lock lock(m_mutex);
    for (auto &entry : m_tables) {
      if (entry.second && fn(entry.first, *entry.second)) return true;
    }

    return false;
  }

  /// Forget every entry.  Called on plugin shutdown so a re-install does not
  /// inherit the rows of the previous lifetime.
  static void reset();

 private:
  static std::shared_mutex m_mutex;
  static std::unordered_map<std::string, std::shared_ptr<TableInfo>> m_tables;
};

/// Bring every loaded entry's load_status / stale_reason / pool_type back in step
/// with the health of its change-propagation buffer.  When @a self_loaded_stale
/// is non-null, tables stale due to ERROR_CLUSTER_OOM are appended to it for
/// automatic recovery; pass nullptr to only refresh the reported state.
void refresh_propagation_health(std::vector<std::pair<std::string, std::string>> *self_loaded_stale);
}  // namespace RpdMirror
}  // namespace ShannonBase

namespace ShannonBase {
namespace Autopilot {
namespace detail {
inline uint64_t memory_threshold_bytes(uint64_t max_memory, int fill_percentage) {
  const uint64_t percentage = static_cast<uint64_t>(std::clamp(fill_percentage, 0, 100));
  // Split the calculation so even a UINT64_MAX memory limit cannot overflow.
  return (max_memory / 100) * percentage + ((max_memory % 100) * percentage) / 100;
}

inline bool fits_memory_budget(uint64_t used, uint64_t requested, uint64_t threshold) {
  return used <= threshold && requested <= threshold - used;
}
}  // namespace detail

enum class loader_state_t {
  LOADER_STATE_RUN = 0,  /*!< self-loader thread should be running */
  LOADER_STATE_EXIT = 1, /*!< self-loader thread has been shutdown */
  LOADER_STATE_STOP = 2, /*!< self-loader thread should stop and wait for a signal to resume */
  LOADER_STATE_PAUSE = 3 /*!< self-loader thread should pause and wait for a signal to resume */
};

class SelfLoadManager : public MemoryObject {
 public:
  static SelfLoadManager *instance() {
    std::call_once(one, [] { m_instance = std::make_unique<SelfLoadManager>(); });
    return m_instance.get();
  }

  void start() {
    if (!m_instance.get() || !m_intialized) return;
    start_self_load_worker();
  }

  void shutdown() {
    if (!m_instance.get() || !m_intialized) return;
    stop_self_load_worker();
  }

  inline bool initialized() { return m_intialized.load(); }

  /// Record the per-query access statistics (counts, last-query timestamps,
  /// importance, partitions touched) into the RPD Mirror rows.
  void update_table_stats(THD *thd, Table_ref *table_lists, SelectExecutedIn executed_in);

  bool is_system_quiet();

 public:
  // Self-Load thread management.
  void start_self_load_worker();
  void stop_self_load_worker();

  void run_self_load_algorithm();
  bool reconcile_propagation_state();
  static void notify_propagation_failure();
  void dispatch_propagation_reload();

  static std::atomic<bool> m_reload_pending;
  static uint64_t m_reload_generation;
  static std::mutex m_worker_lifecycle_mutex;
  static bool m_worker_started;
  static std::atomic<bool> m_accept_requests;

  static std::atomic<loader_state_t> m_worker_state;
  static std::condition_variable m_worker_cv;
  static std::mutex m_worker_mutex;

  static constexpr int QUIET_WAIT_SECONDS{300};
  static constexpr int MAX_QUIET_WAIT_ATTEMPTS{10};
  static constexpr int QUERY_QUIET_MINUTES{5};
  static constexpr double IMPORTANCE_DECAY_FACTOR = 0.464;  // 0.464^3 ≈ 0.1 (3 days decline 90%)
  static constexpr double IMPORTANCE_THRESHOLD{0.001};      // 99.9% threshold of decline.
  static constexpr int COLD_TABLE_DAYS{3};
  static constexpr double UPDATE_WEIGHT{0.2};  // A smaller weight makes importance changes smoother

 public:
  SelfLoadManager();
  ~SelfLoadManager();

 private:
  SelfLoadManager(const SelfLoadManager &) = delete;
  SelfLoadManager &operator=(const SelfLoadManager &) = delete;

  int initialize();
  int deinitialize();

  // Self-Load jobs.
  void decay_importance();
  void unload_cold_tables();
  void run_load_unload_algorithm();

  uint64_t get_current_memory_usage();
  uint64_t get_memory_threshold();
  bool can_load_table(uint64_t table_size);

  int perform_self_load(const std::string &schema, const std::string &table);
  int perform_self_unload(const std::string &schema, const std::string &table);

  int load_mysql_table_ids();
  int load_mysql_schema_info();
  int load_mysql_table_stats();
  int load_mysql_tables_info();

  /// Fully qualified "schema.table" name of @a table, or an empty string.
  static std::string full_name_of(TABLE *table);

  void update_table_importance(TableInfo *table_info, uint64_t total_query_size, double query_execution_time,
                               SelectExecutedIn executed_in);

  std::optional<std::string> extract_secondary_engine(const std::string &input);

 private:
  // load/unload strategies.
  struct SHANNON_ALIGNAS LoadCandidate {
    std::string full_name;
    double importance;
    uint64_t estimated_size;

    bool operator<(const LoadCandidate &other) const {
      return importance < other.importance;  // max heap
    }
  };

  struct SHANNON_ALIGNAS UnloadCandidate {
    std::string full_name;
    double importance;

    bool operator<(const UnloadCandidate &other) const {
      return importance > other.importance;  // min heap.
    }
  };

  static std::once_flag one;
  static std::unique_ptr<SelfLoadManager> m_instance;
  std::atomic<bool> m_intialized{false};

  // format: <schema_id, schema_name>
  std::unordered_map<int, std::string> m_schema_tables;

  // format: <schema_name+"."+table_name, estimated_size>
  std::unordered_map<std::string, uint64_t> m_table_stats;

  // format: <schema_name+"/"+table_name, table_id>
  std::unordered_map<std::string, uint64_t> m_table_ids;

  // mysql.tables.
  // schema_id
  static constexpr uint FIELD_SCH_ID_OFFSET_TABLES{1};
  // schema_name
  static constexpr uint FIELD_NAME_OFFSET_TABLES{2};
  // engine
  static constexpr uint FIELD_ENGINE_OFFSET_TABLES{4};
  // comment
  static constexpr uint FIELD_COMMENT_OFFSET_TABLES{8};
  // options
  static constexpr uint FIELD_OPTIONS_OFFSET_TABLES{10};

  // mysql.schemata.
  // schema id
  static constexpr uint FIELD_CAT_ID_OFFSET_SCHEMA{0};
  // schema name
  static constexpr uint FIELD_CAT_NAME_OFFSET_SCHEMA{2};

  // mysql.table_stats
  // schema name
  static constexpr uint FIELD_SCH_NAME_OFFSET_STATS{0};
  // table name
  static constexpr uint FIELD_TABLE_NAME_OFFSET_STATS{1};
  // table # of rows
  static constexpr uint FIELD_TABLE_ROWS_OFFSET_STATS{2};
  // data length
  static constexpr uint FIELD_DATA_LEN_OFFSET_STATS{4};
  // index length
  static constexpr uint FIELD_INDEX_LEN_OFFSET_STATS{6};

  // information_schema.INNODB_TABLES
  // schema id
  static constexpr uint FIELD_CAT_ID_OFFSET_INNODB_TABLES{0};
  // schema name
  static constexpr uint FIELD_CAT_NAME_OFFSET_INNODB_TABLES{1};
};
}  // namespace Autopilot
}  // namespace ShannonBase
#endif  //__SHANNONBASE_AUTOPILOT_LOADER_H__
