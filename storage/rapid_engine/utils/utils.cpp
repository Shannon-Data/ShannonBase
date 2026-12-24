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

   Copyright (c) 2023, Shannon Data AI and/or its affiliates.
*/
#include "storage/rapid_engine/utils/utils.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unordered_set>

#include "include/decimal.h"  //my_decimal
#include "include/my_bitmap.h"
#include "mysql/plugin.h"  // mysql_tmpfile
#include "sql/log.h"       // sql_print_error
#include "sql/mysqld.h"    // get_server_state
#include "sql/sql_base.h"
#include "storage/innobase/include/ha_prototypes.h"  // thd_parallel_read_threads
#include "storage/innobase/include/os0thread-create.h"
#include "storage/innobase/include/srv0srv.h"
#include "storage/rapid_engine/imcs/varlen0data.h"
#include "storage/rapid_engine/utils/memory_pool.h"

#include "sql/dd/cache/dictionary_client.h"
#include "sql/dd/types/table.h"
#include "sql/opt_trace.h"
#include "sql/sql_class.h"     //Secondary_engine_statement_context
#include "sql/sql_executor.h"  //QEP_TBA
#include "sql/sql_lex.h"
#include "sql/sql_optimizer.h"              //JOIN
#include "sql/table.h"                      //TABLE
#include "sql/transaction.h"                // trans_commit_stmt
#include "storage/innobase/include/univ.i"  //ut_a

#include "storage/rapid_engine/imcs/cu.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/include/rapid_column_info.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"

