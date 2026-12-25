/*****************************************************************************

Copyright (c) 2014, 2024, Oracle and/or its affiliates.

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU General Public License, version 2.0, as published by the
Free Software Foundation.

This program is designed to work with certain software (including
but not limited to OpenSSL) that is licensed under separate terms,
as designated in a particular file or component or in included license
documentation.  The authors of MySQL hereby grant you an additional
permission to link the program and your derivative works with the
separately licensed software that they have either included with
the program or referenced in the documentation.

This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License, version 2.0,
for more details.

You should have received a copy of the GNU General Public License along with
this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

Copyright (c) 2023, Shannon Data AI and/or its affiliates.
*****************************************************************************/

#include "ha_shannon_rapidpart.h"
#include "storage/rapid_engine/populate/log_commons.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <Windows.h>  // SetThreadDescription
#else
#include <pthread.h>  // pthread_setname_np
#endif

#include "include/mysqld_error.h"
#include "include/scope_guard.h"
#include "my_dbug.h"
#include "my_thread.h"
#include "sql/histograms/table_histograms.h"
#include "sql/key.h"  //key_copy
#include "sql/log.h"
#include "sql/mdl.h"
#include "sql/mysqld.h"
#include "sql/table.h"
#include "sql/transaction.h"
#include "storage/innobase/handler/ha_innodb.h"
#include "storage/innobase/handler/ha_innopart.h"
#include "storage/innobase/include/dict0dd.h"  //dd_is_partitioned
#include "storage/innobase/include/os0thread-create.h"
#include "storage/innobase/include/trx0sys.h"

#include "sql/debug_sync.h"
#include "storage/rapid_engine/autopilot/loader.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/imcs/table0view.h"
#include "storage/rapid_engine/include/rapid_column_info.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/populate/log_propagation.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"
#include "storage/rapid_engine/utils/binlog_position.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace {
// Reports a secondary-engine failure to the client and returns the handler error code.
inline int fail_secondary(const std::string &msg) {
  my_error(ER_SECONDARY_ENGINE, MYF(0), msg.c_str());
  return HA_ERR_GENERIC;
}

// Key of a partition inside Imcs::PartTable: "<name>#<id>".
inline std::string part_key_of(const char *name, uint part_id) {
  return std::string(name) + "#" + std::to_string(part_id);
}

// The IMCS table of `part_id`, or nullptr if nothing was ever loaded for it.
inline auto find_partition(Imcs::RapidCursor &cursor, uint part_id) {
  const char *name = cursor.source()->part_info->partitions[part_id]->partition_name;
  const auto &rpd_table = cursor.table_source();
  return down_cast<Imcs::PartTable *>(rpd_table)->get_partition(part_key_of(name, part_id));
}

inline constexpr ha_rkey_function scan_flag(bool reverse) { return reverse ? HA_READ_BEFORE_KEY : HA_READ_AFTER_KEY; }

// True for the seek modes that walk the index backwards.
inline bool is_reverse_read(ha_rkey_function f) {
  return f == HA_READ_KEY_OR_PREV || f == HA_READ_BEFORE_KEY || f == HA_READ_PREFIX_LAST ||
         f == HA_READ_PREFIX_LAST_OR_PREV;
}

// The table list of the statement being executed, or nullptr.
inline Table_ref *statement_table_list(THD *thd) {
  if (thd == nullptr || thd->lex == nullptr || thd->lex->query_block == nullptr) return nullptr;
  return thd->lex->query_block->get_table_list();
}

// Calls fn(name, part_id) for every valid partition named in PARTITION (p0, p1, ...).
template <typename Fn>
void for_each_named_partition(Table_ref *table_list, partition_info *part_info, Fn &&fn) {
  List_iterator_fast<String> it(*table_list->partition_names);
  while (String *str = it++) {
    uint part_id;
    if (part_info->get_part_elem(str->c_ptr(), &part_id) && part_id != NOT_A_PARTITION_ID) fn(str->c_ptr(), part_id);
  }
}

// Describes the first readable column with a type Rapid cannot hold, or std::nullopt if there is none.
std::optional<std::string> unsupported_column(const TABLE &table) {
  for (uint i = 0; i < table.s->fields; ++i) {
    const Field *fld = table.field[i];
    if (!bitmap_is_set(table.read_set, i) || fld->is_flag_set(NOT_SECONDARY_FLAG)) continue;
    if (!Utils::Util::is_support_type(fld->type()))
      return std::string(table.s->table_name.str) + "." + fld->field_name + " type not allowed";
  }
  return std::nullopt;
}

// Fills ctx.m_extra_info.m_partition_infos with the partitions this statement loads: the ones named in
// SECONDARY_LOAD PARTITION (...), otherwise all of them.
void collect_load_partitions(const TABLE &table, Table_ref *table_list, bool is_partition_load,
                             Rapid_load_context &ctx) {
  auto &infos = ctx.m_extra_info.m_partition_infos;

  if (is_partition_load && table.file->get_partition_handler() && table_list->table != nullptr &&
      table_list->table->part_info != nullptr) {
    for_each_named_partition(table_list, table_list->table->part_info,
                             [&infos](const char *name, uint id) { infos.emplace(std::make_pair(name, id)); });
    return;
  }

  for (uint i = 0; i < table.part_info->get_tot_partitions(); ++i)
    infos.emplace(std::make_pair(table.part_info->partitions[i]->partition_name, i));
}

// Waits for the table's already-published change watermark. The unload command holds the table MDL exclusively,
// so no new DML can race in after this barrier; without the drain an in-flight worker could apply to a detached
// partition while a reload creates a fresh object for the same partition key.
int drain_table_changes(THD *thd, table_id_t table_id) {
  using Populate::Populator;
  using TablePropagationWaitResult = Populator::TablePropagationWaitResult;

  auto barrier = Populator::request_table_barrier(table_id);
  while (barrier.needs_wait()) {
    if (thd != nullptr && thd->killed) return HA_ERR_GENERIC;
    if (!Populator::active())
      return fail_secondary("cannot unload Rapid partition while change propagation is stopped");

    const auto result = Populator::wait_table_applied_for(
        table_id, barrier.required_change_id, Populate::QUERY_PROPAGATION_WAIT_SLICE_MS, barrier.buffer_generation);
    // Applied, or failed/detached propagation, which cannot still mutate these partitions.
    if (result == TablePropagationWaitResult::APPLIED || result == TablePropagationWaitResult::BROKEN ||
        result == TablePropagationWaitResult::GONE)
      break;
  }
  return SHANNON_SUCCESS;
}

