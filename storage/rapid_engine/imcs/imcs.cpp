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

   The fundmental code for imcs. The chunk is used to store the data which
   transfer from row-based format to column-based format.

   Copyright (c) 2023, 2024, Shannon Data AI and/or its affiliates.

   The fundmental code for imcs.
*/
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/imcs/table0persistence.h"
#include "storage/rapid_engine/populate/log_commons.h"
#include "storage/rapid_engine/recovery/recovery.h"

#include <threads.h>
#if defined(__GLIBC__)
#include <malloc.h>  // malloc_trim
#endif
#include <algorithm>  // std::clamp, std::max
#include <condition_variable>
#include <exception>
#include <future>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "include/decimal.h"
#include "include/my_dbug.h"            //DBUG_EXECUTE_IF
#include "include/row0pread-adapter.h"  //Parallel Reader
#include "sql/dd_table_share.h"
#include "sql/histograms/table_histograms.h"  // decrement_reference_counter
#include "sql/log.h"                          // sql_print_error
#include "sql/mysqld.h"
#include "sql/mysqld_cs.h"
#include "sql/partitioning/partition_handler.h"  //partition handler
#include "sql/sql_base.h"
#include "sql/transaction.h"  // trans_rollback_stmt, trans_commit_stmt

#include "storage/innobase/handler/ha_innopart.h"
#include "storage/innobase/include/data0type.h"
#include "storage/innobase/include/mach0data.h"
#include "storage/innobase/include/univ.i"    //UNIV_SQL_NULL
#include "storage/innobase/include/ut0dbg.h"  //ut_ad

#include "storage/rapid_engine/autopilot/loader.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/worker.h"
#include "storage/rapid_engine/include/rapid_column_info.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/recovery/recovery_load.h"
#include "storage/rapid_engine/utils/binlog_position.h"
#include "storage/rapid_engine/utils/utils.h"  //Utils

namespace ShannonBase {
extern ulonglong shannon_rpd_para_load_threshold;
extern ulonglong shannon_rpd_para_parttb_load_threshold;
SHANNON_THREAD_LOCAL std::string Rapid_load_context::extra_info_t::m_active_part_key;
namespace Imcs {
Imcs *Imcs::m_instance{nullptr};
std::unique_ptr<boost::asio::thread_pool> Imcs::m_imcs_pool{nullptr};
std::once_flag Imcs::one;

struct TrxIsolationGuard {
  trx_t *trx{nullptr};
  trx_t::isolation_level_t saved;