namespace ShannonBase {
extern std::shared_ptr<Utils::MemoryPool> shannon_rpd_memory_pool;

namespace Utils {
// This is a requested grant, not a claim on the same unreserved global
// headroom by every operator. Constructors acquire an owning lease below.
static size_t rapid_operator_memory_budget(uint64 floor_bytes [[maybe_unused]]) {
  DBUG_EXECUTE_IF("rapid_operator_budget_floor", { return static_cast<size_t>(floor_bytes); });
  DBUG_EXECUTE_IF("rapid_operator_tiny_budget", { return 64 * 1024; });
  // The calibrated floor, not the adaptive ceiling: this value is both the
  // operator's initial grant and the number the cost model prices a spill
  // against. Execution grows from here on demand (ResMgmt::grow_query_memory),
  // so a plan is chosen as if memory were tight and cannot drift with pool
  // occupancy.
  return ResMgmt::system_memory_limits().operation;
}

size_t Util::hash_join_memory_budget(const THD *thd) {
  return rapid_operator_memory_budget((thd != nullptr) ? thd->variables.join_buff_size : 0);
}

size_t Util::sort_memory_budget(const THD *thd) {
  // Lets a test push a small input through sorted runs on disk.
  DBUG_EXECUTE_IF("rapid_sort_tiny_budget", { return static_cast<size_t>(64 * 1024); });
  return rapid_operator_memory_budget((thd != nullptr) ? thd->variables.sortbuff_size : 0);
}

size_t Util::hash_aggregate_memory_budget(const THD *thd [[maybe_unused]], size_t floor_bytes) {
  // Lets a test push a small group set through the spill/replay path.
  DBUG_EXECUTE_IF("rapid_hash_aggregate_tiny_budget", { return static_cast<size_t>(64 * 1024); });
  return rapid_operator_memory_budget(floor_bytes);
}

TABLE *Util::open_table_by_name(THD *thd, std::string schema_name, std::string table_name, thr_lock_type lk_mode) {
  /**
   * due to in function, `select xxxx`, when the statment executed, it enter lock table mode
   * but there's not even a opened table, so that, here we try to open a table, it failed before
   * exiting the lock table mode. such as executing `selecct ml_predict_row(xxx) int xx;`
   * if you only get a TABLE object, you can
   *    Table_ref table_list;
   *     table_list.db = context.m_schema_name.c_str();
   *     table_list.db_length = context.m_schema_name.length();
   *     table_list.table_name = context.m_table_name.c_str();
   *     table_list.table_name_length = context.m_table_name.length();
   *     table_list.alias = context.m_table_name.c_str();
   *     table_list.set_lock({TL_READ, THR_DEFAULT});
   *     MDL_REQUEST_INIT(&table_list.mdl_request,
   *                      MDL_key::TABLE,                 // namespace
   *                      context.m_schema_name.c_str(),  // db
   *                      context.m_table_name.c_str(),   // name
   *                      MDL_SHARED_READ,                // type
   *                      MDL_TRANSACTION);               // duration
   *
   *     Table_ref *table_list_ptr = &table_list;
   *     uint counter{0};
   *     if (open_tables(thd, &table_list_ptr, &counter, 0)) {
   *       failed.emplace(lsn, std::move(change_rec));
   *       continue;
   *    }
   *
   *    context.m_table = table_list.table;
   *    ..
   *  to close the opened tables.
   *    close_thread_tables(thd);
   */

  /**
   *   TABLE *table{nullptr};
   *   for (table = thd->open_tables; table; table = table->next) {
   *     auto db_flag = !strncmp(schema_name.c_str(), table->s->db.str, table->s->db.length);
   *     auto tb_flag = !strncmp(table_name.c_str(), table->s->table_name.str, table->s->table_name.length);
   *     if (table->s && table->file && (table->file->inited != handler::NONE) && db_flag && tb_flag) {
   *       return table;
   *     }
   *   }
   *
   *   auto old_mode = thd->locked_tables_mode;
   *   if (thd->locked_tables_mode == LTM_PRELOCKED) {
   *     thd->locked_tables_mode = LTM_NONE;
   *   }
   *
   *   Open_table_context table_ref_context(thd, MYSQL_OPEN_IGNORE_GLOBAL_READ_LOCK);
   *
   *   Table_ref table_ref(schema_name.c_str(), table_name.c_str(), lk_mode);
   *   table_ref.open_strategy = Table_ref::OPEN_NORMAL;
   *
   *   if (open_table(thd, &table_ref, &table_ref_context) || !table_ref.table->file) {
   *     sql_print_warning("Failed to open table %s.%s", schema_name, table_name);
   *     return nullptr;
   *   }
   *
   *   auto table_ptr = table_ref.table;
   *   if (!table_ptr->next_number_field)  // in case.
   *     table_ptr->next_number_field = table_ptr->found_next_number_field;
   *   thd->locked_tables_mode = old_mode;
   *
   *   if (!table_ptr->file) return nullptr;
   *   if (table_ptr->file->ha_external_lock(thd, F_WRLCK)) {
   *     return nullptr;
   *   }
   */
  /**
   * Three things must be derived from the caller's requested lk_mode:
   *
   *   1. table_list.set_lock  – the MySQL thr_lock_type sent to the handler's
   *      store_lock().  Was hardcoded to TL_READ; write callers (set_flag)
   *      got wrong lock type.
   *
   *   2. MDL request type – must match the thr-lock intent.  MDL_SHARED_READ
   *      is insufficient for a write; InnoDB would see an inconsistent state
   *      and crash in close_thread_tables / ha_update_row.
   *
   *   3. ha_external_lock – MUST always be F_WRLCK regardless of whether the
   *      open is logically a read or write.  Reason: open_table_by_name is
   *      only ever called from inside server-internal DDL / recovery code that
   *      runs within an existing write transaction context (ALTER TABLE,
   *      DROP TABLE, plugin init).  In those contexts InnoDB's store_lock
   *      (called by open_tables) sets select_lock_type = LOCK_X even for
   *      TL_READ_WITH_SHARED_LOCKS.  Calling ha_external_lock(F_RDLCK=0) when
   *      select_lock_type is already LOCK_X fires the InnoDB assertion:
   *        !(lock_type == 0 && m_prebuilt->select_lock_type == LOCK_X)
   *      F_WRLCK is always safe here; it is "more exclusive than needed" for
   *      pure reads but does not violate any InnoDB invariant.
   */
  const bool is_write = (lk_mode >= TL_WRITE_ALLOW_WRITE);
  const enum_mdl_type mdl_type = is_write ? MDL_SHARED_WRITE : MDL_SHARED_READ;

  const char *schema_str = strmake_root(thd->mem_root, schema_name.c_str(), schema_name.size());
  const char *table_str = strmake_root(thd->mem_root, table_name.c_str(), table_name.size());
  auto table_list = new (thd->mem_root) Table_ref(schema_str, table_str, lk_mode);
  table_list->set_lock({lk_mode, THR_DEFAULT});
  MDL_REQUEST_INIT(&table_list->mdl_request,
                   MDL_key::TABLE,    // namespace
                   schema_str,        // db
                   table_str,         // name
                   mdl_type,          // derived from lk_mode; was hardcoded MDL_SHARED_READ
                   MDL_TRANSACTION);  // duration

  uint counter{0};
  uint flags = MYSQL_OPEN_GET_NEW_TABLE | MYSQL_OPEN_IGNORE_FLUSH;
  if (open_tables(thd, &table_list, &counter, flags)) return nullptr;

  // Always F_WRLCK – see explanation above.
  if (table_list->table->file->ha_external_lock(thd, F_WRLCK)) return nullptr;

  return table_list->table;
}

int Util::close_table(THD *thd, TABLE *table) {
  if (!table) return false;
  // it will close in close_thread_tables(). so here do nothing.
  if (table) table->file->ha_external_lock(thd, F_UNLCK);

  // Transaction will be open in openning stage implicitly.
  // Only commit stmt transaction outside of LOCK TABLES mode.
  // Under LTM_LOCK_TABLES the transaction is managed by UNLOCK TABLES.
  if (thd->locked_tables_mode == LTM_NONE && thd->get_transaction()->is_active(Transaction_ctx::STMT)) {
    trans_commit_stmt(thd);
  }

  return SHANNON_SUCCESS;
}

bool Util::update_rpd_meta_info(const ShannonBase::Rapid_load_context *context, const TABLE *table, Util::STAGE stage) {
  // add the mete info into 'rpd_column_id' and 'rpd_columns tables', etc.
  // to check whether it has been loaded or not. here, we dont use field_ptr != nullptr
  // because the ghost column.
  // Add meta info into 'rpd_column_id' and 'rpd_columns' tables, etc.
  // To check whether it has been loaded or not. Here we don't use field_ptr != nullptr
  // because of ghost columns.

  if (!context || !table) return true;  // Return error for invalid inputs

  // Registry::find() takes and releases the registry lock; borrowing the whole
  // map out of it left this function walking it with no lock at all, and the
  // upsert() on DDL takes that same lock exclusively.
  auto table_info = ShannonBase::RpdMirror::Registry::find(context->m_sch_tb_name);
  if (table_info == nullptr) {
    DBUG_PRINT("recovery", ("update_rpd_meta_info: skip %s — not in the RPD Mirror", context->m_sch_tb_name.c_str()));
    return false;
  }
  if (stage == Util::STAGE::BEGIN) {
    // BEGIN stage: initialize metadata for load start
    table->file->info(HA_STATUS_VARIABLE | HA_STATUS_NO_LOCK);
    const uint64 nrows = table->file->stats.records;
    table_info->with_meta([&](rpd_table_meta_info_t &meta) {
      meta.snapshot_scn = context->m_extra_info.m_scn;
      meta.persisted_scn = 0;
      meta.nrows = nrows;
      meta.size_bytes = nrows * table->s->rec_buff_length;
      meta.load_start_stamp = std::chrono::system_clock::now();
      meta.loading_progress = 0.1;
      if (context->m_thd) meta.recommended_read_threads = thd_parallel_read_threads(context->m_thd);
    });
  } else {
    // END stage: populate column metadata and finalize
    const auto &db_name = table->s->db;
    const auto &tb_name = table->s->table_name;

    // Pre-reserve space for efficiency if possible
    ShannonBase::RpdColumnRegistry::Instance().reserve(table->s->fields);
    for (uint index = 0; index < table->s->fields; ++index) {
      auto field_ptr = table->field[index];
      if (!field_ptr || field_ptr->is_flag_set(NOT_SECONDARY_FLAG)) continue;

      ShannonBase::rpd_column_info_t row_rpd_columns = {};
      // Copy schema name with bounds checking
      strncpy(row_rpd_columns.schema_name, db_name.str,
              std::min(db_name.length, sizeof(row_rpd_columns.schema_name) - 1));

      // Copy table name with bounds checking
      strncpy(row_rpd_columns.table_name, tb_name.str,
              std::min(tb_name.length, sizeof(row_rpd_columns.table_name) - 1));

      row_rpd_columns.table_id = context->m_table_id;
      row_rpd_columns.column_id = field_ptr->field_index();

      // Copy column name with bounds checking
      strncpy(row_rpd_columns.column_name, field_ptr->field_name, sizeof(row_rpd_columns.column_name) - 1);

      // Determine encoding based on column comment
      const std::string comment(field_ptr->comment.str, field_ptr->comment.length);
      memset(row_rpd_columns.encoding, 0, NAME_LEN);

      if (comment.find("SORTED") != std::string::npos)
        strncpy(row_rpd_columns.encoding, "SORTED", strlen("SORTED") + 1);
      else if (comment.find("VARLEN") != std::string::npos)
        strncpy(row_rpd_columns.encoding, "VARLEN", strlen("VARLEN") + 1);
      else
        strncpy(row_rpd_columns.encoding, "N/A", strlen("N/A") + 1);

      row_rpd_columns.ndv = 0;
      row_rpd_columns.avg_byte_width_inc_null = field_ptr->pack_length();
      ShannonBase::RpdColumnRegistry::Instance().push_back(row_rpd_columns);
    }

    // Record the table in the RPD Mirror: the load path resolves its per-table
    // state through it, and perfschema.rpd_mirror reports it.
    ShannonBase::RpdMirror::Registry::upsert(context->m_table_id, context->m_schema_name, context->m_table_name, "",
                                             false);

    // Row count first, so the whole finalization is one locked update.
    uint64 nrows{0};
    if (auto *rpd_table = ShannonBase::Imcs::Imcs::instance()->get_rpd_table(context->m_table_id)) {
      nrows = rpd_table->count_total_rows();
    } else {
      ha_rows total{0};
      ShannonBase::Imcs::Imcs::instance()->for_each_table([&](ShannonBase::Imcs::RpdTable *t) {
        const auto &m = t->meta();
        if (m.db_name == context->m_schema_name && m.table_name == context->m_table_name) total += m.active_rows();
      });
      nrows = total;
    }

    table_info->with_meta([&](rpd_table_meta_info_t &meta) {
      meta.load_end_stamp = std::chrono::system_clock::now();
      meta.load_status = load_status_t::AVAIL_RPDGSTABSTATE;
      // The table is now a live change-propagation target.  HeatWave reports that
      // through POOL_TYPE, where TRANSACTIONAL means propagation is enabled.
      meta.pool_type = pool_type_t::TRANSACTIONAL;
      meta.loading_progress = 1.0;
      meta.nrows = nrows;
      meta.size_bytes = nrows * table->s->rec_buff_length;
    });
  }
  return false;  // Success
}

std::map<std::string, std::unique_ptr<Compress::Dictionary>> loaded_dictionaries;

bool Util::is_support_type(enum_field_types type) {
  switch (type) {
    case MYSQL_TYPE_BIT:
    case MYSQL_TYPE_TYPED_ARRAY: {
      return false;
    } break;
    default:
      return true;
  }
  return false;
}

int Util::get_range_value(enum_field_types type, const Compress::Dictionary *dictionary, const key_range *min_key,
                          const key_range *max_key, double &minkey, double &maxkey) {
  switch (type) {
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT: {
      minkey = min_key ? *reinterpret_cast<const int *>(min_key->key) : SHANNON_MIN_DOUBLE;
      maxkey = max_key ? *reinterpret_cast<const int *>(max_key->key) : SHANNON_MIN_DOUBLE;
    } break;
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG: {
      minkey = min_key ? *reinterpret_cast<const int *>(min_key->key) : SHANNON_MIN_DOUBLE;
      maxkey = max_key ? *reinterpret_cast<const int *>(max_key->key) : SHANNON_MAX_DOUBLE;
    } break;
    case MYSQL_TYPE_DOUBLE:
    case MYSQL_TYPE_FLOAT: {
      minkey = min_key ? *reinterpret_cast<const double *>(min_key->key) : SHANNON_MIN_DOUBLE;
      maxkey = max_key ? *reinterpret_cast<const double *>(max_key->key) : SHANNON_MAX_DOUBLE;
    } break;
    case MYSQL_TYPE_DECIMAL:
    case MYSQL_TYPE_NEWDECIMAL: {
      minkey = min_key ? *reinterpret_cast<const double *>(min_key->key) : SHANNON_MIN_DOUBLE;
      maxkey = max_key ? *reinterpret_cast<const double *>(max_key->key) : SHANNON_MAX_DOUBLE;
    } break;
    case MYSQL_TYPE_DATE:
    case MYSQL_TYPE_TIME:
    case MYSQL_TYPE_DATETIME:
    case MYSQL_TYPE_NEWDATE:
    case MYSQL_TYPE_YEAR:
    case MYSQL_TYPE_TIMESTAMP:
    case MYSQL_TYPE_TIME2: {
      minkey = maxkey = SHANNON_MIN_DOUBLE;
      if (min_key) {
        Field_datetimef datetime_min(const_cast<uchar *>(min_key->key), nullptr, 0, 0, "start_datetime", 6);
        minkey = datetime_min.val_real();
      }
      if (max_key) {
        Field_datetimef datetime_max(const_cast<uchar *>(max_key->key), nullptr, 0, 0, "start_datetime", 6);
        maxkey = datetime_max.val_real();
      }
    } break;
    case MYSQL_TYPE_STRING:
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_VAR_STRING: {
      minkey = 0;
      maxkey = dictionary->content_size();
    } break;
    default:
      break;
  }
  return SHANNON_SUCCESS;
}

int Util::mem2string(uchar *buff, uint length, std::string &result) {
  const char *data = static_cast<const char *>((char *)buff);
  std::ostringstream oss;
  oss << std::hex << std::setfill('0');

  for (size_t i = 0; i < length; ++i) oss << std::setw(2) << static_cast<unsigned>(static_cast<unsigned char>(data[i]));
  result = oss.str();
  return SHANNON_SUCCESS;
}

uchar *Util::pack_str(uchar *from, size_t length, const CHARSET_INFO *from_cs, uchar *to, size_t to_length,
                      const CHARSET_INFO *to_cs) {
  size_t copy_length;
  const char *well_formed_error_pos;
  const char *cannot_convert_error_pos;
  const char *from_end_pos;

  copy_length = well_formed_copy_nchars(to_cs, (char *)to, to_length, &my_charset_bin, (char *)from, length, to_length,
                                        &well_formed_error_pos, &cannot_convert_error_pos, &from_end_pos);
  /* Append spaces if the string was shorter than the field. */
  if (copy_length < to_length)
    to_cs->cset->fill(to_cs, (char *)to + copy_length, to_length - copy_length, to_cs->pad_char);
  return to;
}

void Util::write_trace_reason(THD *thd, const char *text, const char *reason) {
  Opt_trace_context *const trace = &thd->opt_trace;
  if (unlikely(trace->is_started())) {
    const Opt_trace_object wrapper(trace);
    Opt_trace_object oto(trace, text);
    oto.add_alnum("reason", reason);
  }
}

std::vector<std::string> Util::split(const std::string &str, char delimiter) {
  std::vector<std::string> tokens;
  size_t start{0};
  size_t end = str.find(delimiter);

  while (end != std::string::npos) {
    tokens.emplace_back(str.substr(start, end - start));
    start = end + 1;
    end = str.find(delimiter, start);
  }

  tokens.emplace_back(str.substr(start));
  return tokens;
}

uint Util::normalized_length(const Field *field) {
  const enum_field_types type = field->type();

  if (Utils::Util::is_off_page(field))
    return Imcs::VarlenDataPool::VARLEN_REF_SIZE;  // no pack_length()/real_type() needed

  if (Utils::Util::is_varstring(type) || Utils::Util::is_string(type)) {
    const enum_field_types real_type = field->real_type();
    return (real_type == MYSQL_TYPE_ENUM || real_type == MYSQL_TYPE_SET) ? field->pack_length() : sizeof(uint32);
  }
  return field->pack_length();
}

ProjectedColumnLayout Util::projected_column_layout(const TABLE *table) {
  ProjectedColumnLayout layout;
  if (table == nullptr || table->s == nullptr) return layout;

  if (table->read_set == nullptr) {
    layout.row_bytes = table->s->rec_buff_length;
    layout.numeric_only = false;
    return layout;
  }

  for (uint i = 0; i < table->s->fields; ++i) {
    if (!bitmap_is_set(table->read_set, i)) continue;
    const Field *field = table->field[i];
    if (field == nullptr || field->is_flag_set(NOT_SECONDARY_FLAG)) continue;

    if (is_string(field->type()) || is_off_page(field)) layout.numeric_only = false;
    layout.row_bytes += std::max<size_t>(field->pack_length(), normalized_length(field)) + 0.125;
  }
  return layout;
}

bool Util::wait_for_server_bootup(int timeout_seconds) {
  return wait_for_server_bootup(timeout_seconds, [] { return false; });
}

bool Util::wait_for_server_bootup(int timeout_seconds, std::function<bool()> should_stop) {
  DBUG_TRACE;

  static constexpr int kPollIntervalSec{1};
  int elapsed_sec{0};

  mysql_mutex_lock(&LOCK_server_started);
  // Component readiness is signaled before SERVER_OPERATING, and also on
  // startup abort. DD recovery must wait for the operational state, as in
  // HeatWave Bug#34960922, and leave promptly when startup fails.
  while (get_server_state() != SERVER_OPERATING) {
    mysql_mutex_unlock(&LOCK_server_started);
    const bool stop = should_stop();
    mysql_mutex_lock(&LOCK_server_started);

    if (stop || get_server_state() == SERVER_SHUTTING_DOWN) {
      mysql_mutex_unlock(&LOCK_server_started);
      return false;
    }

    if (get_server_state() == SERVER_OPERATING) break;
    if (elapsed_sec >= timeout_seconds) {
      mysql_mutex_unlock(&LOCK_server_started);
      sql_print_warning(
          "Rapid: timed out waiting for server bootup "
          "after %d seconds",
          timeout_seconds);
      return false;
    }

    struct timespec ts;
    set_timespec(&ts, kPollIntervalSec);
    const int ret = mysql_cond_timedwait(&COND_server_started, &LOCK_server_started, &ts);
    if (ret == ETIMEDOUT) {
      elapsed_sec += kPollIntervalSec;
    }
    /* Spurious wakeup: do not increment elapsed_sec, recheck immediately.  */
  }
  mysql_mutex_unlock(&LOCK_server_started);
  return true;
}

ColumnMapGuard::ColumnMapGuard(TABLE *t, TYPE type) : bit_type(type), table(t) {
  switch (bit_type) {
    case TYPE::READ:
      old_rmap = tmp_use_all_columns(table, table->read_set);
      break;
    case TYPE::WRITE:
      old_wmap = tmp_use_all_columns(table, table->write_set);
      break;
    case TYPE::ALL:
      old_rmap = tmp_use_all_columns(table, table->read_set);
      old_wmap = tmp_use_all_columns(table, table->write_set);
      break;
    default:
      assert(false);
  }
}

ColumnMapGuard::~ColumnMapGuard() {
  switch (bit_type) {
    case TYPE::READ:
      if (old_rmap) tmp_restore_column_map(table->read_set, old_rmap);
      break;
    case TYPE::WRITE:
      if (old_wmap) tmp_restore_column_map(table->write_set, old_wmap);
      break;
    case TYPE::ALL:
      if (old_rmap) tmp_restore_column_map(table->read_set, old_rmap);
      if (old_wmap) tmp_restore_column_map(table->write_set, old_wmap);
      break;
    default:
      break;
  }
}

struct RapidThread::Impl {
  IB_thread ib;
  std::thread std_thread;
  bool use_ib{false};
};

namespace {
thread_local const void *tls_current_rapid_thread{nullptr};
}  // namespace

RapidThread::RapidThread() : m_impl(std::make_unique<Impl>()) {}

RapidThread::~RapidThread() { join(); }

RapidThread::RapidThread(RapidThread &&other) noexcept : m_impl(std::move(other.m_impl)) {}

RapidThread &RapidThread::operator=(RapidThread &&other) noexcept {
  if (this != &other) {
    join();
    m_impl = std::move(other.m_impl);
  }
  return *this;
}

void RapidThread::start(std::function<void()> fn, bool mysql_thread) {
  if (!m_impl) m_impl = std::make_unique<Impl>();
  join();
  Impl *impl = m_impl.get();
  impl->use_ib = false;
  auto entry = [impl, fn = std::move(fn), mysql_thread]() mutable {
    tls_current_rapid_thread = impl;
    if (!impl->use_ib && mysql_thread) {
      my_thread_init();
      fn();
      my_thread_end();
    } else {
      fn();
    }
    tls_current_rapid_thread = nullptr;
  };
#ifdef UNIV_PFS_THREAD
  if (srv_max_n_threads > 0) {
    impl->use_ib = true;
    impl->ib = os_thread_create(mysql_pfs_key_t(rapid_maintenance_thread_key), 0, std::move(entry));
    impl->ib.start();
    return;
  }
#endif
  impl->std_thread = std::thread(std::move(entry));
}

bool RapidThread::active() const noexcept {
  if (!m_impl) return false;
  if (m_impl->use_ib) return thread_is_active(m_impl->ib);
  return m_impl->std_thread.joinable();
}

void RapidThread::join() {
  if (!m_impl) return;
  Impl *impl = m_impl.get();
  if (impl->use_ib) {
    if (thread_is_active(impl->ib) && tls_current_rapid_thread != impl) impl->ib.join();
    impl->ib = IB_thread{};
    impl->use_ib = false;
    return;
  }
  if (impl->std_thread.joinable()) {
    if (tls_current_rapid_thread == impl || impl->std_thread.get_id() == std::this_thread::get_id())
      impl->std_thread.detach();
    else
      impl->std_thread.join();
  }
}

}  // namespace Utils

RpdColumnRegistry &RpdColumnRegistry::Instance() {
  static RpdColumnRegistry registry;
  return registry;
}

void RpdColumnRegistry::reserve(size_t additional) {
  std::lock_guard<std::mutex> lk(m_mutex);
  m_columns.reserve(m_columns.size() + additional);
}

void RpdColumnRegistry::push_back(const rpd_column_info_t &column) {
  std::lock_guard<std::mutex> lk(m_mutex);
  m_columns.push_back(column);
}

size_t RpdColumnRegistry::erase_if(const std::function<bool(const rpd_column_info_t &)> &predicate) {
  std::lock_guard<std::mutex> lk(m_mutex);
  return std::erase_if(m_columns, predicate);
}

rpd_columns_container RpdColumnRegistry::snapshot() const {
  std::lock_guard<std::mutex> lk(m_mutex);
  return m_columns;
}

size_t RpdColumnRegistry::size() const {
  std::lock_guard<std::mutex> lk(m_mutex);
  return m_columns.size();
}

rpd_columns_container rpd_columns_snapshot() { return RpdColumnRegistry::Instance().snapshot(); }

size_t rpd_columns_count() { return RpdColumnRegistry::Instance().size(); }

bool rapid_column_live_stats(uint table_id, uint column_id, rpd_column_live_stats_t *out, bool want_dict_size) {
  if (!out) return false;

  auto rpd_table = Imcs::Imcs::instance()->get_rpd_table<std::shared_ptr<ShannonBase::Imcs::RpdTable>>(table_id);
  if (!rpd_table) return false;

  rpd_column_live_stats_t stats;

  if (auto *col_stats = rpd_table->get_column_stats(column_id)) {
    const auto &basic = col_stats->get_basic_stats();
    stats.ndv = col_stats->planning_snapshot(*rpd_table).ndv;

    // DICT_SIZE_BYTES / AVG_BYTE_WIDTH_INC_NULL are documented per column
    // across the whole table, and the average width explicitly includes NULL
    // rows -- so divide the stored payload by the total row count, not by the
    // non-NULL count that StringStats::avg_length uses.
    if (const auto *str_stats = col_stats->get_string_stats()) {
      const uint64 rows = basic.row_count.load(std::memory_order_acquire);
      if (rows > 0)
        stats.avg_byte_width = static_cast<uint64_t>((str_stats->avg_length * str_stats->string_non_null_count) / rows);
    }
  }

  if (want_dict_size) {
    // A dictionary is shared by every CU of the same column, so dedupe by
    // pointer before summing or the total is multiplied by the IMCU count.
    std::unordered_set<const Compress::Dictionary *> seen;
    for (const auto &imcu : rpd_table->get_imcus()) {
      if (!imcu) continue;
      const auto *dict = imcu->get_column_dictionary(column_id);
      if (dict && seen.insert(dict).second) stats.dict_size_bytes += dict->content_bytes();
    }
  }

  *out = stats;
  return true;
}
}  // namespace ShannonBase
