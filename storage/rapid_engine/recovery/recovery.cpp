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

   The fundmental code for recovery.
*/
#include "storage/rapid_engine/recovery/recovery.h"
#include "storage/rapid_engine/autopilot/loader.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <new>
#include <thread>

#include "include/my_dbug.h"
#include "include/scope_guard.h"
#include "sql/dd/dd_kill_immunizer.h"  // dd::DD_kill_immunizer
#include "sql/debug_sync.h"
#include "sql/field.h"
#include "sql/handler.h"         // handler::ha_records
#include "sql/log.h"             // sql_print_error
#include "sql/mdl.h"             // MDL_SHARED_NO_WRITE
#include "sql/mysqld.h"          // connection_events_loop_aborted, mysql_real_data_home
#include "sql/partition_info.h"  // partition_info
#include "sql/sql_base.h"        // close_thread_tables
#include "sql/sql_class.h"       // THD
#include "sql/table.h"           // TABLE
#include "sql/transaction.h"

#include "storage/innobase/include/os0thread-create.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"  // loaded tables, RapidShare
#include "storage/rapid_engine/handler/ha_shannon_rapidpart.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/imcs/imcu.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/imcs/table0persistence.h"
#include "storage/rapid_engine/include/rapid_config.h"  // RpdEngineConfig::Configuration()
#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"  // recovery counters
#include "storage/rapid_engine/populate/log_binlog.h"
#include "storage/rapid_engine/populate/log_commons.h"
#include "storage/rapid_engine/populate/log_copy_info.h"
#include "storage/rapid_engine/populate/log_propagation.h"  // Populator::start
#include "storage/rapid_engine/recovery/recovery_load.h"
#include "storage/rapid_engine/trx/transaction.h"  // Transaction, TransactionCoordinator
#include "storage/rapid_engine/utils/background_session.h"
#include "storage/rapid_engine/utils/binlog_position.h"
#include "storage/rapid_engine/utils/utils.h"  // Util::open_table_by_name

namespace ShannonBase {
namespace Recovery {
// Identifies a RecoveryFramework job worker so shutdown can skip joining itself.
thread_local const RecoveryFramework *tls_job_framework{nullptr};

std::shared_ptr<Imcs::TablePersistenceManager> RecoveryManager::get_table_mgr(const std::string &db,
                                                                              const std::string &tbl) {
  const std::string key = db + '\x01' + tbl;
  std::shared_ptr<Slot> slot;
  {
    std::lock_guard lk(m_mutex);
    auto &entry = m_per_table[key];
    if (!entry) {
      auto created = std::make_shared<Slot>();
      created->mgr = std::make_shared<Imcs::TablePersistenceManager>(m_base_dir, db, tbl);
      entry = std::move(created);
    }
    slot = entry;
  }

  // open() reads both journals end to end; do it without the global mutex.
  std::call_once(slot->opened, [&] {
    if (!slot->mgr->open()) {
      slot->mgr->require_recovery();
      std::string log_msg = "RecoveryManager: could not open checkpoint storage for " + db + "." + tbl +
                            "; Rapid writes are disabled until recovery succeeds";
      LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    }
  });

  return slot->mgr;
}

std::shared_ptr<Imcs::TablePersistenceManager> RecoveryManager::table_manager(const std::string &db,
                                                                              const std::string &tbl) {
  return get_table_mgr(db, tbl);
}

bool RecoveryManager::checkpoint_imcu(const std::string &db, const std::string &tbl, Imcs::Imcu *imcu, uint64_t /*scn*/,
                                      bool *deferred) {
  if (deferred) *deferred = false;
  if (!imcu) return false;

  auto mgr = get_table_mgr(db, tbl);
  if (!mgr->checkpoint(imcu, 0, deferred)) return false;

  return true;
}

bool RecoveryManager::has_durable_checkpoint(const std::string &db, const std::string &tbl) {
  std::error_code ec;
  const auto dir = table_dir(db, tbl) / "checkpoints";
  if (!std::filesystem::is_directory(dir, ec)) return false;

  for (const auto &e : std::filesystem::directory_iterator(dir, ec)) {
    if (!ec && e.path().extension() == ".manifest") return true;
  }

  return false;
}

bool RecoveryManager::load_from_snapshots(const std::string &db, const std::string &tbl, Imcs::RpdTable *rpd_table,
                                          uint64_t *restored_generation) {
  DBUG_EXECUTE_IF("secondary_engine_rapid_snapshot_load_error", { return false; });

  if (!rpd_table) return false;

  std::error_code ec;
  const auto dir = table_dir(db, tbl);
  if (!std::filesystem::is_directory(dir, ec)) return false;

  auto mgr = get_table_mgr(db, tbl);
  // get_table_mgr retains a failed-open manager to block writes. Do not bypass
  // that failure by reading checkpoints directly (including a failed power cut).
  if (mgr->recovery_required()) return false;
  // A reload-required marker outranks any certificate on disk: the instance
  // that wrote it could not prove the image safe, and the marker lives outside
  // the capture journal so it is still readable when that journal is unusable.
  if (mgr->recovery_tainted()) {
    DBUG_PRINT("recovery", ("%s.%s is marked reload-required; rebuilding from InnoDB", db.c_str(), tbl.c_str()));
    return false;
  }

  auto &meta = rpd_table->meta();
  auto mem_pool = rpd_table->get_memory_pool();

  // Authoritative IMCU topology comes from the newest valid manifest; fall
  // back to older generations when the newest is corrupt (recover() selects
  // the actual generation to load from).
  std::vector<uint32_t> imcu_ids;
  {
    const auto gens = mgr->list_manifest_generations();  // ascending
    for (auto it = gens.rbegin(); it != gens.rend() && imcu_ids.empty(); ++it) {
      Imcs::RecoveryManifest manifest;
      if (mgr->load_manifest(*it, &manifest) != 0) continue;

      for (const auto &e : manifest.imcus) imcu_ids.push_back(e.imcu_id);
    }
    if (imcu_ids.empty()) return false;  // no valid checkpoint generation → slow lane
  }

  std::sort(imcu_ids.begin(), imcu_ids.end());
  imcu_ids.erase(std::unique(imcu_ids.begin(), imcu_ids.end()), imcu_ids.end());

  std::vector<std::shared_ptr<Imcs::Imcu>> imcu_holders;
  std::vector<Imcs::Imcu *> imcu_ptrs;
  imcu_holders.reserve(imcu_ids.size());
  imcu_ptrs.reserve(imcu_ids.size());

  for (const uint32_t imcu_id : imcu_ids) {
    auto imcu = rpd_table->locate_imcu(imcu_id);
    if (!imcu) {
      const row_id_t start = static_cast<row_id_t>(imcu_id) * meta.rows_per_imcu;
      imcu = std::make_shared<Imcs::Imcu>(rpd_table, meta, start, meta.rows_per_imcu, mem_pool);
      rpd_table->add_imcu(imcu);
    }
    imcu_holders.push_back(imcu);
    imcu_ptrs.push_back(imcu.get());
  }

  // recover() validates and loads the entire native column generation.
  size_t restored_snapshots{0};
  const int recover_error = mgr->recover(imcu_ptrs, restored_generation, &restored_snapshots);

  if (recover_error != 0) {
    DBUG_PRINT("recovery",
               ("RecoveryManager: %s.%s — checkpoint validation failed, recovery failed", db.c_str(), tbl.c_str()));
    return false;
  }

  // Replay wrote cells straight into the CUs, so the IMCU zone maps and the
  // table-level column statistics still describe the checkpoint rather than the
  // recovered state. Rebuild them before the table serves a query, otherwise
  // the optimizer would prune against min/max values that predate every
  // mutation just replayed.
  rpd_table->update_statistics(true);

  DBUG_PRINT("recovery", ("RecoveryManager: %s.%s — %zu IMCU(s), %zu snapshot(s) restored", db.c_str(), tbl.c_str(),
                          imcu_ptrs.size(), restored_snapshots));
  return true;
}

// Directory names are whatever the server handed us; with lower_case_table_names=2 a
// DML can use a different case than the directory, so match case-insensitively.
std::string pending_key(const std::string &db, const std::string &tbl) {
  std::string key = db + '\x01' + tbl;
  if (lower_case_table_names == 2) key.resize(my_casedn_str(files_charset_info, key.data()));
  return key;
}

void RecoveryManager::purge_table(const std::string &db, const std::string &tbl) {
  std::shared_ptr<Slot> slot;
  {
    std::lock_guard lk(m_mutex);
    const std::string key = db + '\x01' + tbl;
    auto it = m_per_table.find(key);
    if (it != m_per_table.end()) {
      slot = std::move(it->second);
      m_per_table.erase(it);
    }
  }

  if (slot && slot->mgr) slot->mgr->close();

  clear_recovery_pending(db, tbl);

  // The reload-required marker has a second copy outside the table directory;
  // removing the directory alone would leave it behind to force a pointless
  // reload of whatever table is later created under the same name.
  Imcs::TablePersistenceManager scratch(m_base_dir, db, tbl);
  if (!scratch.erase_store()) {
    (void)scratch.mark_recovery_taint();
    return;
  }
  scratch.clear_recovery_taint();

  const auto dir = table_dir(db, tbl);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  if (!ec) (void)DurableFileSystem::sync_directory(dir);
}

size_t RecoveryManager::scan_pending_recovery() {
  std::unordered_map<std::string, std::pair<std::string, std::string>> found;
  std::error_code ec;
  for (std::filesystem::directory_iterator db_it(m_base_dir, ec), end; !ec && db_it != end; db_it.increment(ec)) {
    std::error_code e2;
    if (!db_it->is_directory(e2) || e2) continue;

    for (std::filesystem::directory_iterator t_it(db_it->path(), e2), end2; !e2 && t_it != end2; t_it.increment(e2)) {
      std::error_code e3;
      if (!std::filesystem::exists(t_it->path() / "checkpoints", e3) || e3) continue;

      const std::string db = db_it->path().filename().string();
      const std::string tbl = t_it->path().filename().string();
      found.emplace(pending_key(db, tbl), std::make_pair(db, tbl));
    }
  }
  std::lock_guard lk(m_pending_mutex);
  m_pending = std::move(found);
  m_pending_count.store(m_pending.size(), std::memory_order_release);
  return m_pending.size();
}

void RecoveryManager::clear_recovery_pending(const std::string &db, const std::string &tbl) {
  std::lock_guard lk(m_pending_mutex);
  m_pending.erase(pending_key(db, tbl));
  m_pending_count.store(m_pending.size(), std::memory_order_release);
}

void RecoveryManager::note_unregistered_change(const char *db, const char *tbl) {
  if (m_pending_count.load(std::memory_order_acquire) == 0 || db == nullptr || tbl == nullptr) return;
  std::pair<std::string, std::string> names;
  const std::string key = pending_key(db, tbl);
  {
    std::lock_guard lk(m_pending_mutex);
    auto it = m_pending.find(key);
    if (it == m_pending.end()) return;
    names = it->second;
  }

  auto mgr = get_table_mgr(names.first, names.second);
  if (mgr->revoke_fast_recovery()) {
    clear_recovery_pending(names.first, names.second);
    std::string msg = "RecoveryManager: a source change reached " + names.first + "." + names.second +
                      " before its restart recovery finished; its on-disk image is revoked; "
                      "run ALTER TABLE SECONDARY_LOAD to reload from the primary";
    LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, msg.c_str());
    return;
  }
  // Neither revocation channel worked. Keep the table pending so the next change retries.
  std::string msg = "RecoveryManager: could not revoke the on-disk image of " + names.first + "." + names.second +
                    " after a source change; it may be stale";
  LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, msg.c_str());
}