// SECONDARY_UNLOAD PARTITION (...): detach only the named partitions.
int unload_named_partitions(THD *thd, Table_ref *table_list, table_id_t table_id) {
  auto *part_table = down_cast<Imcs::PartTable *>(Imcs::Imcs::instance()->get_rpd_table(table_id));
  if (part_table == nullptr) return SHANNON_SUCCESS;

  if (int error = drain_table_changes(thd, table_id)) return error;

  for_each_named_partition(table_list, table_list->table->part_info, [part_table](const char *name, uint part_id) {
    part_table->remove_partition(part_key_of(name, part_id));
  });
  return SHANNON_SUCCESS;
}
}  // namespace

ha_rapidpart::ha_rapidpart(handlerton *hton, TABLE_SHARE *table)
    : ha_rapid(hton, table), Partition_helper(this), m_thd(ha_thd()), m_share(nullptr) {}

int ha_rapidpart::open(const char *name, int mode, unsigned int test_if_locked, const dd::Table *table_def) {
  // part_info->partitions[] only holds top-level elements, while the part ids used everywhere in this handler
  // (find_partition(), collect_load_partitions(), PartTable keys) are leaf ids. Subpartitioning is unsupported.
  if (table != nullptr && table->part_info != nullptr && table->part_info->is_sub_partitioned())
    return fail_secondary("subpartitioned tables are not supported");

  int error = ha_rapid::open(name, mode, test_if_locked, table_def);
  if (error) return error;

  // SQL resolves PARTITION (...) through TABLE_SHARE::ha_share before the
  // iterator opens. Publish the name map under the share lock, and let the
  // TABLE_SHARE own it across handler instances and table-cache reuse.
  lock_shared_ha_data();
  auto *part_share = static_cast<Partition_share *>(get_ha_share_ptr());
  if (part_share == nullptr) {
    std::unique_ptr<Partition_share> created(new (std::nothrow) Partition_share());
    if (created && !created->populate_partition_name_hash(table->part_info)) {
      part_share = created.release();
      set_ha_share_ptr(part_share);
    }
  }
  unlock_shared_ha_data();

  if (part_share == nullptr || open_partitioning(part_share)) {
    ha_rapid::close();
    return HA_ERR_INITIALIZATION;
  }
  return ShannonBase::SHANNON_SUCCESS;
}

int ha_rapidpart::close() {
  close_partitioning();
  return ha_rapid::close();
}

int ha_rapidpart::rnd_pos(uchar *, uchar *) {
  // A partition-local Rapid rowid is not globally unique and the current ref
  // format does not encode part_id. Delegating to the base cursor could read a
  // row from the wrong partition. Fail until a {part_id,rowid} ref is defined.
  return HA_ERR_WRONG_COMMAND;
}

int ha_rapidpart::rnd_init(bool scan) {
  m_current_part_empty = false;

  if (m_cursor->init()) {
    m_start_of_scan = false;
    return HA_ERR_GENERIC;
  }

  inited = handler::RND;
  m_start_of_scan = true;
  return (Partition_helper::ph_rnd_init(scan));
}

int ha_rapidpart::rnd_init_in_part(uint part_id, bool) {
  auto partition_ptr = find_partition(*m_cursor, part_id);
  // A snapshot can still see physically deleted rows in a loaded partition.
  m_current_part_empty = partition_ptr == nullptr;
  if (!m_current_part_empty) m_cursor->active_table(std::move(partition_ptr));
  return ShannonBase::SHANNON_SUCCESS;
}

int ha_rapidpart::rnd_next_in_part(uint, uchar *buf) {
  if (m_current_part_empty || inited != handler::RND) return HA_ERR_END_OF_FILE;

  auto *reader_pool = ShannonBase::Imcs::Imcs::pool();
  const bool use_async =
      reader_pool != nullptr &&
      ShannonBase::ResMgmt::work_governor().mode() != ShannonBase::ResMgmt::IsolationMode::SOFT &&
      ShannonBase::ResMgmt::work_governor().mode() != ShannonBase::ResMgmt::IsolationMode::STRICT_CPU &&
      table_share->fields > static_cast<uint>(ShannonBase::RpdEngineConfig::Configuration().async_column_threshold);

  const int error = use_async
                        ? boost::asio::co_spawn(*reader_pool, m_cursor->next_async(buf), boost::asio::use_future).get()
                        : m_cursor->next(buf);

  // Both paths report "no more rows" as either code; the handler API wants END_OF_FILE.
  if (error == HA_ERR_KEY_NOT_FOUND) return HA_ERR_END_OF_FILE;
  if (error != ShannonBase::SHANNON_SUCCESS) return error;

  ha_statistic_increment(&System_status_var::ha_read_rnd_next_count);
  return ShannonBase::SHANNON_SUCCESS;
}

int ha_rapidpart::rnd_end_in_part(uint, bool) { return ShannonBase::SHANNON_SUCCESS; }

int ha_rapidpart::rnd_end() {
  (void)Partition_helper::ph_rnd_end();
  if (m_cursor->end()) return HA_ERR_GENERIC;

  m_start_of_scan = false;
  inited = handler::NONE;
  return ShannonBase::SHANNON_SUCCESS;
}

int ha_rapidpart::index_init(uint keynr, bool sorted) {
  m_part_scan_state.assign(m_tot_parts, PartIndexScanState{});
  m_cursor_part_id = NO_CURRENT_PART_ID;

  if (int error = ph_index_init_setup(keynr, sorted); error) return error;

  if (sorted) {
    // Needed for ordered cross-partition merges (handle_ordered_index_scan()):
    // several partitions' rows are primed and compared concurrently.
    if (int error = init_record_priority_queue(); error) {
      destroy_record_priority_queue();
      return error;
    }
  }

  if (m_cursor->init()) {
    if (sorted) destroy_record_priority_queue();
    return HA_ERR_GENERIC;
  }

  m_cursor->set_active_index(static_cast<int8_t>(keynr));
  active_index = keynr;
  inited = handler::INDEX;
  return ShannonBase::SHANNON_SUCCESS;
}

int ha_rapidpart::index_end() {
  m_part_scan_state.clear();
  m_cursor_part_id = NO_CURRENT_PART_ID;
  if (m_ordered) destroy_record_priority_queue();
  return ha_rapid::index_end();
}