  TrxIsolationGuard(trx_t *t, trx_t::isolation_level_t target)
      : trx(t), saved(t ? t->isolation_level : trx_t::REPEATABLE_READ) {
    if (trx) trx->isolation_level = target;
  }
  ~TrxIsolationGuard() {
    if (trx) trx->isolation_level = saved;
  }
};

bool PartitionLoadThreadContext::initialize(const Rapid_load_context *context) {
  // Create THD
  m_thd = new THD;
  if (!m_thd) return true;

  m_thd->set_new_thread_id();
  m_thd->thread_stack = (char *)this;
  m_thd->set_command(COM_DAEMON);
  m_thd->security_context()->skip_grants();
  m_thd->system_thread = NON_SYSTEM_THREAD;
  m_thd->store_globals();
  m_thd->lex->sql_command = SQLCOM_SELECT;

  // Open table from source table share.
  TABLE_SHARE *share = context->m_table->s;
  m_table = (TABLE *)m_thd->mem_root->Alloc(sizeof(TABLE));
  if (!m_table) return true;
  // get a copy of source TABLE object with its table share. TABLE will be used for feteching data from part tables.
  // we will clone a new handler for using multi-cursor. The invoker[mysql_secodary_load_unload] hold the refcnt
  // of shhare, here, we dont need to warry about its be released.
  if (open_table_from_share(m_thd, share, share->path.str, 0, SKIP_NEW_HANDLER, 0, m_table, false, nullptr)) {
    return true;
  }

  m_table->in_use = nullptr;
  m_table->file = nullptr;
  m_table->alias_name_used = context->m_table->alias_name_used;

  bitmap_copy(&m_table->def_read_set, context->m_table->read_set);
  bitmap_copy(&m_table->def_write_set, context->m_table->write_set);

  return false;
}

int PartitionLoadThreadContext::end_transactions() {
  auto ret{ShannonBase::SHANNON_SUCCESS};
  if (m_transactions_ended || !m_thd) return ret;

  ret = (m_error.load()) ? (trans_rollback_stmt(m_thd) || trans_rollback(m_thd))
                         : (trans_commit_stmt(m_thd) || trans_commit(m_thd));
  if (m_thd) ShannonBase::Transaction::free_trx_from_thd(m_thd);
  m_transactions_ended = true;
  return ret;
}

void PartitionLoadThreadContext::cleanup() {
  // Ensure transactions are ended first (idempotent)
  end_transactions();

  if (m_handler) {
    m_handler->ha_close();
    m_handler = nullptr;
  }

  if (m_table) {
    closefrm(m_table, false);  // should be freed by mysql_secondary_load_or_unload. in `closefrm`, it dont decrease
                               // refcnt of m_histograms.
    /**
     * in `open_table_from_share` `m_histograms` ref_cnt is increased, therefore, here, we should decrease its refcnt by
     * onw.
     */
    if (m_table->histograms) {
      mysql_mutex_lock(&LOCK_open);
      m_table->s->m_histograms->release(m_table->histograms);
      mysql_mutex_unlock(&LOCK_open);
    }

    m_table = nullptr;
  }

  if (m_thd) {
    m_thd->restore_globals();
    delete m_thd;
    m_thd = nullptr;
  }
}

bool PartitionLoadThreadContext::clone_handler(ha_innopart *file, const Rapid_load_context *context,
                                               std::mutex &clone_mutex) {
  const char *normalized_path = context->m_table->s->normalized_path.str;
  ha_innopart *cloned_handler = nullptr;
  {
    std::lock_guard<std::mutex> lock(clone_mutex);
    THD *saved = context->m_table->in_use;
    context->m_table->in_use = m_thd;
    cloned_handler = static_cast<ha_innopart *>(file->clone(normalized_path, m_thd->mem_root));
    context->m_table->in_use = saved;

    if (!cloned_handler) return true;

    m_handler = cloned_handler;
    m_handler->change_table_ptr(m_table, m_table->s);
    m_table->file = m_handler;
  }
  // Note: ha_open() is not needed because:
  // 1. ha_innopart::clone() inherits the open state from the source handler
  // 2. change_table_ptr() updates internal pointers while preserving the open state
  // 3. Partition-level operations (rnd_init_in_part/rnd_next_in_part) work directly

  return false;
}

int Imcs::initialize() {
  std::call_once(one, []() {
    Imcs::m_imcs_pool = std::make_unique<boost::asio::thread_pool>(std::max(1u, std::thread::hardware_concurrency()));
  });
  m_inited.store(1, std::memory_order_release);

  BkgWorkerPool::instance();

  DBUG_EXECUTE_IF("rapid_imcs_init_failure", { return static_cast<int>(ErrorCode::INTERNAL); });
  return ShannonBase::SHANNON_SUCCESS;
}

int Imcs::deinitialize() {
  if (m_inited.load(std::memory_order_acquire)) {
    BkgWorkerPool::shutdown_all(true);

    if (Imcs::m_imcs_pool) Imcs::m_imcs_pool.reset();

    m_rpd_tables.clear();
    m_rpd_parttables.clear();
    m_inited.store(0, std::memory_order_release);
  }
  return ShannonBase::SHANNON_SUCCESS;
}

bool Imcs::is_global_state_empty() const {
  std::shared_lock lk(const_cast<std::shared_mutex &>(m_table_mutex));
  return m_rpd_tables.empty() && m_rpd_parttables.empty();
}

/**
  Estimate the sub-pool a table's column data needs.

  There is deliberately no per-table configuration knob. The table's data
  volume in InnoDB is the answer, and the only ceiling is the pool the
  sub-pool is carved from -- rapid_memory_size_max already bounds the engine
  as a whole, and a table's size is not something an operator can know in
  advance.

  @param[in] source        the MySQL table being loaded
  @param[in] rows_per_imcu IMCU granularity the table will be built with
  @param[in] pool_size     size of the shared pool the sub-pool comes out of
  @return bytes to reserve
*/
#ifndef NDEBUG
static void assert_load_holds_mdl(const Rapid_load_context *context) {
  if (context == nullptr || context->m_thd == nullptr) return;
  assert(context->m_thd->mdl_context.owns_equal_or_stronger_lock(MDL_key::TABLE, context->m_schema_name.c_str(),
                                                                 context->m_table_name.c_str(), MDL_SHARED_READ));
}
#define ASSERT_LOAD_HOLDS_MDL(ctx) assert_load_holds_mdl(ctx)
#else
#define ASSERT_LOAD_HOLDS_MDL(ctx) ((void)0)
#endif

static uint64 estimate_table_pool_size(const TABLE *source, size_t rows_per_imcu, uint64 pool_size) {
  // Bytes of variable-length payload assumed per row when InnoDB has no
  // statistics yet. Deliberately modest: the floor below covers small tables,
  // and over-reserving is the failure this estimate exists to avoid.
  constexpr uint64 kVarlenPayloadFallback = 256;

  uint64 cu_slot_per_row{0};       // fixed-width CU slot, paid for every column
  uint64 innodb_fixed_per_row{0};  // what those same columns cost inside InnoDB
  bool has_varlen{false};

  for (uint idx = 0; idx < source->s->fields; idx++) {
    const Field *field = source->field[idx];
    // the column is not in query statement, or the column is not a secondary column, we dont need to reserve its
    // memory. especially for a width table with many columns but only a few are selected, this will save a lot of
    // memory.
    if (!bitmap_is_set(source->read_set, idx) || field->is_flag_set(NOT_SECONDARY_FLAG)) continue;

    cu_slot_per_row += Utils::Util::normalized_length(field);
    if (Utils::Util::is_off_page(field))
      has_varlen = true;
    else
      innodb_fixed_per_row += field->pack_length();
  }

  uint64 rows{0};
  uint64 mean_rec_length{0};
  if (source->file != nullptr) {
    rows = source->file->stats.records;
    mean_rec_length = source->file->stats.mean_rec_length;
  }

  // A BLOB/TEXT/JSON column keeps only a reference in its CU; the payload goes
  // to the VarlenDataPool, which draws on the same sub-pool. Size that payload
  // from InnoDB's average record length -- what the rows actually carry -- and
  // never from the column's declared width. field_length is 65535 for a TEXT
  // and 4GB for a LONGTEXT, so reserving it per row asked for hundreds of
  // gigabytes to load a four-row table and failed the reservation outright.
  // (VARCHAR/CHAR are not part of this: their CU slot holds a dictionary id,
  // and the dictionary is bounded by distinct values, not by row count.)
  uint64 varlen_per_row{0};
  if (has_varlen) {
    const uint64 measured = (mean_rec_length > innodb_fixed_per_row) ? mean_rec_length - innodb_fixed_per_row : 0;
    varlen_per_row = std::max<uint64>(measured, kVarlenPayloadFallback);
  }
  if (cu_slot_per_row == 0 && varlen_per_row == 0) return SHANNON_MIN_TABLE_MEMORY_SIZE;

  // The two halves do not scale the same way, and conflating them is what made
  // this estimate explode. A CU is allocated for a whole IMCU the moment the
  // IMCU is created (Cu::Cu reserves capacity * normalized_length), so the
  // fixed slots round up to whole IMCUs whatever the row count. The
  // VarlenDataPool, in contrast, only ever holds the bytes actually stored, so
  // it scales with the real rows: a six-row table carrying 10KB of text needs
  // tens of kilobytes there, not a full IMCU's worth. Rounding the payload up
  // too reserved hundreds of megabytes per tiny table and exhausted the pool a
  // few tables into a single test.
  const uint64 imcus = std::max<uint64>(1, (rows + rows_per_imcu - 1) / rows_per_imcu);
  uint64 needed = imcus * rows_per_imcu * cu_slot_per_row + rows * varlen_per_row;

  // Half again, to absorb row-estimate drift and per-CU metadata. InnoDB's
  // record count is itself an estimate, and a sub-pool that comes up short
  // fails the load outright.
  needed += needed / 2;

  // A sub-pool is carved from the parent in one piece, so it can never be the
  // whole pool: the parent still has to hold its own bookkeeping and every
  // other loaded table. The headroom left here is not a budget for this table,
  // it is what makes the reservation satisfiable at all.
  const uint64 ceiling = std::max<uint64>(SHANNON_MIN_TABLE_MEMORY_SIZE, pool_size - pool_size / 4);
  return std::clamp<uint64>(needed, SHANNON_MIN_TABLE_MEMORY_SIZE, ceiling);
}

std::shared_ptr<RpdTable> Imcs::get_rpd_table_by_name(const char *db, const char *tbl) {
  // FK prelocking normalizes names when lower_case_table_names=2.
  const auto matches = [&](const auto &table) {
    if (!table) return false;
    const auto &meta = table->meta();
    if (lower_case_table_names == 2)
      return !my_strcasecmp(table_alias_charset, meta.db_name.c_str(), db) &&
             !my_strcasecmp(table_alias_charset, meta.table_name.c_str(), tbl);
    return meta.db_name == db && meta.table_name == tbl;
  };
  std::shared_lock lock(m_table_mutex);
  for (const auto &[id, table] : m_rpd_tables) {
    if (matches(table)) return table;
  }
  for (const auto &[id, table] : m_rpd_parttables) {
    if (matches(table)) return table;
  }
  return nullptr;
}

int Imcs::create_table_memo(const Rapid_load_context *context, const TABLE *source) {
  ut_a(source);
  auto ret{ShannonBase::SHANNON_SUCCESS};
  TableConfig table_cfg;
  table_cfg.rows_per_imcu = SHANNON_ROWS_IN_CHUNK;  // size of per imcu
  table_cfg.max_table_mem_size = estimate_table_pool_size(source, table_cfg.rows_per_imcu,
                                                          ShannonBase::shannon_rpd_engine_cfg.memory_pool_size_bytes);
  std::unique_ptr<RpdTable> rpd_table = std::make_unique<Table>(source, table_cfg);
  if (!rpd_table->has_memory_pool()) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
             "Out of Rapid memory while reserving the table sub-pool. Raise rapid_memory_size_max or unload tables.");
    return HA_ERR_GENERIC;
  }

  // step 1: create index memo of this table, which is built from MySQL Table key info.
  if ((ret = rpd_table.get()->create_index_memo(context))) return ret;

  // step 2: set the load type.
  rpd_table.get()->set_load_type(load_type_t::USER);

  // step3 : add to rpd_table cahce.
  {
    std::unique_lock lock(m_table_mutex);
    m_rpd_tables.emplace(rpd_table->meta().table_id, std::move(rpd_table));
  }