void revoke_unregistered_table_image(const char *db, const char *tbl) noexcept {
  try {
    auto *scheduler = CheckpointScheduler::global();
    auto *manager = scheduler ? scheduler->recovery_manager() : nullptr;
    if (manager) manager->note_unregistered_change(db, tbl);
  } catch (const std::exception &e) {
    sql_print_warning("Rapid recovery revocation hook failed: %s", e.what());
  } catch (...) {
    // noexcept boundary: the hook runs on the DML path during startup/shutdown
    // and must never propagate an unknown exception.
    sql_print_warning("Rapid recovery revocation hook failed with an unknown exception");
  }
}

size_t RecoveryManager::revoke_all_on_disk() {
  scan_pending_recovery();
  std::vector<std::pair<std::string, std::string>> tables;
  {
    std::lock_guard lk(m_pending_mutex);
    for (const auto &[key, names] : m_pending) tables.push_back(names);
  }

  size_t revoked{0};
  for (const auto &[db, tbl] : tables) {
    if (get_table_mgr(db, tbl)->revoke_fast_recovery()) {
      ++revoked;
      clear_recovery_pending(db, tbl);
    } else {
      std::string msg = "RecoveryManager: could not revoke the on-disk image of " + db + "." + tbl;
      LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, msg.c_str());
    }
  }
  return revoked;
}

/*static*/ std::atomic<CheckpointScheduler *> CheckpointScheduler::s_global{nullptr};

bool CheckpointScheduler::start() {
  if (thread_is_active(m_thread)) return true;

  m_stop.store(false);
  m_thread = os_thread_create(rapid_recovery_thread_key, 0, &CheckpointScheduler::run, this);
  m_thread.start();

  DBUG_PRINT("recovery", ("CheckpointScheduler: started (interval=%lld s, dir=%s)",
                          static_cast<long long>(m_cfg.interval.count()), m_cfg.snapshot_base_dir.c_str()));
  return true;
}

void CheckpointScheduler::stop() {
  {
    std::lock_guard lk(m_mutex);
    m_stop.store(true);
  }

  m_cv.notify_all();
  if (thread_is_active(m_thread)) {
    m_thread.join();
    LogErr(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG, "CheckpointScheduler: stopped");
  }
}

void CheckpointScheduler::enqueue(const std::string &schema_name, const std::string &table_name) {
  {
    std::lock_guard lk(m_mutex);
    m_queue.emplace_back(schema_name, table_name);
  }
  m_cv.notify_one();
}

void CheckpointScheduler::run() {
  auto last_periodic_time = std::chrono::steady_clock::now();
  while (!m_stop.load(std::memory_order_acquire)) {
    {
      std::unique_lock lk(m_mutex);

      m_cv.wait_until(lk, last_periodic_time + m_cfg.interval, [this] { return m_stop.load() || !m_queue.empty(); });
    }
    if (m_stop.load()) break;

    // 1. Always process on-demand checkpoints if any were queued
    do_ondemand_checkpoints();

    // 2. Only run the global periodic checkpoint if the interval has actually expired
    auto now = std::chrono::steady_clock::now();
    if (now - last_periodic_time >= m_cfg.interval) {
      do_periodic_checkpoint();
      last_periodic_time = now;  // Reset periodic baseline
    }
  }
}