int ha_rapidpart::switch_to_partition(uint part_id) {
  if (part_id == m_cursor_part_id) return ShannonBase::SHANNON_SUCCESS;

  auto partition_ptr = find_partition(*m_cursor, part_id);
  if (partition_ptr == nullptr) return HA_ERR_END_OF_FILE;  // nothing ever loaded for this partition.

  m_cursor->active_table(std::move(partition_ptr));
  m_cursor_part_id = part_id;
  return ShannonBase::SHANNON_SUCCESS;
}

bool ha_rapidpart::row_key_equals_saved(const uchar *buf, const PartIndexScanState &state) const {
  const KEY &key_info = table->key_info[active_index];
  if (state.key.size() != key_info.key_length) return false;
  std::vector<uchar> cur(key_info.key_length);
  key_copy(cur.data(), buf, &key_info, key_info.key_length);
  return std::memcmp(cur.data(), state.key.data(), cur.size()) == 0;
}

bool ha_rapidpart::try_resume_partition(uint part_id, uchar *buf, int *error) {
  auto &state = m_part_scan_state[part_id];
  if (!state.valid) return false;

  const bool reverse = is_reverse_read(state.find_flag);
  const uint key_len = static_cast<uint>(state.key.size());
  // The cursor's range bounds were dropped by the partition switch; re-arm them or a resumed scan runs past
  // the end of an equality/range scan.
  m_cursor->set_end_range(end_range);

  if (state.rowid == INVALID_ROW_ID) {
    // Resuming after a start-lookup miss: there is no "last returned row", so a key-only re-seek is exact.
    *error = m_cursor->index_read(buf, state.key.data(), key_len, state.find_flag);
  } else {
    // Re-seek to the FIRST entry of the run of equal keys (inclusive seek), then walk to the entry that was
    // returned last and step past it. AFTER/BEFORE_KEY would skip every remaining duplicate of that key.
    *error = m_cursor->index_read(buf, state.key.data(), key_len, reverse ? HA_READ_KEY_OR_PREV : HA_READ_KEY_OR_NEXT);
    while (*error == ShannonBase::SHANNON_SUCCESS && m_cursor->position(nullptr) != state.rowid) {
      // Left the run without meeting the saved rowid (entry no longer visible): this row is the next one.
      if (!row_key_equals_saved(buf, state)) goto done;
      *error = reverse ? m_cursor->index_prev(buf) : m_cursor->index_next(buf);
    }
    if (*error == ShannonBase::SHANNON_SUCCESS)
      *error = reverse ? m_cursor->index_prev(buf) : m_cursor->index_next(buf);
  }
done:
  if (*error == ShannonBase::SHANNON_SUCCESS)
    save_scan_position(part_id, buf, reverse);
  else
    state.valid = false;
  return true;
}

void ha_rapidpart::save_scan_position(uint part_id, const uchar *buf, bool reverse) {
  auto &state = m_part_scan_state[part_id];
  const KEY &key_info = table->key_info[active_index];
  state.key.resize(key_info.key_length);
  key_copy(state.key.data(), buf, &key_info, key_info.key_length);
  state.find_flag = scan_flag(reverse);
  state.rowid = m_cursor->position(nullptr);
  state.valid = true;
}

void ha_rapidpart::save_miss_position(uint part_id, const uchar *key, uint key_len, bool reverse) {
  auto &state = m_part_scan_state[part_id];
  if (key == nullptr || key_len == 0) {
    state.valid = false;
    return;
  }
  state.key.assign(key, key + key_len);
  state.find_flag = scan_flag(reverse);
  state.rowid = INVALID_ROW_ID;
  state.valid = true;
}

int ha_rapidpart::index_first_in_part(uint part_id, uchar *buf) {
  if (int error = switch_to_partition(part_id)) return error;

  const int error = m_cursor->index_read(buf, nullptr, 0, HA_READ_KEY_OR_NEXT);
  if (error == ShannonBase::SHANNON_SUCCESS) save_scan_position(part_id, buf, false);
  return error;
}

int ha_rapidpart::index_last_in_part(uint part_id, uchar *buf) {
  if (int error = switch_to_partition(part_id)) return error;

  const int error = m_cursor->index_read(buf, nullptr, 0, HA_READ_BEFORE_KEY);
  // The handler API does not allow this to return HA_ERR_KEY_NOT_FOUND (mirrors ha_rapid::index_last).
  if (error == HA_ERR_KEY_NOT_FOUND) return HA_ERR_END_OF_FILE;
  if (error == ShannonBase::SHANNON_SUCCESS) save_scan_position(part_id, buf, true);
  return error;
}

// Steps one row forward or backward in `part_id`, resuming from the saved position if the cursor was
// parked on another partition in the meantime.
int ha_rapidpart::step_in_part(uint part_id, uchar *buf, bool reverse) {
  const bool same_partition = (part_id == m_cursor_part_id);
  if (int error = switch_to_partition(part_id)) return error;

  int error;
  if (!same_partition && try_resume_partition(part_id, buf, &error)) return error;

  error = reverse ? m_cursor->index_prev(buf) : m_cursor->index_next(buf);
  if (error == ShannonBase::SHANNON_SUCCESS) save_scan_position(part_id, buf, reverse);
  return error;
}

int ha_rapidpart::index_prev_in_part(uint part_id, uchar *buf) { return step_in_part(part_id, buf, true); }

int ha_rapidpart::index_next_in_part(uint part_id, uchar *buf) { return step_in_part(part_id, buf, false); }

int ha_rapidpart::index_next_same_in_part(uint part_id, uchar *buf, const uchar *, uint) {
  return index_next_in_part(part_id, buf);
}

int ha_rapidpart::index_read_map_in_part(uint part_id, uchar *buf, const uchar *key, key_part_map keypart_map,
                                         ha_rkey_function find_flag) {
  if (int error = switch_to_partition(part_id)) return error;

  const uint key_len = calculate_key_len(table, active_index, keypart_map);
  const bool reverse = is_reverse_read(find_flag);

  const int error = m_cursor->index_read(buf, key, key_len, find_flag);
  if (error == ShannonBase::SHANNON_SUCCESS)
    save_scan_position(part_id, buf, reverse);
  else if (error == HA_ERR_KEY_NOT_FOUND)
    save_miss_position(part_id, key, key_len, reverse);
  return error;
}

int ha_rapidpart::index_read_last_map_in_part(uint part_id, uchar *buf, const uchar *key, key_part_map keypart_map) {
  return index_read_map_in_part(part_id, buf, key, keypart_map, HA_READ_PREFIX_LAST);
}