  return ShannonBase::SHANNON_SUCCESS;
  /* in secondary load phase, the table not loaded into imcs. therefore, it can be seen
     by any transactions. If this table has been loaded into imcs. A new data such as
     insert/update/delete will associated with a SMU items to trace its visibility. Therefore
     the following DB_TRX_ID cu no need to build.
  key.clear();
  std::unique_ptr<Mock_field_trxid> trx_fld = std::make_unique<Mock_field_trxid>();
  trx_fld.get()->table = const_cast<TABLE *>(source);
  key.append(keypart).append(SHANNON_DB_TRX_ID);
  m_cus.emplace(key, std::make_unique<Cu>(trx_fld.get()));
  */
}

int Imcs::create_parttable_memo(const Rapid_load_context *context, const TABLE *source, uint64_t load_watermark) {
  ut_a(source);

  // If a PartTable for this table_id already exists (e.g. from a previous
  // SECONDARY_LOAD PARTITION (...) call), add the new partitions to it
  // instead of replacing it.
  {
    std::unique_lock lock(m_table_mutex);
    auto it = m_rpd_parttables.find(context->m_table_id);
    if (it != m_rpd_parttables.end()) {
      // Pin the table before dropping the lock: a concurrent unload erases the map
      // entry, and the raw pointer used to dangle across build_partitions().
      std::shared_ptr<ShannonBase::Imcs::RpdTable> pinned = it->second;
      lock.unlock();
      auto *part_table = down_cast<PartTable *>(pinned.get());
      if (part_table != nullptr) return part_table->build_partitions(context, load_watermark);
    }
  }

  TableConfig table_cfg;
  table_cfg.max_table_mem_size = 0.1 * SHANNON_SMALL_TABLE_MEMORY_SIZE;  // Parent Table[placeholder]
  auto rpd_part_table = std::make_unique<PartTable>(source, table_cfg);
  if (!rpd_part_table->has_memory_pool()) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
             "Out of Rapid memory while reserving the table sub-pool. Raise rapid_memory_size_max or unload tables.");
    return HA_ERR_GENERIC;
  }
  if (rpd_part_table->build_partitions(context, load_watermark)) {
    std::ostringstream oss;
    oss << "try to build " << context->m_schema_name.c_str() << "." << context->m_table_name.c_str()
        << " partitions failed";
    my_error(ER_SECONDARY_ENGINE, MYF(0), oss.str().c_str());
    return HA_ERR_GENERIC;
  }

  {
    std::unique_lock lock(m_table_mutex);
    m_rpd_parttables.emplace(rpd_part_table->meta().table_id, std::move(rpd_part_table));
  }
  return ShannonBase::SHANNON_SUCCESS;
}

/**
 * Make the freshly loaded table's column statistics usable by the optimizer.
 *
 * CU::update_statistics() accumulates per value while the table loads, but the
 * derived figures the cost model actually reads -- distinct_count (from the
 * HyperLogLog), the equi-height histogram and the quantiles -- only exist once
 * ColumnStatistics::finalize() has run. That used to happen solely on the
 * background auto thread's ten-minute timer, so for up to ten minutes after a
 * load every NDV consumer (SelectivityEstimator::estimate_join_selectivity,
 * estimate_singlecolumnNDV, the NDV gate in prune.cpp) still saw
 * distinct_count == 0 and silently fell back to its fixed default, and
 * PredicateAnalyzer had no histogram to range-estimate against.
 *
 * Finalizing here costs one pass over the IMCU zone maps plus a histogram build
 * per column -- negligible next to the load that just ran -- and makes the very
 * first query against a newly loaded table cost-estimate against real data.
 * The periodic refresh still runs; this only removes the cold window.
 */
void Imcs::finalize_load_statistics(const table_id_t &table_id) {
  std::shared_ptr<ShannonBase::Imcs::RpdTable> table;
  {
    std::shared_lock lock(m_table_mutex);
    if (auto it = m_rpd_tables.find(table_id); it != m_rpd_tables.end()) {
      table = it->second;
    } else if (auto pit = m_rpd_parttables.find(table_id); pit != m_rpd_parttables.end()) {
      table = pit->second;
    }
  }
  if (table) table->update_statistics(true);
}

void Imcs::cleanup(const table_id_t &table_id) {
  std::unique_lock lock(m_table_mutex);
  m_rpd_tables.erase(table_id);
  m_rpd_parttables.erase(table_id);
}

int Imcs::load_table(const Rapid_load_context *context, const TABLE *source) {
  ResMgmt::WorkScope resources;
  if (const char *error = resources.enter(context->m_thd, ResMgmt::WorkClass::MAINT, false)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), error);
    return HA_ERR_GENERIC;
  }
  return guard_load(context->m_table_id, source->s->db.str, source->s->table_name.str,
                    [&] { return load_table_impl(context, source); });
}

int Imcs::guard_load(const table_id_t &table_id, const char *schema_name, const char *table_name,
                     const std::function<int()> &loader) {
  // Only a load that created this table's entry may drop it again on failure.
  // SECONDARY_LOAD PARTITION(...) adds partitions to a PartTable an earlier
  // load already built, and cleanup() erases the whole table -- discarding
  // partitions that are loaded and correct.
  bool entry_preexisted{false};
  {
    std::shared_lock lock(m_table_mutex);
    entry_preexisted = m_rpd_tables.count(table_id) > 0 || m_rpd_parttables.count(table_id) > 0;
  }
  const auto cleanup_if = [&]() {
    if (!entry_preexisted) cleanup(table_id);
  };

  try {
    const int rc = loader();
    if (rc == ShannonBase::SHANNON_SUCCESS) {
      finalize_load_statistics(table_id);
      if (auto table = get_rpd_table<std::shared_ptr<ShannonBase::Imcs::RpdTable>>(table_id);
          table && table->recovery_supported()) {  // do checkpoint if recovery is supported.
        if (auto *scheduler = Recovery::CheckpointScheduler::global()) scheduler->enqueue(schema_name, table_name);
      }
    } else {
      // A failed load must not leave its half-built table behind: it is unreachable through SECONDARY_UNLOAD (which
      // resolves via shannon_loaded_tables, where a failed load was never registered), and create_table_memo()'s
      // emplace() would not replace it, so the next SECONDARY_LOAD would append into the stale rows.
      cleanup_if();
    }
    return rc;
  } catch (const std::bad_alloc &) {
    cleanup_if();
    std::ostringstream oss;
    oss << "out of Rapid memory loading " << schema_name << "." << table_name
        << ". Raise rapid_memory_size_max or unload other tables.";
    my_error(ER_SECONDARY_ENGINE, MYF(0), oss.str().c_str());
    return HA_ERR_GENERIC;
  } catch (const std::exception &e) {
    cleanup_if();
    std::ostringstream oss;
    oss << "failed to load " << schema_name << "." << table_name << ": " << e.what();
    my_error(ER_SECONDARY_ENGINE, MYF(0), oss.str().c_str());
    return HA_ERR_GENERIC;
  }
}