void CheckpointScheduler::do_ondemand_checkpoints() {
  std::vector<std::pair<std::string, std::string>> todo;
  {
    std::lock_guard lk(m_mutex);
    todo.swap(m_queue);
  }

  for (const auto &[db, tbl] : todo) {
    auto rpd_table = Imcs::Imcs::instance()->get_rpd_table_by_name(db, tbl);
    if (!rpd_table) continue;
    // Partitioned tables do not participate: see RpdTable::recovery_supported().
    if (!rpd_table->recovery_supported()) continue;

    uint64_t scn{0};
    rpd_table->foreach_imcu([&scn](Imcs::Imcu *imcu) {
      if (imcu) scn = std::max(scn, imcu->get_max_scn());
    });

    auto imcus = rpd_table->get_imcus();
    if (imcus.empty()) continue;

    // checkpoint() snapshots the whole table into one generation; trigger once.
    bool deferred{false};
    if (!m_mgr->checkpoint_imcu(db, tbl, imcus.front().get(), scn, &deferred) && !deferred) {
      std::string log_msg = "CheckpointScheduler: on-demand checkpoint failed " + db + "." + tbl;
      LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    }
  }
}

void CheckpointScheduler::do_periodic_checkpoint() {
  auto *imcs = Imcs::Imcs::instance();
  if (!imcs) return;

  imcs->for_each_table([this](Imcs::RpdTable *rpd_table) {
    if (!rpd_table) return;

    const auto &metadata = rpd_table->meta();
    auto state_manager = m_mgr->table_manager(metadata.db_name, metadata.table_name);
    if (!state_manager || !state_manager->checkpoint_table_state(metadata.table_id)) {
      const std::string message =
          "CheckpointScheduler: table metadata checkpoint failed " + metadata.db_name + "." + metadata.table_name;
      LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, message.c_str());
    }
    // Partitioned tables do not participate: see RpdTable::recovery_supported().
    if (!rpd_table->recovery_supported()) return;

    const auto db = rpd_table->meta().db_name;
    const auto tbl = rpd_table->meta().table_name;

    uint64_t scn{0};
    rpd_table->foreach_imcu([&scn](Imcs::Imcu *imcu) {
      if (imcu) scn = std::max(scn, imcu->get_max_scn());
    });
    auto *persistence = rpd_table->recovery_manager();
    auto *tracker = persistence ? persistence->notifications() : nullptr;
    if (!tracker || !tracker->needs_checkpoint()) return;

    for (const auto &im : rpd_table->get_imcus()) {
      if (im) {
        (void)m_mgr->checkpoint_imcu(db, tbl, im.get(), scn);
        break;
      }
    }
  });
}

using Populate::configured_change_propagation_mode;
using Populate::CopyInfoMode;
using Populate::propagation_backend_available;
using Populate::propagation_mode_mutex;

namespace {
SourceValidationResult verify_recovered_rows(THD *thd, TABLE *source, Imcs::Table &recovered,
                                             std::chrono::steady_clock::time_point deadline) {
  try {
    auto &meta = recovered.meta();
    Rapid_load_context load_ctx{source->s->db.str, source->s->table_name.str};
    load_ctx.m_thd = thd;
    load_ctx.m_table = source;

    Rapid_scan_context scan_ctx;
    scan_ctx.m_thd = thd;
    scan_ctx.m_table_name = meta.table_name;
    scan_ctx.m_extra_info.m_trxid = 0;
    scan_ctx.m_extra_info.m_scn = TransactionCoordinator::instance().get_current_scn();

    std::vector<uint32> projection;
    for (uint32 col = 0; col < meta.fields.size(); ++col) {
      if (!source->field[col]->is_flag_set(NOT_SECONDARY_FLAG)) projection.push_back(col);
    }

    Imcs::RowBuffer primary(meta.num_columns);
    Imcs::RowBuffer restored(meta.num_columns);
    Utils::ColumnMapGuard read_all(source, Utils::ColumnMapGuard::TYPE::READ);
    if (source->file->ha_rnd_init(true)) return SourceValidationResult::UNAVAILABLE;

    auto end_scan = create_scope_guard([&] { source->file->ha_rnd_end(); });
    const auto cancelled = [&] { return thd->killed || std::chrono::steady_clock::now() >= deadline; };

    uint64_t source_rows{0};
    for (;;) {
      if (cancelled()) return SourceValidationResult::UNAVAILABLE;

      const int rc = source->file->ha_rnd_next(source->record[0]);
      if (rc == HA_ERR_END_OF_FILE) break;
      if (rc != 0 || thd->is_error()) return SourceValidationResult::UNAVAILABLE;

      const auto rowid = recovered.locate_row(&load_ctx, source->record[0]);
      auto imcu = recovered.locate_imcu_by_rowid(rowid);
      if (!imcu || !imcu->read_row(&scan_ctx, rowid - imcu->get_start_row(), projection, restored))
        return SourceValidationResult::MISMATCH;

      if (primary.zero_copy_from_mysql_fields(&load_ctx, source->record[0], meta.fields, meta.col_offsets.data(),
                                              meta.null_byte_offsets.data(), meta.null_bitmasks.data()))
        return SourceValidationResult::UNAVAILABLE;

      for (uint32 col : projection) {
        const auto &expected = *primary.get_column(col);
        const auto &actual = *restored.get_column(col);
        if (expected.flags.is_null != actual.flags.is_null) return SourceValidationResult::MISMATCH;

        if (expected.flags.is_null) continue;

        if (expected.length != actual.length ||
            (expected.length != 0 &&
             (!expected.data || !actual.data || std::memcmp(expected.data, actual.data, expected.length) != 0)))
          return SourceValidationResult::MISMATCH;
      }
      ++source_rows;
    }
    // The primary key gives an injective match for every primary row. A
    // second count of visible Rapid rows detects rows absent from the source.
    const auto recovered_rows = recovered.count_visible_rows(&scan_ctx);
    if (cancelled() || thd->is_error()) return SourceValidationResult::UNAVAILABLE;

    return recovered_rows == source_rows ? SourceValidationResult::VERIFIED : SourceValidationResult::MISMATCH;
  } catch (const std::bad_alloc &) {
    return SourceValidationResult::UNAVAILABLE;
  }
}
}  // namespace