// True (after releasing the row lock) when the row just read lies beyond the end of the range.
bool ha_rapidpart::past_range_end() {
  if (compare_key(end_range) <= 0) return false;
  unlock_row();
  return true;
}

int ha_rapidpart::read_range_first_in_part(uint part_id, uchar *buf, const key_range *start_key,
                                           const key_range *end_key, bool eq_range_arg) {
  uchar *record = buf ? buf : table->record[0];

  eq_range = eq_range_arg;
  set_end_range(end_key, handler::RANGE_SCAN_ASC);
  range_key_part = table->key_info[active_index].key_part;

  const int error =
      start_key ? index_read_map_in_part(part_id, record, start_key->key, start_key->keypart_map, start_key->flag)
                : index_first_in_part(part_id, record);
  if (error) return (error == HA_ERR_KEY_NOT_FOUND) ? HA_ERR_END_OF_FILE : error;

  return past_range_end() ? HA_ERR_END_OF_FILE : ShannonBase::SHANNON_SUCCESS;
}

int ha_rapidpart::read_range_next_in_part(uint part_id, uchar *buf) {
  uchar *record = buf ? buf : table->record[0];

  /* We trust that index_next_same always gives a row in range. */
  if (eq_range) return index_next_same_in_part(part_id, record, end_range->key, end_range->length);

  const int error = index_next_in_part(part_id, record);
  if (error) return error;

  return past_range_end() ? HA_ERR_END_OF_FILE : ShannonBase::SHANNON_SUCCESS;
}

int ha_rapidpart::index_read_idx_map_in_part(uint part_id, uchar *buf, uint index, const uchar *key,
                                             key_part_map keypart_map, ha_rkey_function find_flag) {
  // index_read_idx targets a specific index without a preceding index_init(),
  // possibly different from the one currently active; bracket it exactly like
  // the default handler::index_read_idx_map does for the non-partitioned case.
  // Goes through our own index_init()/index_end() overrides (not ha_rapid's
  // directly) so per-partition scan state is reset consistently too.
  const bool needs_reinit = (index != active_index);
  if (needs_reinit && index_init(index, false)) return HA_ERR_GENERIC;

  int error = index_read_map_in_part(part_id, buf, key, keypart_map, find_flag);

  if (needs_reinit) {
    int end_error = index_end();
    if (!error) error = end_error;
  }
  return error;
}

int ha_rapidpart::write_row_in_new_part(uint) {
  // Unsupported paths must fail loudly; success would expose an uninitialised row buffer.
  return HA_ERR_WRONG_COMMAND;
}

int ha_rapidpart::load_table(const TABLE &table, bool *skip_metadata_update) {
  ut_a(table.file != nullptr);
  ut_ad(table.s != nullptr);

#ifndef NDEBUG
  // As in ha_rapid::load_table(): mysql_secondary_load_or_unload() holds
  // MDL_EXCLUSIVE on the table for the whole operation (sql/sql_table.cc), so
  // no concurrent DML, query or DDL can be touching it while the partitions
  // below are enumerated and copied.
  assert(m_thd != nullptr);
  assert(m_thd->mdl_context.owns_equal_or_stronger_lock(MDL_key::TABLE, table.s->db.str, table.s->table_name.str,
                                                        MDL_SHARED_READ));
#endif

  const char *db = table.s->db.str;
  const char *tbl = table.s->table_name.str;
  auto *mutable_table = const_cast<TABLE *>(&table);
  std::shared_lock mode_lock(Populate::propagation_mode_mutex);
  DEBUG_SYNC(m_thd, "rapid_change_propagation_load_admitted");

  // A partitioned table without partition info cannot be loaded at all, and
  // every partition-enumerating path below dereferences it.
  if (table.part_info == nullptr) return fail_secondary("partitioned table has no partition info");
  if (table.part_info->is_sub_partitioned()) return fail_secondary("subpartitioned tables are not supported");

  // Loading specific partitions? (e.g. SECONDARY_LOAD PARTITION (p1)).
  Table_ref *table_list = statement_table_list(m_thd);
  const bool is_partition_load = table_list != nullptr && table_list->partition_names != nullptr;
  Populate::Populator::LoadState propagation;
  if (const char *error = Populate::Populator::prepare_load(m_thd, mutable_table, propagation, is_partition_load))
    return fail_secondary(error);

  if (!is_partition_load && loaded_tables()->get(db, tbl) != nullptr)
    return fail_secondary(std::string(db) + "." + tbl + " already loaded");

  if (auto unsupported = unsupported_column(table)) return fail_secondary(*unsupported);

  m_thd->set_sent_row_count(0);

  // Read data from InnoDB and load it into Rapid.
  ShannonBase::Rapid_load_context context;
  context.m_table = mutable_table;
  context.m_table_id = table.file->get_table_id();
  context.m_thd = m_thd;
  context.m_extra_info.m_keynr = active_index;
  context.m_schema_name = db;
  context.m_table_name = tbl;
  context.m_sch_tb_name = context.m_schema_name + "." + context.m_table_name;
  // Bulk load, not DML. Leaving m_oper at its PROPAGATION default sends every
  // row down Imcu::insert_row()'s DML branch: a WAL prepare/commit pair per row
  // for data being read out of InnoDB (which is already durable), and a journal
  // entry per row. With no SCN the entry is ACTIVE, so its txn id lands in
  // active_txns and nothing ever commits it -- has_uncommitted_changes() stays
  // true for the life of the process, the checkpoint gate refuses every
  // snapshot, the WAL is never truncated and fast recovery can never arm. Even
  // where an SCN is set the entries alone keep is_fully_visible() false, which
  // costs every scan the per-row visibility walk.
  context.m_extra_info.m_oper = ShannonBase::Rapid_context::extra_info_t::OperType::LOAD;

  context.m_trx = Transaction::get_or_create_trx(m_thd);
  if (context.m_trx == nullptr) return fail_secondary("cannot start a Rapid transaction for the load");
  context.m_trx->begin_stmt();
  context.m_extra_info.m_trxid = context.m_trx->get_id();
  auto &coordinator = TransactionCoordinator::instance();
  const uint64_t load_scn = coordinator.allocate_scn();
  if (!load_scn) {
    context.m_trx->rollback_stmt();
    return fail_secondary("cannot allocate the Rapid load SCN");
  }
  auto abandon_scn = create_scope_guard([&] { coordinator.abandon_commit_scn(load_scn); });
  context.m_extra_info.m_scn = load_scn;

  collect_load_partitions(table, table_list, is_partition_load, context);

  auto info = RpdMirror::Registry::find(context.m_sch_tb_name);
  rpd_table_meta_info_t before_load;
  // Only BEGIN and the scanner's progress fields belong to this load.
  auto copy_load_progress = [](const rpd_table_meta_info_t &from, rpd_table_meta_info_t &to) {
    to.snapshot_scn = from.snapshot_scn;
    to.persisted_scn = from.persisted_scn;
    to.nrows = from.nrows;
    to.size_bytes = from.size_bytes;
    to.load_start_stamp = from.load_start_stamp;
    to.loading_progress = from.loading_progress;
    to.recommended_read_threads = from.recommended_read_threads;
  };
  if (info)
    info->with_meta([&](const rpd_table_meta_info_t &meta) {
      copy_load_progress(meta, before_load);
      before_load.load_status = meta.load_status;
    });

  RpdMirror::update_rpd_meta_info(&context, &table, RpdMirror::LoadMetaStage::BEGIN);
  if (ha_rapidpart::load_table(&context, mutable_table)) {
    if (info)
      info->with_meta([&](rpd_table_meta_info_t &meta) {
        copy_load_progress(before_load, meta);
        if (meta.load_status == load_status_t::LOADING_RPDGSTABSTATE) meta.load_status = before_load.load_status;
      });
    // ha_rapidpart::load_table() already raised a specific error and cleaned up its own state; only add one if it did
    // not.
    int error{HA_ERR_GENERIC};
    if (!m_thd->is_error()) error = fail_secondary("load of " + context.m_sch_tb_name + " into Rapid failed");
    context.m_trx->rollback_stmt();
    return error;
  }
  RpdMirror::update_rpd_meta_info(&context, &table, RpdMirror::LoadMetaStage::END);
  if (context.m_trx->commit()) return fail_secondary("cannot commit the Rapid load transaction");

  coordinator.observe_commit_scn(load_scn);
  abandon_scn.release();

  // For partition-level loads on an already-loaded table, the share and
  // loaded-table entry already exist — don't replace them.
  if (is_partition_load && loaded_tables()->get(db, tbl) != nullptr) return ShannonBase::SHANNON_SUCCESS;

  m_share = std::make_shared<RapidPartShare>(table);
  m_share->is_partitioned = true;
  m_share->m_tableid = context.m_table_id;

  loaded_tables()->add(db, tbl, m_share);
  if (loaded_tables()->get(db, tbl) == nullptr) {
    my_error(ER_NO_SUCH_TABLE, MYF(0), db, tbl);
    return HA_ERR_KEY_NOT_FOUND;
  }

  // Start the population thread now that a table is loaded.
  if (const char *error = Populate::Populator::start(propagation)) return fail_secondary(error);
  return ShannonBase::SHANNON_SUCCESS;
}