int Imcs::load_table_impl(const Rapid_load_context *context, const TABLE *source) {
  if (create_table_memo(context, source)) {
    std::ostringstream oss;
    cleanup(context->m_table_id);

    oss << "create table memo for " << source->s->db.str << "." << source->s->table_name.str << " failed.";
    my_error(ER_SECONDARY_ENGINE, MYF(0), oss.str().c_str());
    return HA_ERR_GENERIC;
  }

  auto loaded = get_rpd_table<std::shared_ptr<ShannonBase::Imcs::RpdTable>>(context->m_table_id);
  if (loaded && loaded->recovery_manager() && !loaded->recovery_manager()->enable_notifications()) {
    my_error(ER_SECONDARY_ENGINE, MYF(0), "Cannot initialize Rapid notification recovery epoch");
    return HA_ERR_GENERIC;
  }

  // if the rec count is more than threshold and has primary key, it can be use parallel load, otherwise not.
  auto parall_scan = (dynamic_cast<ha_innobase *>(source->file)->stats.records >
                          ShannonBase::shannon_rpd_engine_cfg.para_load_threshold &&
                      !context->m_table->s->is_missing_primary_key())
                         ? true
                         : false;
  if (ResMgmt::limits_execution(ResMgmt::work_governor().mode())) parall_scan = false;
  int load_ret = parall_scan ? load_innodb_parallel(context, dynamic_cast<ha_innobase *>(source->file))
                             : load_innodb(context, dynamic_cast<ha_innobase *>(source->file));
  if (load_ret == SHANNON_SUCCESS && loaded && loaded->recovery_manager() &&
      context->m_thd->mdl_context.owns_equal_or_stronger_lock(MDL_key::TABLE, source->s->db.str,
                                                              source->s->table_name.str, MDL_SHARED_NO_WRITE)) {
    loaded->recovery_manager()->notifications()->initialize(Utils::BinlogPositionReader::current_position());
  }
  return load_ret;
}

int Imcs::load_innodb(const Rapid_load_context *context, ha_innobase *file) {
  auto m_thd = context->m_thd;
  handler *shannon_file = file;
  TrxIsolationGuard iso_guard(thd_to_trx(m_thd), trx_t::READ_COMMITTED);

  // should be RC isolation level. set_tx_isolation(m_thd, ISO_READ_COMMITTED, true);
  if (shannon_file->inited == handler::NONE && shannon_file->ha_rnd_init(true)) {
    shannon_file->ha_rnd_end();
    my_error(ER_NO_SUCH_TABLE, MYF(0), context->m_schema_name.c_str(), context->m_table_name.c_str());
    return HA_ERR_GENERIC;
  }

  int tmp{HA_ERR_GENERIC};
  m_thd->set_sent_row_count(0);
  auto table_id = context->m_table_id;
  RpdTable *rpd_table_ptr = nullptr;
  {
    std::shared_lock lock(m_table_mutex);
    auto rpd_table_it = m_rpd_tables.find(table_id);
    if (rpd_table_it == m_rpd_tables.end()) {
      sql_print_error("Imcs::load_innodb: table_id %llu not found in m_rpd_tables for %s.%s", table_id,
                      context->m_schema_name.c_str(), context->m_table_name.c_str());
      return HA_ERR_GENERIC;
    }
    rpd_table_ptr = rpd_table_it->second.get();
    // rpd_table_ptr is a raw pointer whose lifetime is guarded by the caller:
    // MDL on the table ensures no concurrent SECONDARY_UNLOAD can erase the
    // unique_ptr from m_rpd_tables while this load is in progress.
    ASSERT_LOAD_HOLDS_MDL(context);
  }

  auto table_info = ShannonBase::RpdMirror::Registry::find(context->m_sch_tb_name);
  if (!table_info) {
    sql_print_error("Imcs::load_innodb: RPD Mirror entry not found for %s", context->m_sch_tb_name.c_str());
    shannon_file->ha_rnd_end();
    return HA_ERR_GENERIC;
  }
  // Progress reporting writes into a struct performance_schema copies out
  // concurrently, so it goes through TableInfo's meta lock rather than a bare
  // reference held across the whole scan. Taking that lock per row would be
  // pure overhead against a counter nobody polls that fast, so the row total
  // is read once and progress is published every kProgressInterval rows.
  constexpr uint64_t kProgressInterval = 1024;
  const uint64_t total_to_load = std::max<uint64_t>(1, table_info->meta_copy().nrows);
  table_info->with_meta([](rpd_table_meta_info_t &meta) { meta.load_status = load_status_t::LOADING_RPDGSTABSTATE; });

  uint64_t rows_seen = 0;
  while ((tmp = shannon_file->ha_rnd_next(context->m_table->record[0])) != HA_ERR_END_OF_FILE) {
    /*** ha_rnd_next can return RECORD_DELETED for MyISAM when one thread is reading and another deleting
     without locks. Now, do full scan, but multi-thread scan will impl in future. */
    if (tmp == HA_ERR_RECORD_DELETED) continue;  // nothing to load for this slot.
    if (tmp == HA_ERR_KEY_NOT_FOUND) break;

    if (tmp != ShannonBase::SHANNON_SUCCESS || m_thd->killed) {
      // A failed read leaves record[0] stale: inserting it (and looping again) would duplicate rows or spin.
      shannon_file->ha_rnd_end();
      if (!m_thd->is_error()) {
        if (tmp != ShannonBase::SHANNON_SUCCESS)
          shannon_file->print_error(tmp, MYF(0));
        else
          my_error(ER_QUERY_INTERRUPTED, MYF(0));
      }
      return HA_ERR_GENERIC;
    }
    DBUG_EXECUTE_IF("secondary_engine_rapid_load_table_error", {
      // ER_SECONDARY_ENGINE has ONE placeholder; passing two left the second
      // argument to be read as whatever the format string did not consume.
      my_error(ER_SECONDARY_ENGINE, MYF(0), ("load " + context->m_sch_tb_name + " failed (injected)").c_str());
      shannon_file->ha_rnd_end();
      return HA_ERR_GENERIC;
    });

    if (++rows_seen % kProgressInterval == 0) {
      const double progress = 0.1 + ((m_thd->get_sent_row_count() * 1.0) / total_to_load) * 0.7;  // up to 80%
      table_info->with_meta([progress](rpd_table_meta_info_t &meta) { meta.loading_progress = progress; });
    }

    // ref to `row_sel_store_row_id_to_prebuilt` in row0sel.cc
    auto insert_result = rpd_table_ptr->insert_row(context, context->m_table->record[0]);
    if (!insert_result.ok()) {
      std::ostringstream oss;
      oss << "load data from " << context->m_schema_name.c_str() << "." << context->m_table_name.c_str()
          << " to rapid failed";
      my_error(ER_SECONDARY_ENGINE, MYF(0), oss.str().c_str());
      shannon_file->ha_rnd_end();
      return HA_ERR_GENERIC;
    }
    m_thd->inc_sent_row_count(1);
  }
  // end of load the data from innodb to imcs.

  {
    const double progress = 0.1 + ((m_thd->get_sent_row_count() * 1.0) / total_to_load) * 0.7;  // up to 80%
    table_info->with_meta([progress](rpd_table_meta_info_t &meta) { meta.loading_progress = progress; });
  }

  shannon_file->ha_rnd_end();
  rpd_table_ptr->meta().update_stat_n_rows();
  return ShannonBase::SHANNON_SUCCESS;
}