bool RecoveryJob::execute() {
  std::shared_lock mode_lock(propagation_mode_mutex);
  if (!propagation_backend_available(configured_change_propagation_mode.load())) return false;

  const auto &info = m_table_info;
  // Once the table is registered, or its previous image has been discarded, capture
  // (or the absence of an image) covers it and the pending-recovery fence can go.
  auto settle_pending = [&info]() {
    auto *sched = CheckpointScheduler::global();
    auto *recovery = sched ? sched->recovery_manager() : nullptr;
    if (recovery) recovery->clear_recovery_pending(info.schema_name, info.table_name);
  };

  DBUG_PRINT("recovery", ("RecoveryJob::execute - %s.%s (partitioned=%d)", info.schema_name.c_str(),
                          info.table_name.c_str(), info.is_partitioned ? 1 : 0));

  // Skip if already present in IMCS (idempotent).
  if (loaded_tables()->get(info.schema_name, info.table_name)) {
    settle_pending();
    DBUG_PRINT("recovery",
               ("RecoveryJob: skip %s.%s - already in IMCS", info.schema_name.c_str(), info.table_name.c_str()));
    return true;
  }

  Utils::BackgroundSession session;
  if (!session.is_valid()) {
    std::string log_msg = "RecoveryJob: cannot create admin session for " + info.schema_name + "." + info.table_name;
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    return false;
  }

  THD *thd = session.thd();
  auto &framework = RecoveryFramework::instance();
  if (!framework.register_session(thd)) return false;

  auto unregister_session = create_scope_guard([&] { framework.unregister_session(thd); });

  // A revoked or uninspectable recovery image requires an explicit user load.
  // Decide before taking source MDL: AP failure must not trigger a primary scan
  // or hold a source write lock merely to rediscover the known failure.
  auto *scheduler = CheckpointScheduler::global();
  auto *recovery = scheduler ? scheduler->recovery_manager() : nullptr;
  auto manager = recovery ? recovery->table_manager(info.schema_name, info.table_name) : nullptr;
  std::unique_lock<std::mutex> recovery_lock;
  if (manager) recovery_lock = std::unique_lock<std::mutex>(manager->recovery_mutex());

  // MDL_SHARED_NO_WRITE is compatible with another recovery job. Recheck after
  // serializing the table so a second job cannot replay into the first image.
  if (loaded_tables()->get(info.schema_name, info.table_name)) {
    settle_pending();
    return true;
  }

  auto reject_revoked_image = [&]() {
    if (!manager || (!manager->recovery_required() && !manager->recovery_tainted())) return false;

    const std::string message = "RecoveryJob: " + info.schema_name + "." + info.table_name +
                                " recovery eligibility is revoked or cannot be verified; automatic recovery stopped; "
                                "run ALTER TABLE SECONDARY_LOAD to reload from the primary";
    LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, message.c_str());
    // Retain pending ownership and the old image's fence until SECONDARY_LOAD
    // resets the epoch. Returning failure does not change the primary commit.
    return true;
  };
  if (reject_revoked_image()) return false;

  DBUG_SIGNAL_WAIT_FOR(thd, "rapid_pause_restart_recovery", "rapid_restart_recovery_paused",
                       "rapid_restart_recovery_continue");
  if (thd->killed) return false;

  // Source state remains authoritative. Fast recovery requires a matching
  // column checkpoint and complete committed MySQL binlog history.
  // Block source DML and DDL until the primary scan, registration and
  // propagation startup are complete. Otherwise a source commit can fall
  // between the scan and registration, when capture still ignores this table.
  // Utils::BackgroundSession releases this transaction-duration lock on all exits.
  MDL_request source_lock;
  MDL_REQUEST_INIT(&source_lock, MDL_key::TABLE, info.schema_name.c_str(), info.table_name.c_str(), MDL_SHARED_NO_WRITE,
                   MDL_TRANSACTION);
  if (thd->mdl_context.acquire_lock(&source_lock, thd->variables.lock_wait_timeout)) {
    if (thd->killed) return false;
    std::string log_msg =
        "RecoveryJob: cannot lock " + info.schema_name + "." + info.table_name + " for a consistent primary reload";
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    return false;
  }

  // A user SECONDARY_LOAD may have completed while we waited for the lock.
  if (loaded_tables()->get(info.schema_name, info.table_name)) {
    settle_pending();
    return true;
  }

  // A source writer can revoke the image while we wait for MDL. Recheck at
  // the stable source cut instead of falling through to an automatic reload.
  if (reject_revoked_image()) return false;
  m_source_validation_failed = false;

  if (try_snapshot_recovery(thd)) {
    settle_pending();
    RapidMonitor::rapid_counters().recovery_storage_restores.fetch_add(1, std::memory_order_relaxed);
    start_change_propagation();
    schedule_checkpoint_async();
    std::string log_msg = "RecoveryJob: " + info.schema_name + "." + info.table_name +
                          " recovered from checkpoint and committed MySQL binlog";
    LogErr(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    return true;
  }

  if (thd->killed || reject_revoked_image()) return false;

  // A requested FULL check cannot silently fall back to FAST or trigger an
  // automatic source reload. Keep the failed table unpublished for user load.
  if (m_source_validation_failed) {
    if (manager) manager->require_recovery();
    const std::string message = "RecoveryJob: " + info.schema_name + "." + info.table_name +
                                " recovery eligibility is revoked or cannot be verified; automatic recovery stopped; "
                                "full source validation failed or is unavailable; "
                                "run ALTER TABLE SECONDARY_LOAD to reload from the primary";
    LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, message.c_str());
    return false;
  }

  // A reload renumbers every row from InnoDB, so nothing on disk for this
  // table describes the layout that is about to exist.  Start a fresh LSN epoch
  // before the reload so the first DML after publication belongs to the new
  // epoch, once the source write lock is released.
  //
  // This throws away whatever checkpoint state the table had. Say so, with the
  // reason, before it happens, including in release builds.
  {
    std::string log_msg = "RecoveryJob: " + info.schema_name + "." + info.table_name +
                          " has no complete, compatible binlog checkpoint anchor; rebuilding from InnoDB "
                          "and discarding its previous recovery epoch";
    LogErr(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
  }

  if (!discard_stale_recovery_state()) {
    std::string log_msg = "RecoveryJob: refusing to reload " + info.schema_name + "." + info.table_name +
                          " because its previous recovery epoch could not be safely discarded";
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    return false;
  }

  settle_pending();  // nothing on disk describes the old image any more

  const auto t1 = std::chrono::steady_clock::now();
  bool ok = info.is_partitioned ? reload_partitioned_table(thd) : reload_normal_table(thd);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count();
  if (ok) {
    RapidMonitor::rapid_counters().recovery_primary_reloads.fetch_add(1, std::memory_order_relaxed);
    DBUG_PRINT("recovery", ("RecoveryJob: [RELOAD] successfully reloaded %s.%s in %ld ms — snapshot scheduled",
                            info.schema_name.c_str(), info.table_name.c_str(), ms));
  } else {
    std::string log_msg = "RecoveryJob: [RELOAD] FAILED to reload " + info.schema_name + "." + info.table_name +
                          " after " + std::to_string(ms) + " ms (recovery continues)";
    LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
  }

  // Checkpoint the new epoch for subsequent binlog recovery.
  // Partitioned tables are excluded:
  // they have no per-partition checkpoint identity to snapshot against.
  if (ok && !info.is_partitioned) schedule_checkpoint_async();
  if (ok) start_change_propagation();

  return ok;
}

/**
  Bring change propagation up for a table this job just restored.

  ALTER TABLE ... SECONDARY_LOAD does this at the end of ha_rapid::load_table(),
  but recovery loads a table without going through the handler. Without this
  call the coordinator thread never starts, and the first DML after the restart
  takes the "captured a change while propagation is stopped" branch in
  PopulatorImpl::write_buffer_impl(): the table is quarantined for good, its
  contents freeze at the restored state, and Rapid reads it as stale until
  someone reloads it by hand.

  start() is idempotent -- it no-ops once the coordinator is running -- so
  calling it per recovered table costs nothing after the first.
*/
void RecoveryJob::start_change_propagation() const { ShannonBase::Populate::Populator::start(); }