int ha_rapidpart::unload_table(const char *db_name, const char *table_name, bool error_if_not_loaded) {
  std::shared_lock mode_lock(Populate::propagation_mode_mutex);
  const auto share = loaded_tables()->get(db_name, table_name);
  if (!share && error_if_not_loaded)
    return fail_secondary(std::string(db_name) + "." + table_name + " table is not loaded into rapid yet");

  const auto table_id = share ? share->m_tableid : 0;

  // SECONDARY_UNLOAD PARTITION (p0, p2): remove only the named partitions and leave the
  // loaded-table entry intact, because other partitions may still be loaded and
  // later partition-level operations must still find the table.
  Table_ref *table_list = statement_table_list(m_thd);
  if (table_list != nullptr && table_list->partition_names != nullptr && table_list->table != nullptr &&
      table_list->table->part_info != nullptr) {
    if (Populate::configured_change_propagation_mode.load() == Populate::CopyInfoMode::COMMITTED_BINLOG)
      return fail_secondary("COMMITTED_BINLOG requires unloading the whole partitioned table");
    return unload_named_partitions(m_thd, table_list, table_id);
  }

  // Full table unload.
  ShannonBase::Populate::Populator::unload(table_id);

  ShannonBase::Rapid_load_context context;
  context.m_table = nullptr;  // see ha_rapid::unload_table()
  context.m_thd = m_thd;
  context.m_extra_info.m_keynr = active_index;
  context.m_schema_name = db_name;
  context.m_table_name = table_name;
  Imcs::Imcs::instance()->unload_table(&context, table_id, false);

  // Erase the column meta info.
  ShannonBase::RpdColumnRegistry::Instance().erase_if([&](const auto &col) {
    return std::strcmp(db_name, col.schema_name) == 0 && std::strcmp(table_name, col.table_name) == 0;
  });

  loaded_tables()->erase(db_name, table_name);
  ShannonBase::RpdMirror::Registry::mark_unloaded(db_name, table_name);

  if (!loaded_tables()->size()) ShannonBase::Populate::Populator::shutdown();

  return ShannonBase::SHANNON_SUCCESS;
}

namespace {
// One worker's private THD, TABLE copy and cloned handler for a parallel partition scan.
class PartitionLoadThreadContext {
 public:
  PartitionLoadThreadContext() { my_thread_init(); }

  PartitionLoadThreadContext(const PartitionLoadThreadContext &) = delete;
  PartitionLoadThreadContext &operator=(const PartitionLoadThreadContext &) = delete;

  ~PartitionLoadThreadContext() {
    cleanup();
    my_thread_end();
  }

  // true on failure, following the MySQL handler convention.
  bool initialize(const Rapid_load_context *context) {
    m_thd = new THD;
    if (!m_thd) return true;

    m_thd->set_new_thread_id();
    m_thd->thread_stack = (char *)this;
    m_thd->set_command(COM_DAEMON);
    m_thd->security_context()->skip_grants();
    m_thd->system_thread = NON_SYSTEM_THREAD;
    m_thd->store_globals();
    m_thd->lex->sql_command = SQLCOM_SELECT;

    // A private TABLE over the source TABLE_SHARE; the invoker holds the share reference.
    TABLE_SHARE *share = context->m_table->s;
    m_table = (TABLE *)m_thd->mem_root->Alloc(sizeof(TABLE));
    if (!m_table) return true;

    if (open_table_from_share(m_thd, share, share->path.str, 0, SKIP_NEW_HANDLER, 0, m_table, false, nullptr))
      return true;

    m_table->in_use = nullptr;
    m_table->file = nullptr;
    m_table->alias_name_used = context->m_table->alias_name_used;

    bitmap_copy(&m_table->def_read_set, context->m_table->read_set);
    bitmap_copy(&m_table->def_write_set, context->m_table->write_set);
    return false;
  }