int Imcs::load_innodb_parallel(const Rapid_load_context *context, ha_innobase *file) {
  auto m_thd = context->m_thd;
  handler *shannon_file = file;
  TrxIsolationGuard iso_guard(thd_to_trx(m_thd), trx_t::READ_COMMITTED);

  // should be RC isolation level. set_tx_isolation(m_thd, ISO_READ_COMMITTED, true);
  size_t num_threads = 0;
  auto max_threads = thd_parallel_read_threads(m_thd);
  int tmp{HA_ERR_GENERIC};

  m_thd->set_sent_row_count(0);
  Table *rpd_table{nullptr};
  {
    std::shared_lock lk(this->m_table_mutex);
    auto table_id = context->m_table_id;
    if (m_rpd_tables.find(table_id) == m_rpd_tables.end()) {
      my_error(ER_NO_SUCH_TABLE, MYF(0), context->m_schema_name.c_str(), context->m_table_name.c_str());
      return HA_ERR_GENERIC;
    }
    rpd_table = static_cast<Table *>(m_rpd_tables[table_id].get());
    // Raw pointer lifetime guarded by MDL — see load_innodb() for details.
  }

  struct ParallelScanCtxGuard {
    handler *file;
    void *ctx{nullptr};
    std::vector<parall_scan_cookie_t *> thread_ctxs;
    std::vector<std::unique_ptr<parall_scan_cookie_t>> cookie_storage;
    ParallelScanCtxGuard(handler *f) : file(f) {}
    ~ParallelScanCtxGuard() {
      if (ctx) file->parallel_scan_end(ctx);
      cookie_storage.clear();
      thread_ctxs.clear();
    }

    void set_thread_ctxs(size_t num_threads) {
      thread_ctxs.resize(num_threads);
      cookie_storage.resize(num_threads);
      for (auto i = 0u; i < num_threads; ++i) {
        cookie_storage[i] = std::make_unique<parall_scan_cookie_t>();
        thread_ctxs[i] = cookie_storage[i].get();
        thread_ctxs[i]->worker_index = i;
      }
    }
  } scan_ctx_guard(shannon_file);

  std::atomic<bool> error_flag{false};
  std::atomic<size_t> total_rows{0};

  if (shannon_file->inited != handler::NONE) {
    my_error(ER_SECONDARY_ENGINE, MYF(0), "Cannot start a Rapid parallel load with an active source scan");
    return HA_ERR_GENERIC;
  }
  const int init_error = shannon_file->parallel_scan_init(scan_ctx_guard.ctx, &num_threads, true, max_threads);
  if (init_error) {
    shannon_file->print_error(init_error, MYF(0));
    return init_error;
  }

  ASSERT_LOAD_HOLDS_MDL(context);

  auto table_info = ShannonBase::RpdMirror::Registry::find(context->m_sch_tb_name);
  if (!table_info) {
    sql_print_error("Imcs::load_innodb_parallel: RPD Mirror entry not found for %s", context->m_sch_tb_name.c_str());
    return HA_ERR_GENERIC;
  }
  // Several loader threads report progress into the same struct while
  // performance_schema copies it out, so every write goes through the meta
  // lock. See load_innodb() for why the row total is read once up front.
  const uint64_t total_to_load = std::max<uint64_t>(1, table_info->meta_copy().nrows);
  table_info->with_meta([](rpd_table_meta_info_t &meta) { meta.load_status = load_status_t::LOADING_RPDGSTABSTATE; });

  // to set the thread contexts. now set to nullptr,  you can use your own ctx. or resize(num_threads,
  // (void*)&scan_cookie);
  scan_ctx_guard.set_thread_ctxs(num_threads);

  Parallel_reader_adapter::Init_fn init_fn = [](void *cookie, ulong ncols, ulong row_len, const ulong *col_offsets,
                                                const ulong *null_byte_offsets, const ulong *null_bitmasks) -> bool {
    auto ck = static_cast<parall_scan_cookie_t *>(cookie);
    ck->scan_done = false;
    ck->n_cols = ncols;
    ck->row_len = row_len;
    ck->col_offsets.assign(col_offsets, col_offsets + ncols);
    ck->null_byte_offsets.assign(null_byte_offsets, null_byte_offsets + ncols);
    ck->null_bitmasks.assign(null_bitmasks, null_bitmasks + ncols);
    ck->tid = std::this_thread::get_id();
    return false;
  };

  // Grant slots once per input batch. Only the loader writes this table
  // under source MDL. Cap the number of open IMCUs by the source estimate
  // so a small table does not allocate one full set of CUs per worker.
  struct LoadLane {
    std::shared_ptr<Imcu> imcu;
    size_t available{0};
  };
  const size_t capacity = rpd_table->meta().rows_per_imcu;
  const size_t estimated_imcus = std::max<size_t>(1, file->stats.records / capacity);
  std::vector<LoadLane> lanes(std::min(num_threads, estimated_imcus));
  size_t allocated = 0;
  std::mutex lane_mutex;
  auto claim = [&](size_t worker, size_t requested) {
    std::lock_guard lock(lane_mutex);
    LoadLane *lane = &lanes[worker % lanes.size()];
    if (!lane->available && allocated >= estimated_imcus) {
      // Use outstanding capacity before extending past the estimate.
      for (auto &other : lanes) {
        if (other.available) {
          lane = &other;
          break;
        }
      }
    }
    if (!lane->available) {
      lane->imcu = allocated ? rpd_table->append_load_imcu() : rpd_table->locate_imcu(0);
      ++allocated;
      lane->available = capacity;
    }
    const size_t count = std::min(requested, lane->available);
    lane->available -= count;
    return std::pair{lane->imcu, count};
  };

  Parallel_reader_adapter::Load_fn load_fn = [&](void *cookie, uint nrows, void *rowdata, uint64_t) -> bool {
    if (context->m_thd->killed) error_flag.store(true, std::memory_order_release);
    if (error_flag.load(std::memory_order_acquire)) return true;
    // ref to `row_sel_store_row_id_to_prebuilt` in row0sel.cc
    auto scan_cookie = static_cast<parall_scan_cookie_t *>(cookie);  //, if you enable thread contexs.
    ut_a(scan_cookie);

    auto data_ptr = static_cast<uchar *>(rowdata);
    try {
      for (size_t remaining = nrows; remaining;) {
        auto [target, count] = claim(scan_cookie->worker_index, remaining);
        if (error_flag.load(std::memory_order_relaxed) ||
            rpd_table->insert_load_batch(context, data_ptr, scan_cookie->row_len, count, target)) {
          error_flag.store(true, std::memory_order_release);
          return true;
        }
        data_ptr += count * scan_cookie->row_len;
        remaining -= count;
      }
    } catch (const std::exception &e) {
      error_flag.store(true, std::memory_order_release);
      sql_print_error("Rapid parallel load of %s.%s failed: %s", context->m_schema_name.c_str(),
                      context->m_table_name.c_str(), e.what());
      return true;
    }

    scan_cookie->n_rows.store(nrows);
    total_rows.fetch_add(nrows);

    const double progress = 0.1 + ((total_rows * 1.0) / total_to_load) * 0.7;  // up to 80%
    table_info->with_meta([progress](rpd_table_meta_info_t &meta) { meta.loading_progress = progress; });
    return false;
  };

  Parallel_reader_adapter::End_fn end_fn = [](void *cookie) {
    auto scan_cookie = static_cast<parall_scan_cookie_t *>(cookie);  //, if you enable thread contexs.
    ut_a(scan_cookie);
    scan_cookie->scan_done.store(true);
  };

  tmp = shannon_file->parallel_scan(scan_ctx_guard.ctx, reinterpret_cast<void **>(scan_ctx_guard.thread_ctxs.data()),
                                    init_fn, load_fn, end_fn);
  /*** ha_rnd_next can return RECORD_DELETED for MyISAM when one thread is reading and another deleting
    without locks. Now, do full scan, but multi-thread scan will impl in future. */
  DBUG_EXECUTE_IF("secondary_engine_rapid_load_table_error", {
    // One placeholder, one argument -- see load_innodb().
    my_error(ER_SECONDARY_ENGINE, MYF(0), ("parallel load " + context->m_sch_tb_name + " failed (injected)").c_str());
    return HA_ERR_GENERIC;
  });

  if (tmp || error_flag.load(std::memory_order_acquire)) {
    std::ostringstream oss;
    oss << "Parallel load failed for " << context->m_schema_name.c_str() << "." << context->m_table_name.c_str()
        << " to rapid failed.";
    my_error(ER_SECONDARY_ENGINE, MYF(0), oss.str().c_str());
    return tmp ? tmp : HA_ERR_GENERIC;
  }

  context->m_thd->inc_sent_row_count(total_rows.load());
  rpd_table->meta().update_stat_n_rows();
  // end of load the data from innodb to imcs.
  return ShannonBase::SHANNON_SUCCESS;
}