bool RecoveryJob::try_snapshot_recovery(THD *thd) {
  // A partitioned table has no usable snapshot: its partitions never wrote one
  // (see RpdTable::recovery_supported()), and any generation left behind by an
  // older build describes only whichever partition triggered it.  Rebuild from
  // InnoDB.
  if (m_table_info.is_partitioned) return false;

  auto *sched = CheckpointScheduler::global();
  if (!sched) return false;

  auto *mgr = sched->recovery_manager();
  if (!mgr) return false;

  const auto &info = m_table_info;
  auto table_manager = mgr->table_manager(info.schema_name, info.table_name);
  auto *capture = table_manager ? table_manager->notifications() : nullptr;
  if (!capture) return false;  // no notification tracker
  // Bail before creating anything: this lane must not publish a table whose
  // previous image was revoked. load_from_snapshots() repeats the check, which
  // is what actually guards every caller.
  if (table_manager->recovery_tainted()) return false;
  std::lock_guard capture_gate(capture->mutex());

  // Is there a snapshot on disk?
  if (!mgr->has_durable_checkpoint(info.schema_name, info.table_name)) return false;

  // Create empty in-memory table structure (schema metadata).
  Utils::TableGuard source_guard(thd, info.schema_name, info.table_name, TL_READ_WITH_SHARED_LOCKS);
  TABLE *source = source_guard.get();
  if (!source) {
    DBUG_PRINT("recovery",
               ("RecoveryJob(snapshot): cannot open %s.%s", info.schema_name.c_str(), info.table_name.c_str()));
    return false;
  }

  // A table without a stable unique row identity takes the primary reload lane.
  if (source->s->primary_key == MAX_KEY) return false;

  Rapid_load_context ctx{info.schema_name, info.table_name};
  ctx.m_thd = thd;
  ctx.m_table = source;
  ctx.m_table_id = source->file->get_table_id();

  const auto table_id = ctx.m_table_id;
  const int rc = Imcs::Imcs::instance()->create_table_memo(&ctx, source);
  source_guard.close();
  source = nullptr;

  if (rc != SHANNON_SUCCESS) {
    DBUG_PRINT("recovery", ("RecoveryJob(snapshot): create_table_memo failed for %s.%s", info.schema_name.c_str(),
                            info.table_name.c_str()));
    return false;
  }

  // From here on the table has an entry in IMCS.  Every failure below has to
  // take it back out again: execute() falls through to the slow lane, whose
  // guard_load() sees a pre-existing entry and therefore does not clean up,
  // create_table_memo()'s emplace() is a no-op on an existing key, and
  // load_table_impl() then appends the whole InnoDB table on top of the rows
  // the fast lane had already restored -- duplicate rows, duplicate ART keys.
  bool published{false};
  auto drop_partial_table = create_scope_guard([&]() {
    if (!published) Imcs::Imcs::instance()->cleanup(table_id);
  });

  auto rpd_table = Imcs::Imcs::instance()->get_rpd_table_by_name(info.schema_name, info.table_name);
  if (!rpd_table) return false;

  // Restore committed column state before applying committed source changes.
  uint64_t generation{0};
  if (!mgr->load_from_snapshots(info.schema_name, info.table_name, rpd_table.get(), &generation)) return false;

  Imcs::RecoveryManifest manifest;
  if (table_manager->load_manifest(generation, &manifest) != 0) return false;

  TransactionCoordinator::instance().observe_commit_scn(manifest.persisted_scn);

  // Reconnect Field* (cannot be serialised; patch from live TABLE).
  TABLE *patched_src{nullptr};
  if (!reconstruct_field_pointers(thd, rpd_table.get(), patched_src)) return false;

  // Rebuild the ART indexes from the restored column cells before binlog
  // mutations run through normal row/index maintenance. Without this the table
  // comes back with empty indexes, and an empty ART does not fall back to a
  // scan -- an indexed lookup just finds nothing. The full scan stays correct,
  // so the damage is silent: SELECT ... WHERE pk = ? answers zero rows on a
  // table that plainly holds the row.
  //
  // It runs after reconstruct_field_pointers() because the key codec encodes out of a
  // record image, which needs Fields bound to this TABLE.
  Utils::TableGuard patched_guard(thd, patched_src);
  auto *table_impl = dynamic_cast<Imcs::Table *>(rpd_table.get());
  if (table_impl == nullptr) return false;

  if (table_impl->rebuild_indexes(&ctx, patched_src) != SHANNON_SUCCESS) {
    // Fall back to the slow lane rather than publish a table whose indexes
    // disagree with its rows. drop_partial_table takes the IMCS entry back out.
    sql_print_warning("RecoveryJob(snapshot): %s could not rebuild its indexes; recovery rejected",
                      ctx.m_sch_tb_name.c_str());
    return false;
  }

  rpd_table->foreach_imcu([](Imcs::Imcu *imcu) {
    if (imcu) TransactionCoordinator::instance().observe_commit_scn(imcu->get_max_scn());
  });

  ShannonBase::Populate::DML::CopyInfoParser parser;
  ctx.m_table = patched_src;
  bool replayed =
      Populate::BinlogReplay::replay(thd, patched_src, manifest.binlog, [&](Populate::change_record_buff_t &record) {
        record.m_table_id = table_id;
        record.m_source_trx_id = 0;  // recovered committed system version, not a live writer
        return parser.apply_change(ctx, record, 0).status == Populate::LogParser::ChangeApplyResult::Status::APPLIED;
      });
  if (!replayed) return false;

  // Replay belongs to the unpublished base image. Another table may hold
  // the global SCN below our replay commits, including at first attachment
  // to an existing binlog consumer. No reader can need this private history.
  // Fold committed deltas into the base without moving the global read view.
  rpd_table->foreach_imcu([&](Imcs::Imcu *imcu) {
    if (!imcu) return;
    std::unique_lock lock(imcu->mutation_mutex());
    if (auto *journal = imcu->get_transaction_journal()) journal->purge(UINT64_MAX);
    for (uint32 col = 0; col < rpd_table->meta().fields.size(); ++col) {
      if (auto *cu = imcu->get_cu(col)) cu->purge_versions(nullptr, UINT64_MAX);
    }
  });

  auto validation = m_source_validation;

  DBUG_EXECUTE_IF("rapid_recovery_full_validation_unavailable", {
    validation.mode = SourceValidationMode::FULL;
    validation.validator.reset();
  });

  const SourceValidationContext validation_context{
      thd, patched_src, rpd_table.get(), &manifest,
      std::chrono::steady_clock::now() +
          std::chrono::milliseconds(RpdEngineConfig::Configuration().query_sync_timeout_ms)};
  auto validation_result = validation.validate(validation_context);
  if (validation_result == SourceValidationResult::SKIPPED)
    validation_result = verify_recovered_rows(thd, patched_src, *table_impl, validation_context.deadline);

  if (thd->killed || thd->is_error()) validation_result = SourceValidationResult::UNAVAILABLE;

  if (validation_result != SourceValidationResult::VERIFIED) {
    m_source_validation_failed = true;
    return false;
  }

  capture->initialize(Utils::BinlogPositionReader::current_position());
  rpd_table->update_statistics(true);
  published = register_in_loaded_tables(thd, patched_src, rpd_table.get());
  if (published) {
    RpdMirror::update_rpd_meta_info(&ctx, patched_src, RpdMirror::LoadMetaStage::END);
    auto mirror = RpdMirror::Registry::find(info.schema_name + "." + info.table_name);
    if (mirror)
      mirror->with_meta([&](rpd_table_meta_info_t &meta) {
        meta.snapshot_scn = manifest.snapshot_scn;
        meta.persisted_scn = manifest.persisted_scn;
      });
  }
  return published;
}