  // Clones the source handler so each worker keeps its own partition cursor.
  bool clone_handler(ha_innopart *file, const Rapid_load_context *context, std::mutex &clone_mutex) {
    const char *normalized_path = context->m_table->s->normalized_path.str;

    std::lock_guard<std::mutex> lock(clone_mutex);
    THD *saved = context->m_table->in_use;
    context->m_table->in_use = m_thd;
    auto *cloned = static_cast<ha_innopart *>(file->clone(normalized_path, m_thd->mem_root));
    context->m_table->in_use = saved;
    if (!cloned) return true;

    // clone() inherits the open state, so ha_open() is not needed.
    m_handler = cloned;
    m_handler->change_table_ptr(m_table, m_table->s);
    m_table->file = m_handler;
    return false;
  }

  int end_transactions() {
    if (m_transactions_ended || !m_thd) return ShannonBase::SHANNON_SUCCESS;

    const int ret = m_error.load() ? (trans_rollback_stmt(m_thd) || trans_rollback(m_thd))
                                   : (trans_commit_stmt(m_thd) || trans_commit(m_thd));
    ShannonBase::Transaction::free_trx_from_thd(m_thd);
    m_transactions_ended = true;
    return ret;
  }

  void cleanup() {
    end_transactions();

    if (m_handler) {
      m_handler->ha_close();
      m_handler = nullptr;
    }

    if (m_table) {
      closefrm(m_table, false);
      // open_table_from_share() bumped the share's histogram reference; closefrm() does not release it.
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

  THD *thd() { return m_thd; }

  ha_innopart *handler() { return m_handler; }

  void set_error() { m_error.store(true); }

  void allocate_buffer(size_t size) {
    m_buff_size = size;
    m_rec_buff = std::make_unique<uchar[]>(m_buff_size);
  }

  size_t buffer_size() const { return m_buff_size; }

  uchar *allocated_buffer() const { return m_rec_buff.get(); }

 private:
  std::atomic<bool> m_error{false};
  bool m_transactions_ended{false};
  THD *m_thd{nullptr};
  ha_innopart *m_handler{nullptr};
  TABLE *m_table{nullptr};

  std::unique_ptr<uchar[]> m_rec_buff{nullptr};
  size_t m_buff_size{0};
};

// Takes the worker handler's external lock for its lifetime, which starts the transaction the scan reads in.
class PartitionLoadHandlerLock {
 public:
  PartitionLoadHandlerLock(handler *h, THD *thd, int lock_type) : m_handler(h), m_thd(thd) {
    DBUG_EXECUTE_IF("secondary_engine_rapid_part_lock_error", return;);
    if (m_handler && m_handler->ha_external_lock(m_thd, lock_type) == 0) m_locked = true;
  }

  PartitionLoadHandlerLock(const PartitionLoadHandlerLock &) = delete;
  PartitionLoadHandlerLock &operator=(const PartitionLoadHandlerLock &) = delete;

  ~PartitionLoadHandlerLock() { unlock(); }

  bool locked() const { return m_locked; }

  void unlock() {
    if (m_locked && m_handler) {
      m_handler->ha_external_lock(m_thd, F_UNLCK);
      m_locked = false;
    }
  }

 private:
  handler *m_handler{nullptr};
  THD *m_thd{nullptr};
  bool m_locked{false};
};

// One partition's scan result, published to the load's error report.
struct partition_load_task_t {
  uint part_id{0};
  std::string part_key;
  int result{0};
  uint64_t rows_loaded{0};
  std::string error_msg;
};

void assert_load_holds_mdl(const Rapid_load_context *context) {
#ifndef NDEBUG
  if (context == nullptr || context->m_thd == nullptr) return;
  assert(context->m_thd->mdl_context.owns_equal_or_stronger_lock(MDL_key::TABLE, context->m_schema_name.c_str(),
                                                                 context->m_table_name.c_str(), MDL_SHARED_READ));
#else
  (void)context;
#endif
}
}  // namespace

// Creates the PartTable, or adds the requested partitions to the one an earlier load built.
int ha_rapidpart::create_or_reuse_parttable(const Rapid_load_context *context, const TABLE *source,
                                            uint64_t load_watermark) {
  auto *imcs = Imcs::Imcs::instance();

  if (auto existing = imcs->get_rpd_table<std::shared_ptr<Imcs::RpdTable>>(context->m_table_id); existing) {
    if (existing->type() != Imcs::RpdTable::TYPE::PARTTABLE) {
      my_error(ER_SECONDARY_ENGINE, MYF(0), ("Rapid table " + context->m_sch_tb_name + " is not partitioned").c_str());
      return HA_ERR_GENERIC;
    }
    return down_cast<Imcs::PartTable *>(existing.get())->build_partitions(context, load_watermark);
  }

  Imcs::TableConfig table_cfg;
  table_cfg.max_table_mem_size = 0.1 * SHANNON_SMALL_TABLE_MEMORY_SIZE;  // Parent Table[placeholder]
  auto rpd_part_table = std::make_unique<Imcs::PartTable>(source, table_cfg);
  if (!rpd_part_table->has_memory_pool()) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
             "Out of Rapid memory while reserving the table sub-pool. Raise rapid_memory_size_max or unload tables.");
    return HA_ERR_GENERIC;
  }
  if (rpd_part_table->build_partitions(context, load_watermark)) {
    my_error(ER_SECONDARY_ENGINE, MYF(0), ("try to build " + context->m_sch_tb_name + " partitions failed").c_str());
    return HA_ERR_GENERIC;
  }
  return imcs->register_table(std::move(rpd_part_table));
}