int Imcs::load_parttable(const Rapid_load_context *context, const TABLE *source) {
  ResMgmt::WorkScope resources;
  if (const char *error = resources.enter(context->m_thd, ResMgmt::WorkClass::MAINT, false)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), error);
    return HA_ERR_GENERIC;
  }
  return guard_load(context->m_table_id, context->m_schema_name.c_str(), context->m_table_name.c_str(),
                    [&] { return load_parttable_impl(context, source); });
}

int Imcs::load_parttable_impl(const Rapid_load_context *context, const TABLE *source) {
  auto table_id = context->m_table_id;
  // Every change enqueued at or below this watermark is committed and already
  // visible to the scan that follows, so the partitions that scan fills skip
  // those records instead of applying them a second time. Taken before the
  // partitions exist; see RpdTable::load_watermark().
  const uint64_t load_watermark = Populate::Populator::request_table_barrier(table_id).required_change_id;
  if (create_parttable_memo(context, source, load_watermark)) {
    std::ostringstream oss;
    cleanup(table_id);
    oss << "create table memo for " << context->m_schema_name << "." << context->m_table_name << " failed.";
    my_error(ER_SECONDARY_ENGINE, MYF(0), oss.str().c_str());
    return HA_ERR_GENERIC;
  }

  {
    std::shared_lock lock(m_table_mutex);
    ut_a(m_rpd_parttables.find(table_id) != m_rpd_parttables.end());
  }

  auto *innopart = dynamic_cast<ha_innopart *>(source->file);
  if (innopart == nullptr) {
    cleanup(table_id);
    my_error(ER_SECONDARY_ENGINE, MYF(0), "source handler is not a partitioned InnoDB handler");
    return HA_ERR_GENERIC;
  }

  auto ret{ShannonBase::SHANNON_SUCCESS};
  auto parall_scan =
      (context->m_extra_info.m_partition_infos.size() > ShannonBase::shannon_rpd_engine_cfg.para_parttb_load_threshold)
          ? true
          : false;
  if (ResMgmt::limits_execution(ResMgmt::work_governor().mode())) parall_scan = false;
  ret = parall_scan ? load_innodbpart_parallel(context, innopart) : load_innodbpart(context, innopart);
  if (ret) {
    std::ostringstream oss;
    cleanup(table_id);
    oss << "load data from" << context->m_schema_name << "." << context->m_table_name << " failed.";
    my_error(ER_SECONDARY_ENGINE, MYF(0), oss.str().c_str());
    return HA_ERR_GENERIC;
  }

  return ret;
}

int Imcs::load_innodbpart(const Rapid_load_context *context, ha_innopart *file) {
  auto table_id = context->m_table_id;
  PartTable *part_tb_ptr = nullptr;
  {
    std::shared_lock lock(m_table_mutex);
    auto part_table_it = m_rpd_parttables.find(table_id);
    // create_parttable_memo() ran first, so the entry must be there. Returning
    // SUCCESS here reported a table that loaded zero rows as fully loaded.
    if (part_table_it == m_rpd_parttables.end()) {
      sql_print_error("Imcs::load_innodbpart: table_id %llu not found in m_rpd_parttables for %s",
                      (unsigned long long)table_id, context->m_sch_tb_name.c_str());
      return HA_ERR_GENERIC;
    }
    part_tb_ptr = down_cast<PartTable *>(part_table_it->second.get());
    // Raw pointer lifetime guarded by MDL — see load_innodb() for details.
    assert(part_tb_ptr);
    ASSERT_LOAD_HOLDS_MDL(context);
  }

  auto table_info = ShannonBase::RpdMirror::Registry::find(context->m_sch_tb_name);
  if (!table_info) {
    sql_print_error("Imcs::load_innodbpart: RPD Mirror entry not found for %s", context->m_sch_tb_name.c_str());
    return HA_ERR_GENERIC;
  }
  // See load_innodb(): progress is published under the meta lock, in batches.
  constexpr uint64_t kProgressInterval = 1024;
  const uint64_t total_to_load = std::max<uint64_t>(1, table_info->meta_copy().nrows);
  table_info->with_meta([](rpd_table_meta_info_t &meta) { meta.load_status = load_status_t::LOADING_RPDGSTABSTATE; });

  uint64_t rows_seen = 0;
  context->m_thd->set_sent_row_count(0);
  TrxIsolationGuard iso_guard(thd_to_trx(context->m_thd), trx_t::READ_COMMITTED);

  for (auto &[part_name, part_id] : context->m_extra_info.m_partition_infos) {
    auto partkey{part_name};
    partkey.append("#").append(std::to_string(part_id));
    auto partition_ptr = part_tb_ptr->get_partition(partkey);
    if (!partition_ptr) {
      my_error(ER_SECONDARY_ENGINE, MYF(0), "partition load target is missing");
      return HA_ERR_GENERIC;
    }

    Rapid_load_context::extra_info_t::m_active_part_key = partkey;
    // should be RC isolation level. set_tx_isolation(m_thd, ISO_READ_COMMITTED, true);
    if (file->inited == handler::NONE && file->rnd_init_in_part(part_id, true)) {
      my_error(ER_NO_SUCH_TABLE, MYF(0), context->m_schema_name.c_str(), context->m_table_name.c_str());
      return HA_ERR_GENERIC;
    }

    int tmp{HA_ERR_GENERIC};
    while ((tmp = file->rnd_next_in_part(part_id, context->m_table->record[0])) != HA_ERR_END_OF_FILE) {
      /*** ha_rnd_next can return RECORD_DELETED for MyISAM when one thread is reading and another deleting
       without locks. Now, do full scan, but multi-thread scan will impl in future. */
      if (tmp == HA_ERR_RECORD_DELETED) continue;
      if (tmp == HA_ERR_KEY_NOT_FOUND) break;
      if (tmp != ShannonBase::SHANNON_SUCCESS || context->m_thd->killed) {
        file->rnd_end_in_part(part_id, true);
        if (!context->m_thd->is_error()) {
          if (tmp != ShannonBase::SHANNON_SUCCESS)
            file->print_error(tmp, MYF(0));
          else
            my_error(ER_QUERY_INTERRUPTED, MYF(0));
        }
        return HA_ERR_GENERIC;
      }

      DBUG_EXECUTE_IF("secondary_engine_rapid_load_table_error", {
        my_error(ER_SECONDARY_ENGINE, MYF(0), context->m_sch_tb_name.c_str());
        file->rnd_end_in_part(part_id, true);
        return HA_ERR_GENERIC;
      });

      // ref to `row_sel_store_row_id_to_prebuilt` in row0sel.cc
      if (!partition_ptr->insert_row(context, context->m_table->record[0]).ok()) {
        file->rnd_end_in_part(part_id, true);
        std::ostringstream oss;
        oss << "load data from " << context->m_schema_name << "." << context->m_table_name << "." << partkey
            << " to rapid failed";
        my_error(ER_SECONDARY_ENGINE, MYF(0), oss.str().c_str());
        return HA_ERR_GENERIC;
      }

      context->m_thd->inc_sent_row_count(1);
      if (++rows_seen % kProgressInterval == 0) {
        const double progress = 0.1 + ((context->m_thd->get_sent_row_count() * 1.0) / total_to_load) * 0.7;
        table_info->with_meta([progress](rpd_table_meta_info_t &meta) { meta.loading_progress = progress; });
      }
    }

    // end of load the data from innodb to imcs.
    // Same reason as load_innodb(): the interval above must not decide whether
    // a small partition reports progress at all.
    {
      const double progress = 0.1 + ((context->m_thd->get_sent_row_count() * 1.0) / total_to_load) * 0.7;
      table_info->with_meta([progress](rpd_table_meta_info_t &meta) { meta.loading_progress = progress; });
    }

    file->rnd_end_in_part(part_id, true);
    part_tb_ptr->meta().update_stat_n_rows();
  }

  return ShannonBase::SHANNON_SUCCESS;
}