bool RecoveryJob::reconstruct_field_pointers(THD *thd, Imcs::RpdTable *rpd_table, TABLE *&out_source) {
  const auto &info = m_table_info;

  Utils::TableGuard source_guard(thd, info.schema_name, info.table_name, TL_READ_WITH_SHARED_LOCKS);
  out_source = nullptr;
  if (!source_guard.get()) {
    std::string log_msg =
        "RecoveryJob(snapshot): cannot open " + info.schema_name + "." + info.table_name + " to patch Field*";
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    return false;
  }

  // Bind the Field clones the table itself owns (Table::Table clones them into its
  // mem_root, and the normal load path uses those). The Fields of out_source belong
  // to a TABLE that the caller closes right after publication; a CU holding one of
  // them would dangle from then on.
  const auto &fields = rpd_table->meta().fields;
  rpd_table->foreach_imcu([&](Imcs::Imcu *imcu) {
    if (!imcu) return;
    for (uint i = 0; i < fields.size(); ++i) {
      Field *f = fields[i].source_fld;
      if (f) imcu->reconstruct_cu_field(i, f, f->charset());
    }
  });

  out_source = source_guard.release();
  return true;
}

bool RecoveryJob::register_in_loaded_tables(THD *thd, TABLE *source, Imcs::RpdTable *rpd_table) {
  const auto &info = m_table_info;

  rpd_table->meta().total_rows.store(rpd_table->count_total_rows(), std::memory_order_relaxed);

  auto m_share = std::make_shared<RapidShare>(*source);
  m_share->is_partitioned = info.is_partitioned;
  m_share->m_tableid = source->file->get_table_id();

  bool registered{false};
  auto rollback_registration = create_scope_guard([&] {
    if (registered) return;

    auto *scheduler = CheckpointScheduler::global();
    auto *recovery = scheduler ? scheduler->recovery_manager() : nullptr;
    if (recovery) recovery->table_manager(info.schema_name, info.table_name)->require_recovery();

    Populate::CommittedBinlog::detach(m_share->m_tableid);
    loaded_tables()->erase(info.schema_name.c_str(), info.table_name.c_str());
    Imcs::Imcs::instance()->cleanup(m_share->m_tableid);
  });

  if (thd->killed) return false;
  // Source MDL excludes writes until propagation is attached and publication
  // completes. Readers must never see a share whose attach can still fail.
  if (configured_change_propagation_mode.load() == CopyInfoMode::COMMITTED_BINLOG &&
      !Populate::CommittedBinlog::attach(thd, source, Utils::BinlogPositionReader::current_position())) {
    Populate::QuarantinePropagationTable(m_share->m_tableid);
    return false;
  }

  DBUG_EXECUTE_IF("rapid_recovery_publish_failure", { return false; });

  loaded_tables()->add(source->s->db.str, source->s->table_name.str, m_share);
  if (!loaded_tables()->get(source->s->db.str, source->s->table_name.str)) {
    // Runs on the recovery admin session: there is no client to raise this to.
    std::string log_msg = "RecoveryJob(snapshot): " + info.schema_name + "." + info.table_name +
                          " did not register in IMCS after restore";
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    return false;
  }
  registered = true;
  return true;
}

bool RecoveryJob::discard_stale_recovery_state() {
  auto *sched = CheckpointScheduler::global();
  if (!sched) return true;

  auto *mgr = sched->recovery_manager();
  if (!mgr) return true;

  auto tbl_mgr = mgr->table_manager(m_table_info.schema_name, m_table_info.table_name);
  if (!tbl_mgr) return false;

  if (!tbl_mgr->reset_epoch()) {
    std::string log_msg = "RecoveryJob: could not reset the recovery epoch for " + m_table_info.schema_name + "." +
                          m_table_info.table_name + "; checkpointing is disabled for this table until restart";
    LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    return false;
  }
  // The table is about to be rebuilt from InnoDB, so the earlier "must reload"
  // decision has been discharged.
  tbl_mgr->clear_recovery_taint();
  return true;
}

void RecoveryJob::schedule_checkpoint_async() {
  if (auto *sched = CheckpointScheduler::global()) sched->enqueue(m_table_info.schema_name, m_table_info.table_name);
}

bool RecoveryJob::reload_normal_table(THD *thd) {
  const auto &info = m_table_info;

  Utils::TableGuard source_guard(thd, info.schema_name, info.table_name, TL_READ_WITH_SHARED_LOCKS);
  TABLE *source = source_guard.get();
  if (!source) {
    std::string log_msg = "RecoveryJob: cannot open table " + info.schema_name + "." + info.table_name + " for reading";
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    return false;
  }

  Rapid_load_context context{info.schema_name, info.table_name};
  context.m_thd = thd;
  context.m_table = source;
  context.m_table_id = source->file->get_table_id();
  auto &coordinator = TransactionCoordinator::instance();
  const uint64_t load_scn = coordinator.allocate_scn();
  if (!load_scn) return false;
  auto abandon_scn = create_scope_guard([&] { coordinator.abandon_commit_scn(load_scn); });
  context.m_extra_info.m_scn = load_scn;
  // Bulk source loads create committed baseline rows without DML journals.
  context.m_extra_info.m_oper = ShannonBase::Rapid_context::extra_info_t::OperType::LOAD;

  RpdMirror::update_rpd_meta_info(&context, source, RpdMirror::LoadMetaStage::BEGIN);
  int result = ha_rapid::load_table(&context, source);
  if (result == SHANNON_SUCCESS) {
    auto table =
        Imcs::Imcs::instance()->get_rpd_table<std::shared_ptr<ShannonBase::Imcs::RpdTable>>(context.m_table_id);
    if (!table || !register_in_loaded_tables(thd, source, table.get())) {
      result = HA_ERR_GENERIC;
    } else {
      RpdMirror::update_rpd_meta_info(&context, source, RpdMirror::LoadMetaStage::END);
    }
  }
  if (result != SHANNON_SUCCESS) return false;
  coordinator.observe_commit_scn(load_scn);
  abandon_scn.release();
  return true;
}