int ha_rapidpart::scan_partitions(const Rapid_load_context *context, ha_innopart *file, Imcs::PartTable *part_table) {
  assert_load_holds_mdl(context);

  ha_innopart *const scan = file;

  auto table_info = ShannonBase::RpdMirror::Registry::find(context->m_sch_tb_name);
  if (!table_info) {
    sql_print_error("Rapid partition load: RPD Mirror entry not found for %s", context->m_sch_tb_name.c_str());
    return HA_ERR_GENERIC;
  }
  constexpr uint64_t kProgressInterval{1024};
  const uint64_t total_to_load = std::max<uint64_t>(1, table_info->meta_copy().nrows);
  table_info->with_meta([](rpd_table_meta_info_t &meta) { meta.load_status = load_status_t::LOADING_RPDGSTABSTATE; });

  uint64_t rows_seen{0};
  context->m_thd->set_sent_row_count(0);
  TrxIsolationGuard iso_guard(thd_to_trx(context->m_thd), trx_t::READ_COMMITTED);

  for (auto &[part_name, part_id] : context->m_extra_info.m_partition_infos) {
    auto partkey{part_name};
    partkey.append("#").append(std::to_string(part_id));
    auto partition_ptr = part_table->get_partition(partkey);
    if (!partition_ptr) {
      my_error(ER_SECONDARY_ENGINE, MYF(0), "partition load target is missing");
      return HA_ERR_GENERIC;
    }

    Rapid_load_context::extra_info_t::m_active_part_key = partkey;
    if (scan->inited == handler::NONE && scan->rnd_init_in_part(part_id, true)) {
      my_error(ER_NO_SUCH_TABLE, MYF(0), context->m_schema_name.c_str(), context->m_table_name.c_str());
      return HA_ERR_GENERIC;
    }

    int tmp{HA_ERR_GENERIC};
    while ((tmp = scan->rnd_next_in_part(part_id, context->m_table->record[0])) != HA_ERR_END_OF_FILE) {
      if (tmp == HA_ERR_RECORD_DELETED) continue;
      if (tmp == HA_ERR_KEY_NOT_FOUND) break;
      if (tmp != ShannonBase::SHANNON_SUCCESS || context->m_thd->killed) {
        scan->rnd_end_in_part(part_id, true);
        if (!context->m_thd->is_error()) {
          if (tmp != ShannonBase::SHANNON_SUCCESS)
            scan->print_error(tmp, MYF(0));
          else
            my_error(ER_QUERY_INTERRUPTED, MYF(0));
        }
        return HA_ERR_GENERIC;
      }

      DBUG_EXECUTE_IF("secondary_engine_rapid_load_table_error", {
        my_error(ER_SECONDARY_ENGINE, MYF(0), context->m_sch_tb_name.c_str());
        scan->rnd_end_in_part(part_id, true);
        return HA_ERR_GENERIC;
      });

      if (partition_ptr->insert_row(context, context->m_table->record[0]) != ShannonBase::SHANNON_SUCCESS) {
        scan->rnd_end_in_part(part_id, true);
        my_error(ER_SECONDARY_ENGINE, MYF(0),
                 ("load data from " + context->m_sch_tb_name + "." + partkey + " to rapid failed").c_str());
        return HA_ERR_GENERIC;
      }

      context->m_thd->inc_sent_row_count(1);
      if (++rows_seen % kProgressInterval == 0) {
        const double progress = 0.1 + ((context->m_thd->get_sent_row_count() * 1.0) / total_to_load) * 0.7;
        table_info->with_meta([progress](rpd_table_meta_info_t &meta) { meta.loading_progress = progress; });
      }
    }

    // A small partition still has to report its final progress; the interval above cannot decide that.
    {
      const double progress = 0.1 + ((context->m_thd->get_sent_row_count() * 1.0) / total_to_load) * 0.7;
      table_info->with_meta([progress](rpd_table_meta_info_t &meta) { meta.loading_progress = progress; });
    }

    scan->rnd_end_in_part(part_id, true);
    part_table->meta().update_stat_n_rows();
  }

  return ShannonBase::SHANNON_SUCCESS;
}

