/*
   Copyright (c) 2014, 2023, Oracle and/or its affiliates.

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

   Shannon Data AI.
*/
#ifndef __SHANNONBASE_RPD_CONFIG_H__
#define __SHANNONBASE_RPD_CONFIG_H__
#include <cstring>
#include <mutex>
#include "mysql/psi/mysql_thread.h"
#include "storage/rapid_engine/autopilot/loader.h"
#include "storage/rapid_engine/compress/algorithms.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_table_info.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"

namespace ShannonBase {
namespace Utils {
class MemoryPool;
}  // namespace Utils

// This is use for Rapid cluster in future. in next, we will build up a AP clust
// for ShannonBase.
enum class RPD_NODE_ROLE {
  // meta node and primary role, name node.
  NODE_PRIMARY_NODE = 0,
  // secondary node: data node
  NODE_SECONDARY_NODE
};

enum class OPER_TYPE : uint8 { OPER_NONE = 0, OPER_INSERT, OPER_UPDATE, OPER_DELETE };

struct SHANNON_ALIGNAS RpdEngineConfig {
  /**
   * whether to enable schema embedding, for user to query table schema via natual language.
   */
  bool enable_schema_embedding{true};
  /*Controls whether tables are automatically reloaded into ShannonBase IMCS after a mysqld or plugin restart
   * When ON, the RecoveryFramework will:
   *   1. Query the Data Dictionary for tables flagged with secondary_load=1.
   *   2. Enqueue a RecoveryJob for each such table.
   *   3. Reload them from InnoDB into IMCS.
   *
   * When OFF, only the external Global State (if any) is applied; the DD is not
   * queried and no automatic reload is performed.
   */
  bool reload_on_restart{false};

  std::string snapshot_dir;              // path for immutable columnar checkpoints
  uint32_t snapshot_interval_secs{300};  // default: 300

  // IMCU Configuration
  size_t rows_per_imcu{SHANNON_ROWS_IN_CHUNK};  // Number of rows per IMCU

  // Compression Configuration
  Compress::COMPRESS_LEVEL compression_level{Compress::COMPRESS_LEVEL::DEFAULT};

  // Memory Configuration, in BYTES -- which is what rapid_memory_size_max is
  // declared, stored and displayed in, and what MemoryPool::Config wants. The
  // fields used to be called *_mb while holding bytes; the name was the bug,
  // not the unit, so they are simply named for what they hold.
  uint64 memory_pool_size_bytes{SHANNON_DEFAULT_MEMORY_SIZE};
  // Active execution limits; source commit callbacks never reserve these.
  ResMgmt::IsolationMode resource_isolation{ResMgmt::IsolationMode::OFF};
  ulong resource_ap_limit{ResMgmt::DEFAULT_AP_LIMIT};
  ulong resource_sync_limit{ResMgmt::DEFAULT_SYNC_LIMIT};
  ulong resource_maint_limit{ResMgmt::DEFAULT_MAINT_LIMIT};

  // Propagation Configuration
  // Internal CAPTURE lag threshold; not a user memory-size setting.
  ulonglong pop_buff_sz_max{ShannonBase::SHANNON_MAX_POPULATION_BUFFER_SIZE};

  // Parallel loading threshold Configuration
  ulonglong para_load_threshold{ShannonBase::SHANNON_PARALLEL_LOAD_THRESHOLD};
  ulonglong para_parttb_load_threshold{ShannonBase::SHANNON_PARALLEL_PARTTB_THRESHOLD};

  // rapid async parsing column number threshold, to accelerate large column number table scan.
  int async_column_threshold{ShannonBase::DEFAULT_N_FIELD_PARALLEL};

  bool dynamic_offloads{true};

  // self-load related parameters.
  bool self_load_enabled{false};
  ulonglong self_load_interval_sec{SHANNON_DEFAULT_SELF_LOAD_INTERVAL};  // 24hurs
  bool self_load_skip_quiet_check{false};
  int self_load_base_relation_fill_percentage{SHANNON_DEFAULT_SELF_LOAD_FILL_PERCENTAGE};  // percentage.

  // GC Configuration: hold gc_mutex when reading or updating these fields at runtime.
  std::mutex gc_mutex;
  ulonglong gc_interval_seconds{ShannonBase::SHANNON_DEFAULT_GC_INTERVAL_TIME};  // GC interval (seconds)
  ulonglong gc_batch_size{SHANNON_DEFAULT_PURGE_BATCH_SIZE};
  ulonglong gc_interval_scn{ShannonBase::SHANNON_DEFAULT_GC_INTERVAL_SCN};
  double gc_version_ratio_threshold{
      SHANNON_DEFAULT_PURGE_EFFICIENCY_THRESHOLD};                   // Trigger GC when version/row ratio >
                                                                     // SHANNON_DEFAULT_PURGE_EFFICIENCY_THRESHOLD
  ulonglong gc_min_version{SHANNON_DEFAULT_MIN_VERSIONS_FOR_PURGE};  // Minimum version to trigger GC

  ulonglong query_sync_timeout_ms{30000};

  inline static RpdEngineConfig &Configuration() {
    static std::unique_ptr<RpdEngineConfig> instance = std::make_unique<RpdEngineConfig>();
    return *instance;
  }
};

// all the loaded tables information.
LoadedTables *loaded_tables() noexcept;
void set_loaded_tables(LoadedTables *tables) noexcept;

// Rapid-owned PFS thread keys, registered by the Rapid handler at startup.
extern PSI_thread_key rapid_populate_thread_key;
extern PSI_thread_key rapid_self_load_thread_key;
extern PSI_thread_key rapid_recovery_thread_key;
extern PSI_thread_key rapid_maintenance_thread_key;
extern PSI_thread_key rapid_parallel_part_thread_key;

Autopilot::SelfLoadManager *self_load_manager() noexcept;
std::shared_ptr<Utils::MemoryPool> &shannon_rpd_memory_pool() noexcept;
void set_self_load_manager(Autopilot::SelfLoadManager *manager) noexcept;
}  // namespace ShannonBase
#endif  //__SHANNONBASE_RPD_OBJECT_H__