bool RecoveryJob::reload_partitioned_table(THD *thd) {
  const auto &info = m_table_info;

  Utils::TableGuard source_guard(thd, info.schema_name, info.table_name, TL_READ_WITH_SHARED_LOCKS);
  TABLE *source = source_guard.get();
  if (!source) {
    std::string log_msg =
        "RecoveryJob: cannot open partitioned table " + info.schema_name + "." + info.table_name + " for reading";
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, log_msg.c_str());
    return false;
  }

  Rapid_load_context context{info.schema_name, info.table_name};
  context.m_thd = thd;
  context.m_table = source;
  context.m_table_id = source->file->get_table_id();
  // Bulk source loads create committed baseline rows without DML journals.
  context.m_extra_info.m_oper = ShannonBase::Rapid_context::extra_info_t::OperType::LOAD;

  // The load path stamps every row with the loading transaction's id and SCN.
  context.m_trx = Transaction::get_or_create_trx(thd);
  if (context.m_trx == nullptr) {
    sql_print_error("RecoveryJob: cannot start a Rapid transaction for %s", context.m_sch_tb_name.c_str());
    return false;
  }
  auto &coordinator = TransactionCoordinator::instance();
  const uint64_t load_scn = coordinator.allocate_scn();
  if (!load_scn) return false;
  auto abandon_scn = create_scope_guard([&] { coordinator.abandon_commit_scn(load_scn); });
  context.m_trx->begin_stmt();
  context.m_extra_info.m_trxid = context.m_trx->get_id();
  context.m_extra_info.m_scn = load_scn;

  RpdMirror::update_rpd_meta_info(&context, source, RpdMirror::LoadMetaStage::BEGIN);
  int result = ha_rapidpart::load_table(&context, source);

  bool success = (result == SHANNON_SUCCESS);
  if (success) {
    success = context.m_trx->commit() == SHANNON_SUCCESS;
    if (!success) Imcs::Imcs::instance()->cleanup(context.m_table_id);
  } else {
    context.m_trx->rollback_stmt();
  }
  DBUG_PRINT("recovery", ("reload_partitioned_table: load_table %s for %s.%s%s", success ? "succeeded" : "failed",
                          info.schema_name.c_str(), info.table_name.c_str(),
                          success ? "" : (std::string(" (err=") + std::to_string(result) + ")").c_str()));

  if (success) {
    auto table =
        Imcs::Imcs::instance()->get_rpd_table<std::shared_ptr<ShannonBase::Imcs::RpdTable>>(context.m_table_id);
    success = table && register_in_loaded_tables(thd, source, table.get());
    if (success) RpdMirror::update_rpd_meta_info(&context, source, RpdMirror::LoadMetaStage::END);
  }

  if (!success) return false;
  coordinator.observe_commit_scn(load_scn);
  abandon_scn.release();
  return true;
}

bool DDWorker::start() {
  if (thread_is_active(m_thread)) return true;

  m_stop.store(false, std::memory_order_release);
  m_done.store(false, std::memory_order_release);

  m_thread = os_thread_create(rapid_recovery_thread_key, 0, &DDWorker::run, this);
  m_thread.start();
  DBUG_PRINT("recovery", ("DDWorker: background thread started"));
  return true;
}

void DDWorker::stop() {
  {
    std::unique_lock<std::mutex> lk(m_mutex);
    m_stop.store(true, std::memory_order_release);
  }
  m_cv.notify_all();
  if (thread_is_active(m_thread)) {
    m_thread.join();
    DBUG_PRINT("recovery", ("DDWorker: background thread stopped"));
  }
}

void DDWorker::run() {
  if (!Utils::Util::wait_for_server_bootup(300, [this] { return m_stop.load(std::memory_order_acquire); })) {
    m_done.store(true, std::memory_order_release);
    return;
  }

  if (m_stop.load(std::memory_order_acquire)) {
    m_done.store(true, std::memory_order_release);
    return;
  }

  Utils::BackgroundSession session;
  if (!session.is_valid()) {
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, "DDWorker: failed to create admin session");
    m_done.store(true, std::memory_order_release);
    return;
  }
  THD *thd = session.thd();

  {
    const dd::DD_kill_immunizer kill_immunizer(thd);
    std::vector<SecondaryLoadedTable> found;
    bool incomplete{false};
    int ret = LoadFlagManager::instance().query_loaded_tables(thd, found, &incomplete);
    if (ret == 0 && incomplete)
      LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
             "DDWorker: the data dictionary walk skipped at least one schema; its loaded tables are not recovered");
    if (ret != 0) {
      std::string warning_str = "DDWorker: query_loaded_tables failed with error code " + std::to_string(ret);
      LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, warning_str.c_str());
      m_done.store(true, std::memory_order_release);
      return;
    }

    DBUG_PRINT("recovery", ("DDWorker: found %zu table(s) with secondary_load=1 in Data "
                            "Dictionary",
                            found.size()));
    m_found_tables = std::move(found);
  }
  m_done.store(true, std::memory_order_release);
}

bool RecoveryFramework::is_global_state_empty() const {
  std::atomic<size_t> count{0};
  Imcs::Imcs::instance()->for_each_table([&count](Imcs::RpdTable *) { count++; });
  return count.load() == 0;
}

std::string RecoveryFramework::resolve_snapshot_dir() {
  if (!ShannonBase::RpdEngineConfig::Configuration().snapshot_dir.empty())
    return ShannonBase::RpdEngineConfig::Configuration().snapshot_dir;

  return std::string(mysql_real_data_home) + "/rapid_snapshots";
}

void RecoveryFramework::invalidate_external_global_state() {
  // No scheduler runs this session, so nothing captures source changes. Every
  // image and journal left on disk by an earlier session would keep a valid
  // certificate while going stale; revoke them so a later restart with the flag ON
  // reloads from the primary instead of fast-restoring them.
  RecoveryManager on_disk(resolve_snapshot_dir());
  const size_t revoked = on_disk.revoke_all_on_disk();
  if (revoked > 0) {
    std::string msg = "RecoveryFramework: rapid_reload_on_restart=OFF - revoked the on-disk recovery images of " +
                      std::to_string(revoked) + " table(s); they will be reloaded if the flag is turned back on";
    LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, msg.c_str());
  }
}

void RecoveryFramework::process_external_global_state() {
  if (!ShannonBase::RpdEngineConfig::Configuration().reload_on_restart) {
    if (m_global_state_empty.load()) invalidate_external_global_state();
    return;
  }

  const std::string snap_dir = resolve_snapshot_dir();

  std::error_code ec;
  std::filesystem::create_directories(snap_dir, ec);
  if (ec) {
    std::string warning_str = "RecoveryFramework: cannot create snapshot dir '" + snap_dir + "': " + ec.message() +
                              " - snapshots will be unavailable this session";
    LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, warning_str.c_str());
  }

  uint32_t interval_secs = (ShannonBase::RpdEngineConfig::Configuration().snapshot_interval_secs > 0)
                               ? ShannonBase::RpdEngineConfig::Configuration().snapshot_interval_secs
                               : 300u;

  DBUG_EXECUTE_IF("rapid_table_state_test_tick", { interval_secs = 1; });

  CheckpointScheduler::Config chk_cfg;
  chk_cfg.snapshot_base_dir = snap_dir;
  chk_cfg.interval = std::chrono::seconds(interval_secs);

  m_checkpoint_scheduler = std::make_unique<CheckpointScheduler>(chk_cfg);
  if (m_checkpoint_scheduler->start()) {
    CheckpointScheduler::set_global(m_checkpoint_scheduler.get());
    // Runs in plugin init, before connections: from here until each table's
    // RecoveryJob settles it, a source change to a table with an on-disk image
    // revokes that image (see RecoveryManager::note_unregistered_change).
    const size_t pending = m_checkpoint_scheduler->recovery_manager()->scan_pending_recovery();
    DBUG_PRINT("recovery", ("RecoveryFramework: CheckpointScheduler started, %zu table(s) awaiting recovery", pending));
  } else {
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
           "RecoveryFramework: CheckpointScheduler failed to start — "
           "checkpoint maintenance unavailable this session");
    m_checkpoint_scheduler.reset();
  }

  m_dd_worker = std::make_unique<DDWorker>();
  if (!m_dd_worker->start()) {
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
           "RecoveryFramework: failed to start DDWorker - "
           "restart reload will not be performed");
    m_dd_worker.reset();
  }
}