int ha_rapidpart::scan_partitions_parallel(const Rapid_load_context *context, ha_innopart *file,
                                           Imcs::PartTable *part_table) {
  assert_load_holds_mdl(context);

  context->m_thd->set_sent_row_count(0);

  std::vector<partition_load_task_t> tasks;
  tasks.reserve(context->m_extra_info.m_partition_infos.size());

  TrxIsolationGuard iso_guard(thd_to_trx(context->m_thd), trx_t::READ_COMMITTED);
  for (auto &[part_name, part_id] : context->m_extra_info.m_partition_infos) {
    partition_load_task_t task;
    task.part_id = part_id;
    task.part_key = part_name + "#" + std::to_string(part_id);
    tasks.push_back(std::move(task));
  }
  unsigned int num_threads = std::max(1u, static_cast<unsigned int>(std::thread::hardware_concurrency() * 0.8));
  num_threads = std::min(num_threads, static_cast<unsigned int>(tasks.size()));
  if (num_threads < 2 && tasks.size() > 1) num_threads = 2;

  std::mutex error_mutex, clone_mutex;
  std::atomic<uint64_t> total_rows{0};
  std::atomic<bool> has_error{false};

  auto load_one_partition = [&](PartitionLoadThreadContext *ctx, partition_load_task_t &task,
                                ha_innopart *task_handler) -> int {
    task.rows_loaded = 0;

#ifdef SHANNON_POSIX_PLATFORM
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

    bool part_initialized{false};
    struct PartitionGuard {
      bool &initialized;
      ha_innopart *handler;
      uint part_id;

      ~PartitionGuard() {
        if (initialized && handler) handler->rnd_end_in_part(part_id, true);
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

    auto partition_ptr = part_table->get_partition(task.part_key);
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

      if (partition_ptr->insert_row(context, rec_buff) != ShannonBase::SHANNON_SUCCESS) {
        std::lock_guard<std::mutex> lock(error_mutex);
        if (!has_error.load()) {
          task.error_msg = "load data from " + context->m_sch_tb_name + "." + task.part_key + " to rapid failed";
          task.result = HA_ERR_GENERIC;
          has_error.store(true);
        }
        return HA_ERR_GENERIC;
      }

      task.rows_loaded++;
    }

    part_table->meta().update_stat_n_rows();
    return ShannonBase::SHANNON_SUCCESS;
  };

  if (context->m_thd->in_multi_stmt_transaction_mode()) trans_commit_stmt(context->m_thd);

  DBUG_EXECUTE_IF("check_trx_state", {
    if (UT_LIST_GET_LEN(trx_sys->mysql_trx_list) > 0) {
      sql_print_warning("trx_sys->mysql_trx_list has %lu transactions before load",
                        UT_LIST_GET_LEN(trx_sys->mysql_trx_list));
    }
  });

  std::atomic_size_t task_idx{0};
  std::vector<IB_thread> workers_pool;
  auto worker_body = [&]() {
    PartitionLoadThreadContext ctx;
    ctx.allocate_buffer(context->m_table->s->rec_buff_length);

    if (ctx.initialize(context) || ctx.clone_handler(file, context, clone_mutex)) {
      has_error.store(true);
      ctx.set_error();
      return;
    }
    PartitionLoadHandlerLock handler_lock(ctx.handler(), ctx.thd(), F_RDLCK);
    if (!handler_lock.locked()) {
      has_error.store(true);
      ctx.set_error();
      return;
    }

    ha_innopart *const scan = ctx.handler();
    while (true) {
      const size_t current_task = task_idx.fetch_add(1);
      if (current_task >= tasks.size() || has_error.load()) break;

      auto &task = tasks[current_task];
      int result;
      try {
        result = load_one_partition(&ctx, task, scan);
      } catch (const std::exception &e) {
        result = HA_ERR_GENERIC;
        task.result = HA_ERR_GENERIC;
        task.error_msg = "out of memory loading " + context->m_sch_tb_name + "." + task.part_key + ": " + e.what();
      }
      if (result != ShannonBase::SHANNON_SUCCESS) {
        has_error.store(true);
        ctx.set_error();
        break;
      }
      total_rows.fetch_add(task.rows_loaded);
    }

    handler_lock.unlock();  // Release the handler lock first.
    if (ctx.end_transactions()) has_error.store(true);
  };

  auto worker_func = [&]() {
    try {
      worker_body();
    } catch (const std::exception &e) {
      has_error.store(true);
      sql_print_error("Rapid partition load worker failed: %s", e.what());
    } catch (...) {
      // Thread boundary: this runs inside os_thread_create; an exception
      // escaping the callback would terminate the server.
      has_error.store(true);
      LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, "Rapid partition load worker failed with an unknown exception");
    }
  };

  // Join already started workers even if a later thread cannot be created.
  try {
    workers_pool.reserve(num_threads);
    for (unsigned int i = 0; i < num_threads; ++i) {
      workers_pool.emplace_back(os_thread_create(rapid_parallel_part_thread_key, i, worker_func));
      workers_pool.back().start();
    }
  } catch (const std::system_error &e) {
    has_error.store(true);
    sql_print_error("Rapid partition load worker creation failed: %s", e.what());
  } catch (const std::bad_alloc &) {
    has_error.store(true);
  }

  for (auto &worker : workers_pool) {
    if (thread_is_active(worker)) worker.join();
  }

  if (has_error.load()) {
    for (const auto &task : tasks) {
      if (task.result == ShannonBase::SHANNON_SUCCESS) continue;
      if (!task.error_msg.empty())
        my_error(ER_SECONDARY_ENGINE, MYF(0), task.error_msg.c_str());
      else
        my_error(ER_NO_SUCH_TABLE, MYF(0), context->m_schema_name.c_str(), context->m_table_name.c_str());
      return HA_ERR_GENERIC;
    }
    my_error(ER_SECONDARY_ENGINE, MYF(0), ("load " + context->m_sch_tb_name + " failed; see the error log").c_str());
    return HA_ERR_GENERIC;
  }

  context->m_thd->set_sent_row_count(total_rows.load());
  return ShannonBase::SHANNON_SUCCESS;
}

int ha_rapidpart::load_table(Rapid_load_context *context, const TABLE *source) {
  ut_a(source);
  if (source->part_info == nullptr) return fail_secondary("partitioned table has no partition info");
  if (source->part_info->is_sub_partitioned()) return fail_secondary("subpartitioned tables are not supported");

  ResMgmt::WorkScope resources;
  if (const char *error = resources.enter(context->m_thd, ResMgmt::WorkClass::MAINT, false)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), error);
    return HA_ERR_GENERIC;
  }

  auto *imcs = Imcs::Imcs::instance();
  const auto table_id = context->m_table_id;

  // SECONDARY_LOAD PARTITION (...) fills this before calling; self-load and recovery leave it empty.
  if (context->m_extra_info.m_partition_infos.empty()) {
    for (uint index = 0; index < source->part_info->get_tot_partitions(); ++index)
      context->m_extra_info.m_partition_infos.emplace(source->part_info->partitions[index]->partition_name, index);
  }

  // A PartTable an earlier load built is filled, not replaced; only a load that
  // created the registry entry may drop it again when the scan fails.
  auto prior = imcs->get_rpd_table<std::shared_ptr<Imcs::RpdTable>>(table_id);
  if (prior && prior->type() != Imcs::RpdTable::TYPE::PARTTABLE) {
    my_error(ER_SECONDARY_ENGINE, MYF(0), ("Rapid table " + context->m_sch_tb_name + " is not partitioned").c_str());
    return HA_ERR_GENERIC;
  }
  const bool entry_preexisted = prior != nullptr;

  // Everything committed at or below this watermark is already visible to the scan below.
  const uint64_t load_watermark = Populate::Populator::request_table_barrier(table_id).required_change_id;

  auto *innopart = dynamic_cast<ha_innopart *>(source->file);
  if (innopart == nullptr) {
    my_error(ER_SECONDARY_ENGINE, MYF(0), "source handler is not a partitioned InnoDB handler");
    return HA_ERR_GENERIC;
  }

  const bool parallel = context->m_extra_info.m_partition_infos.size() >
                            ShannonBase::RpdEngineConfig::Configuration().para_parttb_load_threshold &&
                        !ResMgmt::limits_execution(ResMgmt::work_governor().mode());

  const auto load = [&]() -> int {
    if (const int rc = create_or_reuse_parttable(context, source, load_watermark)) return rc;

    auto loaded = imcs->get_rpd_table<std::shared_ptr<Imcs::RpdTable>>(table_id);
    if (!loaded || loaded->type() != Imcs::RpdTable::TYPE::PARTTABLE) {
      sql_print_error("Rapid partition load: %s missing from the registry after build_partitions()",
                      context->m_sch_tb_name.c_str());
      return HA_ERR_GENERIC;
    }
    auto *part_table = down_cast<Imcs::PartTable *>(loaded.get());

    return imcs->guard_load(table_id, context->m_schema_name.c_str(), context->m_table_name.c_str(), !entry_preexisted,
                            [&] {
                              return parallel ? scan_partitions_parallel(context, innopart, part_table)
                                              : scan_partitions(context, innopart, part_table);
                            });
  };

  // Roll the partition set back if an incremental load fails.
  if (prior) return down_cast<Imcs::PartTable *>(prior.get())->guard_partition_load(load);
  return load();
}
}  // namespace ShannonBase