int Imcs::load_innodbpart_parallel(const Rapid_load_context *context, ha_innopart *file) {
  auto table_id = context->m_table_id;
  PartTable *part_tb_ptr = nullptr;
  {
    std::shared_lock lock(m_table_mutex);
    auto part_table_it = m_rpd_parttables.find(table_id);
    // See load_innodbpart(): a missing entry is a failed load, not an empty one.
    if (part_table_it == m_rpd_parttables.end()) {
      sql_print_error("Imcs::load_innodbpart_parallel: table_id %llu not found in m_rpd_parttables for %s",
                      (unsigned long long)table_id, context->m_sch_tb_name.c_str());
      return HA_ERR_GENERIC;
    }
    part_tb_ptr = down_cast<PartTable *>(part_table_it->second.get());
    // Raw pointer lifetime guarded by MDL — see load_innodb() for details.
    assert(part_tb_ptr);
    ASSERT_LOAD_HOLDS_MDL(context);
  }

  context->m_thd->set_sent_row_count(0);

  std::vector<partition_load_task_t> tasks;
  tasks.reserve(context->m_extra_info.m_partition_infos.size());

  TrxIsolationGuard iso_guard(thd_to_trx(context->m_thd), trx_t::READ_COMMITTED);
  for (auto &[part_name, part_id] : context->m_extra_info.m_partition_infos) {
    partition_load_task_t task;
    task.part_id = part_id;
    task.part_key = part_name + "#" + std::to_string(part_id);
    task.result = ShannonBase::SHANNON_SUCCESS;
    task.rows_loaded = 0;
    tasks.push_back(std::move(task));
  }
  unsigned int num_threads = std::max(1u, static_cast<unsigned int>(std::thread::hardware_concurrency() * 0.8));
  num_threads = std::min(num_threads, static_cast<unsigned int>(tasks.size()));
  if (num_threads < 2 && tasks.size() > 1) num_threads = 2;

  std::mutex error_mutex, clone_mutex;
  std::atomic<uint64_t> total_rows{0};
  std::atomic<bool> has_error{false};

  std::vector<ulong> col_offsets(context->m_table->s->fields);
  std::vector<ulong> null_byte_offsets(context->m_table->s->fields);
  std::vector<ulong> null_bitmasks(context->m_table->s->fields);

  for (uint idx = 0; idx < context->m_table->s->fields; idx++) {
    auto fld = *(context->m_table->field + idx);
    col_offsets[idx] = fld->offset(context->m_table->record[0]);
    if (fld->is_nullable()) {
      null_byte_offsets[idx] = fld->null_offset();
      null_bitmasks[idx] = fld->null_bit;
    }
  }

  auto load_one_partition = [&](PartitionLoadThreadContext *ctx, partition_load_task_t &task,
                                ha_innopart *task_handler) -> int {  // Lambda: load a partition.
    int result{ShannonBase::SHANNON_SUCCESS};
    task.rows_loaded = 0;

#ifdef SHANNON_POSIX_PLATFORM  // here we
    pthread_setname_np(pthread_self(), "load_partition_wkr");
#else
    SetThreadDescription(GetCurrentThread(), L"load_partition_wkr");
#endif

    if (task_handler == nullptr) {
      task.error_msg = "Handler clone is null for partition " + std::to_string(task.part_id);
      task.result = HA_ERR_GENERIC;
      std::lock_guard<std::mutex> lock(error_mutex);
      has_error.store(true);
      return HA_ERR_GENERIC;
    }

    Rapid_load_context::extra_info_t::m_active_part_key = task.part_key;

    bool part_initialized = false;
    struct PartitionGuard {  // Scope guard using local struct - will be called at scope exit
      bool &initialized;
      ha_innopart *handler;
      uint part_id;

      ~PartitionGuard() {
        if (initialized && handler) {
          handler->rnd_end_in_part(part_id, true);
        }
      }
    } part_guard{part_initialized, task_handler, task.part_id};

    if (task_handler->inited == handler::NONE && task_handler->rnd_init_in_part(task.part_id, true)) {
      std::lock_guard<std::mutex> lock(error_mutex);
      task.error_msg = "Failed to initialize partition " + std::to_string(task.part_id);
      task.result = HA_ERR_GENERIC;
      return HA_ERR_GENERIC;
    }
    part_initialized = true;

    int tmp{HA_ERR_GENERIC};
    auto rec_buff = ctx->allocated_buffer();
    memset(rec_buff, 0, ctx->buffer_size());

    auto partition_ptr = part_tb_ptr->get_partition(task.part_key);
    if (!partition_ptr) {
      std::lock_guard<std::mutex> lock(error_mutex);
      task.error_msg = "partition not found: " + task.part_key;
      task.result = HA_ERR_GENERIC;
      return HA_ERR_GENERIC;
    }
    while ((tmp = task_handler->rnd_next_in_part(task.part_id, rec_buff)) != HA_ERR_END_OF_FILE) {
      if (tmp == HA_ERR_RECORD_DELETED) continue;
      if (tmp == HA_ERR_KEY_NOT_FOUND) break;
      if (tmp != ShannonBase::SHANNON_SUCCESS || context->m_thd->killed || has_error.load()) {
        std::lock_guard<std::mutex> lock(error_mutex);
        if (!has_error.load()) {
          task.error_msg = (tmp != ShannonBase::SHANNON_SUCCESS)
                               ? "read error " + std::to_string(tmp) + " while loading " + task.part_key
                               : "load of " + task.part_key + " interrupted";
          task.result = HA_ERR_GENERIC;
          has_error.store(true);
        }
        return HA_ERR_GENERIC;
      }

      DBUG_EXECUTE_IF("secondary_engine_rapid_part_table_load_error", {
        std::lock_guard<std::mutex> lock(error_mutex);
        task.error_msg = "Secondary engine part table loaded error";
        task.result = HA_ERR_GENERIC;
        return HA_ERR_GENERIC;
      });

      // parttable is shared_ptr/unique_ptr to PartTable
      if (!partition_ptr->insert_row(context, rec_buff).ok()) {
        std::lock_guard<std::mutex> lock(error_mutex);
        if (!has_error.load()) {
          task.error_msg = "load data from " + context->m_schema_name + "." + context->m_table_name + "." +
                           task.part_key + " to rapid failed";
          task.result = HA_ERR_GENERIC;
          has_error.store(true);
        }
        return HA_ERR_GENERIC;
      }

      task.rows_loaded++;
    }

    part_tb_ptr->meta().update_stat_n_rows();
    task.result = ShannonBase::SHANNON_SUCCESS;
    return result;
  };

  if (context->m_thd->in_multi_stmt_transaction_mode()) trans_commit_stmt(context->m_thd);

  DBUG_EXECUTE_IF("check_trx_state", {
    if (UT_LIST_GET_LEN(trx_sys->mysql_trx_list) > 0) {
      sql_print_warning("trx_sys->mysql_trx_list has %lu transactions before load",
                        UT_LIST_GET_LEN(trx_sys->mysql_trx_list));
    }
  });

  std::atomic_size_t task_idx{0};
  std::vector<std::thread> workers_pool;  // thread pool.
  auto worker_body = [&]() {
    PartitionLoadThreadContext ctx;
    ctx.allocate_buffer(context->m_table->s->rec_buff_length);

    std::unique_ptr<PartitionLoadHandlerLock> handler_lock{nullptr};
    if (ctx.initialize(context) || ctx.clone_handler(file, context, clone_mutex)) {
      has_error.store(true);
      ctx.set_error();
      return;
    }
    handler_lock = std::make_unique<PartitionLoadHandlerLock>(ctx.handler(), ctx.thd(), F_RDLCK);

    while (true) {
      size_t current_task = task_idx.fetch_add(1);
      if (current_task >= tasks.size() || has_error.load()) break;

      auto &task = tasks[current_task];
      int result;
      try {
        result = load_one_partition(&ctx, task, ctx.handler());
      } catch (const std::exception &e) {
        result = HA_ERR_GENERIC;
        task.result = HA_ERR_GENERIC;
        task.error_msg = "out of memory loading " + context->m_schema_name + "." + context->m_table_name + "." +
                         task.part_key + ": " + e.what();
      }
      if (result != ShannonBase::SHANNON_SUCCESS) {
        has_error.store(true);
        ctx.set_error();
        break;
      }
      total_rows.fetch_add(task.rows_loaded);
    }

    handler_lock.reset();    // Release handler lock first
    ctx.end_transactions();  // Then end transactions
  };

  auto worker_func = [&]() {
    try {
      worker_body();
    } catch (const std::exception &e) {
      has_error.store(true);
      sql_print_error("Rapid partition load worker failed: %s", e.what());
    } catch (...) {
      has_error.store(true);
      LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, "Rapid partition load worker failed with an unknown exception");
    }
  };

  for (unsigned int i = 0; i < num_threads; ++i) workers_pool.emplace_back(worker_func);

  for (auto &worker : workers_pool) {
    if (worker.joinable()) worker.join();
  }

  if (has_error.load()) {
    for (const auto &task : tasks) {
      if (task.result == ShannonBase::SHANNON_SUCCESS) continue;
      task.error_msg.size()
          ? my_error(ER_SECONDARY_ENGINE, MYF(0), task.error_msg.c_str())
          : my_error(ER_NO_SUCH_TABLE, MYF(0), context->m_schema_name.c_str(), context->m_table_name.c_str());
      return HA_ERR_GENERIC;
    }
    my_error(ER_SECONDARY_ENGINE, MYF(0),
             ("load " + context->m_schema_name + "." + context->m_table_name + " failed; see the error log").c_str());
    return HA_ERR_GENERIC;
  }

  context->m_thd->set_sent_row_count(total_rows.load());
  return ShannonBase::SHANNON_SUCCESS;
}