void RecoveryFramework::dispatch_jobs(const std::vector<SecondaryLoadedTable> &tables) {
  if (tables.empty()) {
    LogErr(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG, "RecoveryFramework: no tables to reload");
    return;
  }

  DBUG_PRINT("recovery", ("RecoveryFramework: dispatching reload jobs for %zu table(s)", tables.size()));

  // Each job holds a THD, an MDL lock and (on the slow lane) a full primary scan;
  // one thread per table would start thousands at once on a large instance.
  constexpr size_t kMaxParallelRecoveryJobs{8};

  auto jobs = std::make_shared<const std::vector<SecondaryLoadedTable>>(tables);
  auto next = std::make_shared<std::atomic<size_t>>(0);
  for (size_t worker = 0; worker < std::min(kMaxParallelRecoveryJobs, tables.size()); ++worker) {
    if (m_stopped.load(std::memory_order_acquire)) break;

    m_active_jobs.fetch_add(1, std::memory_order_relaxed);
    IB_thread job_thread = os_thread_create(rapid_recovery_thread_key, 0, [this, jobs, next]() {
      const RecoveryFramework *previous_framework = tls_job_framework;
      tls_job_framework = this;
      auto clear_framework = create_scope_guard([previous_framework] { tls_job_framework = previous_framework; });
      auto finish_worker = create_scope_guard([this] {
        {
          std::lock_guard<std::mutex> lk(m_jobs_mutex);
          m_active_jobs.fetch_sub(1, std::memory_order_acq_rel);
        }
        m_jobs_cv.notify_all();
      });

      while (!m_stopped.load(std::memory_order_acquire)) {
        const size_t index = next->fetch_add(1, std::memory_order_relaxed);
        if (index >= jobs->size()) break;

        const auto &tbl = (*jobs)[index];
#ifndef NDEBUG
        bool repeat_job{false};
        {
          // execute() destroys its session and thread-local DBUG state on return.
          // Capture the test request while a valid admin THD owns that state.
          Utils::BackgroundSession debug_session;
          if (debug_session.is_valid()) DBUG_EXECUTE_IF("rapid_recovery_repeat_job", { repeat_job = true; });
        }
#endif
        RecoveryJob job(tbl);
        bool ok = job.execute();
#ifndef NDEBUG
        if (repeat_job) {
          const bool repeated = job.execute();
          LogErr(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                 repeated == ok ? "RecoveryFramework: repeated recovery returned the same result"
                                : "RecoveryFramework: repeated recovery changed its result");
        }
#endif
        if (ok) m_reloaded_count.fetch_add(1, std::memory_order_relaxed);
      }
    });

    job_thread.start();
    {
      std::lock_guard<std::mutex> lock(m_job_threads_mutex);
      m_job_threads.push_back(job_thread);
    }
  }
}

bool RecoveryFramework::register_session(THD *thd) {
  std::lock_guard lock(m_sessions_mutex);
  if (m_stopped.load(std::memory_order_acquire)) return false;

  m_sessions.insert(thd);
  return true;
}

void RecoveryFramework::unregister_session(THD *thd) {
  std::lock_guard lock(m_sessions_mutex);
  m_sessions.erase(thd);
}

void RecoveryFramework::startup() {
  if (m_started.exchange(true, std::memory_order_acq_rel)) return;

  m_stopped.store(false, std::memory_order_release);
  m_reloaded_count.store(0, std::memory_order_relaxed);
  m_restart_in_progress.store(true, std::memory_order_release);
  auto finish_startup = create_scope_guard([this]() { m_restart_in_progress.store(false, std::memory_order_release); });

  DBUG_PRINT("recovery", ("RecoveryFramework: startup initiated"));

  bool empty = is_global_state_empty();
  m_global_state_empty.store(empty, std::memory_order_release);

  if (!empty) {
    // Not an error -- a non-empty global state means something already
    // populated IMCS -- but it silently skips ALL restart recovery, so a
    // release build gave no clue why no table came back.
    LogErr(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
           "RecoveryFramework: IMCS global state is not empty; skipping restart recovery");
    return;
  }

  process_external_global_state();

  if (!m_dd_worker) return;

  m_monitoring_thread = os_thread_create(rapid_recovery_thread_key, 0, [this]() {
    auto finish_recovery =
        create_scope_guard([this]() { m_restart_in_progress.store(false, std::memory_order_release); });
    while (m_dd_worker && !m_dd_worker->is_done()) {
      if (m_stopped.load(std::memory_order_acquire)) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    if (!m_stopped.load(std::memory_order_acquire) && m_dd_worker) dispatch_jobs(m_dd_worker->found_tables());

    // Dispatch finishing is insufficient: the last jobs still own table state.
    std::unique_lock<std::mutex> lock(m_jobs_mutex);
    m_jobs_cv.wait(lock, [this]() {
      return m_stopped.load(std::memory_order_acquire) || m_active_jobs.load(std::memory_order_acquire) == 0;
    });
  });
  m_monitoring_thread.start();
  finish_startup.release();
}

void RecoveryFramework::shutdown() {
  // 1. Signal shutdown flags
  m_stopped.store(true, std::memory_order_release);
  {
    std::lock_guard lock(m_sessions_mutex);
    for (THD *thd : m_sessions) {
      mysql_mutex_lock(&thd->LOCK_thd_data);
      thd->awake(THD::KILL_CONNECTION);
      mysql_mutex_unlock(&thd->LOCK_thd_data);
    }
  }

  {
    std::lock_guard<std::mutex> lk(m_jobs_mutex);  // pair with the waiters' predicate
  }
  m_jobs_cv.notify_all();  // wake a dispatcher waiting for a free job slot

  // 2. Stop the DD worker FIRST so that m_dd_worker->is_done() becomes true
  if (m_dd_worker) m_dd_worker->stop();

  // 3. Now it is completely safe to wait for the monitoring thread to complete
  if (thread_is_active(m_monitoring_thread)) m_monitoring_thread.join();

  {
    std::unique_lock<std::mutex> lk(m_jobs_mutex);
    bool drained = m_jobs_cv.wait_for(lk, std::chrono::seconds(5), [this] { return m_active_jobs.load() == 0; });
    if (!drained) {
      // The join below waits for these jobs; say so instead of claiming otherwise.
      sql_print_warning(
          "RecoveryFramework: %zu job(s) still in flight after 5 s; waiting for them to finish before "
          "shutdown continues",
          m_active_jobs.load());
    }
  }
  {
    std::lock_guard<std::mutex> lock(m_job_threads_mutex);
    for (auto &thread : m_job_threads) {
      // IB_thread wraps a detached OS thread; skip only the current worker,
      // which cannot join itself.
      if (thread_is_active(thread) && tls_job_framework != this) thread.join();
    }
    m_job_threads.clear();
  }

  // A job already publishing when shutdown began may have restarted a
  // propagation worker after the caller's first stop. Drain again only after
  // every recovery session has exited, while persistence managers are alive.
  Populate::CommittedBinlog::shutdown();
  Populate::Populator::shutdown();

  // Stop scheduler AFTER jobs drain. Unpublish it first: tables and hooks reach it
  // through global(), and it must not be handed out once it is stopping.
  if (m_checkpoint_scheduler) {
    CheckpointScheduler::set_global(nullptr);
    m_checkpoint_scheduler->stop();
    m_checkpoint_scheduler.reset();
  }

  m_dd_worker.reset();
  m_started.store(false, std::memory_order_release);
}

}  // namespace Recovery
}  // namespace ShannonBase