int Imcs::unload_table(const Rapid_load_context *context, const char *db_name, const char *table_name,
                       bool error_if_not_loaded, bool is_partition) {
  /** the key format: "db_name:table_name:field_name", all the ghost columns also should be removed*/
  auto share = shannon_loaded_tables->get(db_name, table_name);
  if (error_if_not_loaded && !share) {
    std::ostringstream oss;
    oss << db_name << "." << table_name << " table is not loaded into rapid yet";
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), oss.str().c_str());
    return HA_ERR_GENERIC;
  }

  // TEST-ONLY: fail the unload before it removes anything, so the table stays
  // loaded and queryable and the caller must report the failure instead of
  // assuming the table went away.
  DBUG_EXECUTE_IF("secondary_engine_rapid_unload_error", {
    my_error(ER_SECONDARY_ENGINE, MYF(0), "injected secondary unload failure");
    return HA_ERR_GENERIC;
  });

  auto table_id = context->m_table_id;
  int ret{ShannonBase::SHANNON_SUCCESS};
  ret = (is_partition ? unload_innodbpart(context, table_id, error_if_not_loaded)
                      : unload_innodb(context, table_id, error_if_not_loaded));
  return ret;
}

int Imcs::unload_table(const Rapid_load_context *context, const table_id_t &table_id, bool error_if_not_loaded,
                       bool is_partition) {
  /** the key format: "db_name:table_name:field_name", all the ghost columns also should be removed*/
  // TEST-ONLY: fail the unload before it removes anything. This overload is the
  // one ALTER TABLE ... SECONDARY_UNLOAD reaches (ha_rapid::unload_table() and
  // ha_rapidpart::unload_table() both resolve the table id first); the
  // (db_name, table_name) overload below is only the autopilot's entry.
  DBUG_EXECUTE_IF("secondary_engine_rapid_unload_error", {
    my_error(ER_SECONDARY_ENGINE, MYF(0), "injected secondary unload failure");
    return HA_ERR_GENERIC;
  });

  int ret{ShannonBase::SHANNON_SUCCESS};
  ret = (is_partition ? unload_innodbpart(context, table_id, error_if_not_loaded)
                      : unload_innodb(context, table_id, error_if_not_loaded));

  // Return the freed arenas to the OS once the whole table is gone.
  if (ret == ShannonBase::SHANNON_SUCCESS) release_freed_heap();
  return ret;
}

/**
  Return unused heap to the operating system after a table is destroyed.

  Only glibc exposes this; elsewhere the allocator decides on its own and the
  call is a no-op. It walks the arenas' free lists, so it is not free -- do it
  once per unload, never per row or per CU.
*/
void Imcs::release_freed_heap() {
#if defined(__GLIBC__)
  malloc_trim(0);
#endif
}

int Imcs::unload_innodb(const Rapid_load_context *context, const table_id_t &table_id, bool error_if_not_loaded) {
  // Move the table out of the map under lock, then destroy it outside the lock to avoid blocking concurrent load
  // lookup operations while large column-store memory is freed.
  std::shared_ptr<ShannonBase::Imcs::RpdTable> victim;
  {
    std::unique_lock lock(m_table_mutex);
    auto it = m_rpd_tables.find(table_id);
    if (it == m_rpd_tables.end()) {
      if (error_if_not_loaded) {
        my_error(ER_NO_SUCH_TABLE, MYF(0), context->m_schema_name.c_str(), context->m_table_name.c_str());
        return HA_ERR_GENERIC;
      }
      return ShannonBase::SHANNON_SUCCESS;
    }
    victim = std::move(it->second);
    m_rpd_tables.erase(it);
  }
  // victim destructor runs here — lock is already released.
  return ShannonBase::SHANNON_SUCCESS;
}

int Imcs::unload_innodbpart(const Rapid_load_context *context, const table_id_t &table_id, bool error_if_not_loaded) {
  // Move the partition table out of the map under lock, then destroy it outside the lock (same pattern as
  // unload_innodb). m_rpd_parttables stores RpdTable* (the base), not a separate PartTable map.
  std::shared_ptr<ShannonBase::Imcs::RpdTable> victim;
  {
    std::unique_lock lock(m_table_mutex);
    auto it = m_rpd_parttables.find(table_id);
    if (it == m_rpd_parttables.end()) {
      if (error_if_not_loaded) {
        my_error(ER_NO_SUCH_TABLE, MYF(0), context->m_schema_name.c_str(), context->m_table_name.c_str());
        return HA_ERR_GENERIC;
      }
      return ShannonBase::SHANNON_SUCCESS;
    }
    victim = std::move(it->second);
    m_rpd_parttables.erase(it);
  }

  return ShannonBase::SHANNON_SUCCESS;
}
}  // namespace Imcs
}  // namespace ShannonBase
