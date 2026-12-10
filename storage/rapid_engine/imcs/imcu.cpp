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

   Copyright (c) 2023, 2024, 2025 Shannon Data AI and/or its affiliates.
*/
#include "storage/rapid_engine/imcs/imcu.h"
#include "scope_guard.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"

#include <limits.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <shared_mutex>

#include <iterator>
#include <limits>
#include <sstream>

#include "sql/debug_sync.h"               // DBUG_SIGNAL_WAIT_FOR
#include "sql/field.h"                    //Field
#include "sql/field_common_properties.h"  // is_numeric_type
#include "sql/sql_class.h"
#include "sql/table.h"  //TABLE

#include "storage/innobase/include/mach0data.h"

#include "include/my_dbug.h"  // DBUG_EXECUTE_IF, DBUG_SUICIDE

#include "storage/rapid_engine/imcs/imcs.h"  // imcs:pool
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/imcs/table0persistence.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/utils/crc.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Imcs {
Imcu::Imcu(RpdTable *owner, TableMetadata &table_meta, row_id_t start_row, size_t capacity,
           std::shared_ptr<Utils::MemoryPool> mem_pool)
    : m_memory_pool(mem_pool), m_owner_table(owner) {
  m_header.imcu_id = owner->meta().total_imcus.fetch_add(1);
  m_header.start_row = start_row;
  m_header.end_row = start_row + capacity;
  m_header.capacity = capacity;
  m_header.current_rows.store(0, std::memory_order_relaxed);
  m_header.created_at = std::chrono::system_clock::now();
  m_header.last_modified = std::chrono::system_clock::now();

  // The tombstone bitmap and the per-column NULL bitmaps are allocated on
  // first use -- see ensure_del_mask_locked() / ensure_null_mask_locked().
  // A table that never deletes, or a column that is never NULL, therefore
  // carries no bitmap at all instead of one per IMCU.
  m_header.null_masks.reserve(owner->meta().fields.size());

  m_column_units.reserve(owner->meta().fields.size());
  m_cu_array.reserve(owner->meta().fields.size());
  for (auto &fld_meta : owner->meta().fields) {
    const bool is_secondary_field = fld_meta.is_secondary_field;
    auto cu_fld = is_secondary_field
                      ? std::make_unique<CU>(this, fld_meta, fld_meta.field_id, m_header.capacity, m_memory_pool)
                      : nullptr;
    CU *cu_ptr = cu_fld.get();
    m_column_units.emplace(fld_meta.field_id, std::move(cu_fld));
    m_cu_array.push_back(cu_ptr);
    m_header.null_masks.emplace_back(nullptr);
  }

  // create transaction journal associated with this imuc.
  m_header.txn_journal = std::make_unique<TransactionJournal>(m_header.capacity);

  // create storage index associated with this imcu.
  m_header.storage_index = std::make_unique<StorageIndex>(table_meta.num_columns, this);
}

row_id_t Imcu::insert_row(const Rapid_load_context *context, const RowBuffer &row_data) {
  // Hold the DML barrier for the entire mutation so a concurrent checkpoint
  // cannot observe a half-written row (checkpoint takes it exclusively).
  std::unique_lock<std::shared_mutex> dml_lock(m_mutation_mutex);

  // 1. allocate local row_id.
  row_id_t local_row_id = allocate_row_id();
  if (local_row_id == INVALID_ROW_ID) return INVALID_ROW_ID;  // IMCU full.

  // Settle the reservation even if a cell or journal allocation throws.
  auto abandon = create_scope_guard([&] {
    rollback_inserted_row_locked(local_row_id);
    m_frontier.complete(local_row_id);
  });

  // Widen the reserved-but-empty window so a concurrent reader can try to
  // reach the slot. At this point the row id is taken but no column data, no
  // NULL mask bit and no journal entry exist for it, which is precisely the
  // state the published frontier keeps readers out of. A reader that returns this row
  // is reading uninitialized CU memory.
  DBUG_SIGNAL_WAIT_FOR(context->m_thd, "rapid_stall_before_row_publish", "rapid_row_reserved",
                       "rapid_row_publish_continue");

  DBUG_EXECUTE_IF("rapid_crash_before_row_write", DBUG_SUICIDE(););

  Transaction::ID txn_id = context->m_extra_info.m_trxid;
  uint64 scn = context->m_extra_info.m_scn;
  const bool is_load = (context->m_extra_info.m_oper == Rapid_context::extra_info_t::OperType::LOAD);

  // 2. write to each column.
  for (size_t col_idx = 0; col_idx < row_data.get_num_columns(); col_idx++) {
    CU *cu = get_cu(static_cast<uint32>(col_idx));
    if (!cu) continue;  // means is `NOT_SECONDARY` field.

    auto row_col_data = row_data.get_column(col_idx);
    // dealing with NULL
    if (row_col_data->flags.is_null) {
      ut_a(row_col_data->data == nullptr);

      std::unique_lock lock(m_header_mutex);
      bit_array_t *null_mask = ensure_null_mask_locked(static_cast<uint32>(col_idx));
      // The CU exists (checked above), so this column tracks NULLs.
      ut_a(null_mask != nullptr);
      if (null_mask == nullptr) return INVALID_ROW_ID;

      Utils::Util::bit_array_set(null_mask, local_row_id);
      m_header.storage_index->update_null(col_idx);
    }

    // write data（dont create version due to its insertion）
    const int write_ret = cu->write(context, local_row_id, row_col_data->data, row_col_data->length);
    if (write_ret != ShannonBase::SHANNON_SUCCESS) return INVALID_ROW_ID;

    // update Storage Index
    auto src_fld = m_owner_table->meta().fields[col_idx].source_fld;
    bool is_numeric_or_enum =
        is_numeric_type(row_col_data->type) || is_temporal_type(row_col_data->type) ||
        (src_fld && (src_fld->real_type() == MYSQL_TYPE_ENUM || src_fld->real_type() == MYSQL_TYPE_SET));
    if (row_col_data->data && is_numeric_or_enum) {
      double numeric_val = Utils::Util::get_field_numeric<double>(src_fld, row_col_data->data, nullptr,
                                                                  m_owner_table->meta().db_low_byte_first);
      m_header.storage_index->update(col_idx, numeric_val);
    }
  }

  // 3. Publish transaction journal + statistics only after the operation is
  // committed (so a failed INSERT leaves no journal/counter residue).
  if (!is_load) {
    std::unique_lock lock(m_header_mutex);
    TransactionJournal::Entry entry;
    entry.row_id = local_row_id;
    entry.txn_id = txn_id;
    entry.operation = static_cast<uint8_t>(OPER_TYPE::OPER_INSERT);
    entry.status = (scn > 0) ? TransactionJournal::COMMITTED : TransactionJournal::ACTIVE;
    entry.scn = scn;
    entry.timestamp = std::chrono::system_clock::now();

    m_header.txn_journal->add_entry(std::move(entry));

    m_header.insert_count.fetch_add(1);
  }

  increment_version();

  // Publish last. Everything above -- the CU writes, the row directory, the
  // NULL masks and the journal entry -- has to be in place before any reader
  // can reach this slot, otherwise a scan bounded by the frontier would read an
  // uninitialized row and, with no journal entry yet to make it hide,
  // is_fully_visible() would report it as unconditionally visible.
  abandon.release();
  m_frontier.complete(local_row_id);

  return local_row_id;
}

bool Imcu::set_tombstone_locked(row_id_t local_row_id) {
  bit_array_t *tombstones = ensure_del_mask_locked();
  if (Utils::Util::bit_array_get(tombstones, local_row_id)) return false;

  Utils::Util::bit_array_set(tombstones, local_row_id);
  add_tombstones_locked(1);
  return true;
}

bit_array_t *Imcu::ensure_del_mask_locked() {
  if (!m_header.del_mask) m_header.del_mask = std::make_unique<bit_array_t>(m_header.capacity);
  return m_header.del_mask.get();
}

bit_array_t *Imcu::ensure_null_mask_locked(uint32 col_idx) {
  if (col_idx >= m_header.null_masks.size()) return nullptr;
  // A column with no CU is not a secondary field, so it never carries NULLs.
  if (get_cu(col_idx) == nullptr) return nullptr;

  auto &null_mask = m_header.null_masks[col_idx];
  if (!null_mask) null_mask = std::make_unique<bit_array_t>(m_header.capacity);
  return null_mask.get();
}

bit_array_t *Imcu::ensure_del_mask() {
  std::unique_lock lock(m_header_mutex);
  return ensure_del_mask_locked();
}

bit_array_t *Imcu::ensure_null_mask(uint32 col_idx) {
  std::unique_lock lock(m_header_mutex);
  return ensure_null_mask_locked(col_idx);
}

void Imcu::add_tombstones_locked(size_t count) {
  if (count == 0) return;
  m_header.delete_count.fetch_add(count, std::memory_order_acq_rel);
  const auto rows = m_header.current_rows.load(std::memory_order_acquire);
  if (rows > 0) m_header.delete_ratio = static_cast<double>(m_header.delete_count.load()) / rows;
}

#ifndef NDEBUG
void Imcu::assert_tombstone_counter_consistent() const {
  // Not an equality: aborting a DELETE clears its del_mask bit and leaves the
  // counter alone on purpose, so delete_count is a monotonic upper bound. The
  // direction that is load-bearing is the one is_fully_visible() reads --
  // delete_count == 0 must mean no bit is set.
  const uint64 bits = m_header.del_mask ? static_cast<uint64>(m_header.del_mask->count_ones()) : 0;
  ut_a(bits <= m_header.delete_count.load(std::memory_order_acquire));
}
#endif

void Imcu::rollback_inserted_row_locked(row_id_t local_row_id) {
  // Caller must already hold m_mutation_mutex exclusively for the whole mutation.
  if (local_row_id >= m_header.current_rows.load(std::memory_order_acquire)) return;

  {
    std::unique_lock lock(m_header_mutex);
    // This path adds no journal entry, so the del_mask bit and the counter are
    // the only record that the row is gone.
    set_tombstone_locked(local_row_id);
  }
  if (m_header.storage_index) m_header.storage_index->invalidate_pruning();
}

void Imcu::rollback_inserted_row(row_id_t local_row_id) {
  std::unique_lock<std::shared_mutex> dml_lock(m_mutation_mutex);
  rollback_inserted_row_locked(local_row_id);
}

int Imcu::delete_row(const Rapid_load_context *context, row_id_t local_row_id, bool *already_tombstoned) {
  if (already_tombstoned) *already_tombstoned = false;
  std::unique_lock<std::shared_mutex> dml_lock(m_mutation_mutex);

  if (local_row_id >= m_header.current_rows.load()) return HA_ERR_KEY_NOT_FOUND;

  Transaction::ID txn_id = context->m_extra_info.m_trxid;
  uint64 scn = context->m_extra_info.m_scn;

  {
    // Already a tombstone: the row is in the state the caller asked for, so
    // this succeeds. delete_rows() has always skipped tombstones; this path
    // returned HA_ERR_RECORD_DELETED, which change propagation reads as a
    // retryable failure -- so a DELETE delivered twice (a replay, or a retry
    // after a partial batch) turned into repeated retries of an operation
    // that had already happened.
    std::shared_lock lock(m_header_mutex);
    if (m_header.del_mask && Utils::Util::bit_array_get(m_header.del_mask.get(), local_row_id)) {
      if (already_tombstoned) *already_tombstoned = true;
      return ShannonBase::SHANNON_SUCCESS;
    }
  }

  // Publication cannot fail: all structures are preallocated/fixed-size for
  // an existing row.  Publish only after the delete operation is durable.
  {
    std::unique_lock lock(m_header_mutex);

    TransactionJournal::Entry entry;
    entry.row_id = local_row_id;
    entry.txn_id = txn_id;
    entry.operation = static_cast<uint8_t>(OPER_TYPE::OPER_DELETE);
    entry.status = (scn > 0) ? TransactionJournal::COMMITTED : TransactionJournal::ACTIVE;
    entry.scn = scn;
    entry.timestamp = std::chrono::system_clock::now();
    m_header.txn_journal->add_entry(std::move(entry));

    set_tombstone_locked(local_row_id);
  }

  increment_version();
  if (m_header.storage_index) m_header.storage_index->invalidate_pruning();

  return ShannonBase::SHANNON_SUCCESS;
}

size_t Imcu::delete_rows(const Rapid_load_context *context, const std::vector<row_id_t> &local_row_ids) {
  if (local_row_ids.empty()) return 0;

  std::unique_lock<std::shared_mutex> dml_lock(m_mutation_mutex);

  Transaction::ID txn_id = context->m_extra_info.m_trxid;
  uint64 scn = context->m_extra_info.m_scn;

  std::vector<row_id_t> candidates;
  {
    std::shared_lock lock(m_header_mutex);
    candidates.reserve(local_row_ids.size());
    for (row_id_t local_row_id : local_row_ids) {
      if (local_row_id >= m_header.current_rows.load()) continue;
      if (m_header.del_mask && Utils::Util::bit_array_get(m_header.del_mask.get(), local_row_id)) continue;
      candidates.push_back(local_row_id);
    }
  }
  if (candidates.empty()) return 0;

  auto committed_rows = std::move(candidates);

  size_t deleted{0};
  {
    std::unique_lock lock(m_header_mutex);
    for (row_id_t local_row_id : committed_rows) {
      // DML is serialized by m_mutation_mutex, so the candidate cannot have
      // changed between validation and publication.
      TransactionJournal::Entry entry;
      entry.row_id = local_row_id;
      entry.txn_id = txn_id;
      entry.operation = static_cast<uint8_t>(OPER_TYPE::OPER_DELETE);
      entry.status = (scn > 0) ? TransactionJournal::EntryStatus::COMMITTED : TransactionJournal::EntryStatus::ACTIVE;
      entry.scn = scn;
      entry.timestamp = std::chrono::system_clock::now();
      m_header.txn_journal->add_entry(std::move(entry));

      set_tombstone_locked(local_row_id);
      ++deleted;
    }
  }

  if (deleted > 0) {
    increment_version();
    if (m_header.storage_index) m_header.storage_index->invalidate_pruning();
  }

  return deleted;
}

int Imcu::update_row(const Rapid_load_context *context, row_id_t local_row_id,
                     const std::unordered_map<uint32, RowBuffer::ColumnValue> &updates) {
  // UPDATE is a multi-column atomic mutation.  Serialize DML at IMCU scope so
  // rollback can only pop versions created by this operation, never a racing
  // writer's version head.
  std::unique_lock<std::shared_mutex> dml_lock(m_mutation_mutex);

  if (local_row_id >= m_header.current_rows.load()) return HA_ERR_KEY_NOT_FOUND;

  {
    std::shared_lock lock(m_header_mutex);
    if (m_header.del_mask && Utils::Util::bit_array_get(m_header.del_mask.get(), local_row_id))
      return HA_ERR_RECORD_DELETED;
  }

  Transaction::ID txn_id = context->m_extra_info.m_trxid;
  uint64 scn = context->m_extra_info.m_scn;

  if (m_header.storage_index) m_header.storage_index->invalidate_pruning();

  struct AppliedColumn {
    uint32 col_idx;
    bool was_null;
  };
  std::vector<AppliedColumn> applied;
  applied.reserve(updates.size());

  auto rollback_applied = [&]() {
    bool rollback_ok{true};
    for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
      auto *cu = get_cu(it->col_idx);
      bool restored_is_null = it->was_null;
      size_t restored_logical_length{0};
      if (!cu || cu->rollback_update(local_row_id, txn_id, &restored_is_null, &restored_logical_length) !=
                     ShannonBase::SHANNON_SUCCESS) {
        rollback_ok = false;
        continue;
      }

      std::unique_lock header_lock(m_header_mutex);
      if (restored_is_null) {
        if (auto *null_mask = ensure_null_mask_locked(it->col_idx)) Utils::Util::bit_array_set(null_mask, local_row_id);
      } else if (it->col_idx < m_header.null_masks.size() && m_header.null_masks[it->col_idx]) {
        Utils::Util::bit_array_reset(m_header.null_masks[it->col_idx].get(), local_row_id);
      }
    }
    if (m_header.storage_index) m_header.storage_index->invalidate_pruning();
    if (!rollback_ok) {
      if (auto *manager = m_owner_table->recovery_manager()) manager->require_recovery();
    }
    return rollback_ok;
  };

  for (const auto &[col_idx, new_value] : updates) {
    auto *cu = get_cu(col_idx);
    if (!cu) continue;

    bool was_null{false};
    {
      std::shared_lock header_lock(m_header_mutex);
      if (col_idx < m_header.null_masks.size() && m_header.null_masks[col_idx])
        was_null = Utils::Util::bit_array_get(m_header.null_masks[col_idx].get(), local_row_id);
    }

    const size_t physical_len = new_value.flags.is_null ? UNIV_SQL_NULL : new_value.length;
    const int update_ret = cu->update(context, local_row_id, new_value.data, physical_len);
    if (update_ret != ShannonBase::SHANNON_SUCCESS) {
      rollback_applied();
      return update_ret;
    }
    applied.push_back({col_idx, was_null});

    std::unique_lock header_lock(m_header_mutex);
    if (new_value.flags.is_null) {
      if (auto *null_mask = ensure_null_mask_locked(col_idx)) Utils::Util::bit_array_set(null_mask, local_row_id);
    } else if (col_idx < m_header.null_masks.size() && m_header.null_masks[col_idx]) {
      Utils::Util::bit_array_reset(m_header.null_masks[col_idx].get(), local_row_id);
    }
  }

  {
    std::unique_lock lock(m_header_mutex);

    TransactionJournal::Entry entry;
    entry.row_id = local_row_id;
    entry.txn_id = txn_id;
    entry.operation = static_cast<uint8_t>(OPER_TYPE::OPER_UPDATE);
    entry.status = (scn > 0) ? TransactionJournal::COMMITTED : TransactionJournal::ACTIVE;
    entry.scn = scn;
    entry.timestamp = std::chrono::system_clock::now();

    for (const auto &[col_idx, value] : updates) entry.modified_columns.set(col_idx);

    m_header.txn_journal->add_entry(std::move(entry));
    m_header.update_count.fetch_add(1);
  }

  increment_version();
  return ShannonBase::SHANNON_SUCCESS;
}

void Imcu::evaluate_predicates_vectorized(Rapid_scan_context *context,
                                          const std::vector<std::unique_ptr<Predicate>> &predicates, row_id_t start_row,
                                          size_t num_rows, bit_array_t &result) {
  result.set();
  bit_array_t predicate_result = result.clone_empty();
  for (const auto &predicate : predicates) {
    const auto *pred = predicate.get();
    if (!pred) continue;

    predicate_result.reset();
    if (pred->is_compound()) {
      evaluate_compound_predicate_vectorized(context, static_cast<const Compound_Predicate *>(pred), start_row,
                                             num_rows, predicate_result);
    } else {
      evaluate_simple_predicate_vectorized(context, static_cast<const Simple_Predicate *>(pred), start_row, num_rows,
                                           predicate_result);
    }
    result.and_with(predicate_result);
    if (result.is_all_false()) break;
  }
}

void Imcu::evaluate_compound_predicate_vectorized(Rapid_scan_context *context, const Compound_Predicate *pred,
                                                  const row_id_t start_row, size_t num_rows, bit_array_t &result) {
  if (!pred || pred->children.empty()) {
    result.reset();
    return;
  }

  switch (pred->m_oper) {
    case PredicateOperator::AND: {
      result.set();
      bit_array_t child_result = result.clone_empty();
      for (const auto &child : pred->children) {
        if (!child) continue;
        child_result.reset();  // clear before each child evaluation
        child->is_compound()
            ? evaluate_compound_predicate_vectorized(context, static_cast<const Compound_Predicate *>(child.get()),
                                                     start_row, num_rows, child_result)
            : evaluate_simple_predicate_vectorized(context, static_cast<const Simple_Predicate *>(child.get()),
                                                   start_row, num_rows, child_result);
        result.and_with(child_result);
      }
    } break;
    case PredicateOperator::OR: {
      result.reset();
      bit_array_t child_result = result.clone_empty();
      for (const auto &child : pred->children) {
        if (!child) continue;
        child_result.reset();
        child->is_compound()
            ? evaluate_compound_predicate_vectorized(context, static_cast<const Compound_Predicate *>(child.get()),
                                                     start_row, num_rows, child_result)
            : evaluate_simple_predicate_vectorized(context, static_cast<const Simple_Predicate *>(child.get()),
                                                   start_row, num_rows, child_result);
        result.or_with(child_result);
      }
    } break;
    case PredicateOperator::NOT: {
      // evaluate_predicates_vectorized; NOT has exactly one operand.
      if (pred->children.size() != 1) {
        DBUG_PRINT("imcu_scan", ("NOT predicate has %zu children (expected 1)", pred->children.size()));
        result.reset();
        break;
      }
      const auto &only_child = pred->children[0];
      if (!only_child) {
        result.reset();
        break;
      }
      // SQL three-valued logic: NOT UNKNOWN == UNKNOWN, so a bit inversion of
      // the child's TRUE-only mask is wrong.  Evaluate per row instead.
      for (size_t i = 0; i < num_rows; ++i) {
        const TruthValue tv = evaluate_predicate_truth_at_row(context, only_child.get(), start_row + i);
        // WHERE keeps only TRUE rows.  For NOT(child), that means the child
        // itself must be FALSE; TRUE becomes FALSE and UNKNOWN stays UNKNOWN.
        (tv == TruthValue::FALSE_VALUE) ? Utils::Util::bit_array_set(&result, i)
                                        : Utils::Util::bit_array_reset(&result, i);
      }
    } break;
    default:
      result.reset();
      break;
  }
}

TruthValue Imcu::evaluate_predicate_truth_at_row(Rapid_scan_context *context, const Predicate *pred,
                                                 row_id_t local_row_id) const {
  if (!pred) return TruthValue::FALSE_VALUE;

  if (!pred->is_compound()) {
    const auto *simple = static_cast<const Simple_Predicate *>(pred);
    const uint32 col_id = simple->column_id;
    const CU *cu = get_cu(col_id);
    // A column this scan cannot read (no CU) must not prune the row: FALSE here
    // becomes TRUE under NOT(pred).
    if (!cu) return TruthValue::UNKNOWN;

    simple->field_meta.store(cu->field(), std::memory_order_release);
    simple->low_order.store(m_owner_table->meta().db_low_byte_first, std::memory_order_release);
    simple->column_type.store(cu->type(), std::memory_order_release);

    const bool current_is_null = col_id < m_header.null_masks.size() && m_header.null_masks[col_id] &&
                                 Utils::Util::bit_array_get(m_header.null_masks[col_id].get(), local_row_id);

    // get_visible_cell() resets the cell, and nothing below outlives this
    // frame, so the context's single cell serves every row.
    VisibleCell &cell = context->probe_cell;
    if (!cu->get_visible_cell(local_row_id, current_is_null, context->m_extra_info.m_trxid, context->m_extra_info.m_scn,
                              context->m_trx, context->m_table_name.c_str(), cell)) {
      // Unresolvable version: UNKNOWN keeps the row for the residual filter
      // instead of reporting a FALSE that NOT() would invert.
      return TruthValue::UNKNOWN;
    }

    if (cell.is_null) {
      const uchar *null_value = nullptr;
      return simple->evaluate(null_value);
    }
    if (cell.slot == nullptr) return TruthValue::UNKNOWN;

    auto dict = cu->dictionary();
    if (dict && (cu->real_type() == MYSQL_TYPE_ENUM || cu->real_type() == MYSQL_TYPE_SET)) dict = nullptr;

    if (dict) {
      if (simple->has_mysql_like()) RAPID_COUNT(query_like_scalar_rows_total, 1);
      uint32 str_id{0};
      std::memcpy(&str_id, cell.slot, sizeof(str_id));
      std::string_view str_val = dict->get_view(str_id);
      SHANNON_THREAD_LOCAL std::string str_storage;
      if (str_val.data() == nullptr) {  // compressed entry: nothing to borrow
        str_storage = dict->get(str_id);
        str_val = str_storage;
      }
      return simple->evaluate(reinterpret_cast<const uchar *>(str_val.data()), str_val.size());
    }

    if (cu->has_varlen_pool()) {
      VarlenDataPool::VarlenReference ref{};
      std::memcpy(&ref, cell.slot, std::min(sizeof(ref), cu->get_normalized_length()));
      if (ref.length == 0) {
        static const uchar kEmpty = 0;
        return simple->evaluate(&kEmpty, 0);
      }
      if (ref.is_inline()) {
        if (cu->get_normalized_length() <= sizeof(ref)) return TruthValue::UNKNOWN;
        const uchar *inline_data = cell.slot + sizeof(ref);
        return simple->evaluate(inline_data, std::min<size_t>(ref.length, cell.logical_length));
      }

      auto data_guard = cu->resolve_data(ref);
      const uchar *value = data_guard.get();
      if (value == nullptr) return TruthValue::UNKNOWN;
      return simple->evaluate(value, cell.logical_length);
    }

    return simple->evaluate(cell.slot);
  }

  const auto *compound = static_cast<const Compound_Predicate *>(pred);
  switch (compound->m_oper) {
    case PredicateOperator::AND: {
      TruthValue result = TruthValue::TRUE_VALUE;
      for (const auto &child : compound->children) {
        const TruthValue c = evaluate_predicate_truth_at_row(context, child.get(), local_row_id);
        if (c == TruthValue::FALSE_VALUE) return TruthValue::FALSE_VALUE;
        if (c == TruthValue::UNKNOWN) result = TruthValue::UNKNOWN;
      }
      return result;
    }
    case PredicateOperator::OR: {
      TruthValue result = TruthValue::FALSE_VALUE;
      for (const auto &child : compound->children) {
        const TruthValue c = evaluate_predicate_truth_at_row(context, child.get(), local_row_id);
        if (c == TruthValue::TRUE_VALUE) return TruthValue::TRUE_VALUE;
        if (c == TruthValue::UNKNOWN) result = TruthValue::UNKNOWN;
      }
      return result;
    }
    case PredicateOperator::NOT: {
      if (compound->children.empty()) return TruthValue::FALSE_VALUE;
      const TruthValue c = evaluate_predicate_truth_at_row(context, compound->children[0].get(), local_row_id);
      switch (c) {
        case TruthValue::TRUE_VALUE:
          return TruthValue::FALSE_VALUE;
        case TruthValue::FALSE_VALUE:
          return TruthValue::TRUE_VALUE;
        case TruthValue::UNKNOWN:
        default:
          return TruthValue::UNKNOWN;
      }
    }
    default:
      return TruthValue::FALSE_VALUE;
  }
}

void Imcu::evaluate_simple_predicate_vectorized(Rapid_scan_context *context, const Simple_Predicate *pred,
                                                row_id_t start_row, size_t num_rows, bit_array_t &result) {
  const uint32 col_id = pred->column_id;
  const CU *cu = get_cu(col_id);
  if (!cu) {
    result.reset();  // no column unit → all rows fail
    return;
  }

  pred->field_meta.store(cu->field(), std::memory_order_release);
  pred->low_order.store(m_owner_table->meta().db_low_byte_first, std::memory_order_release);
  pred->column_type.store(cu->type(), std::memory_order_release);

  // A batch can use the direct/SIMD current-slot path only when none of the
  // referenced rows has a column before-image.  Otherwise evaluate through the
  // snapshot-aware resolver so UPDATE visibility matches InnoDB ReadView.
  if (cu->has_version_in_range(start_row, num_rows)) {
    for (size_t i = 0; i < num_rows; ++i) {
      const TruthValue tv = evaluate_predicate_truth_at_row(context, pred, start_row + i);
      (tv == TruthValue::TRUE_VALUE) ? Utils::Util::bit_array_set(&result, i)
                                     : Utils::Util::bit_array_reset(&result, i);
    }
    return;
  }

  // A packed column has no per-row slot address for the batch pointer list
  // below. A comparison with an integer bound is exactly one inclusive range, so
  // the codes can be matched a word at a time; anything else (NE, IN, LIKE, a
  // fractional bound) still needs the per-row decode.
  if (cu->is_bitpacked()) {
    const Field *fld = cu->field();
    const int64_t domain_min = cu->bitpack_bias();
    const int64_t domain_max = cu->bitpack_max_value();
    // The codes are signed (pack() derives the bias from sign-extended slots),
    // so an unsigned column crossing 2^63 would compare the wrong way.
    const bool signed_codes = fld != nullptr && !(fld->is_flag_set(UNSIGNED_FLAG) && domain_min < 0);

    if (signed_codes) {
      const auto range = pred->integer_range(domain_min, domain_max);
      if (range && cu->match_value_range(start_row, num_rows, range->first, range->second, result)) {
        // NULL cells keep no code, so a stale code could otherwise match.
        if (col_id < m_header.null_masks.size() && m_header.null_masks[col_id]) {
          const bit_array_t *null_mask = m_header.null_masks[col_id].get();
          for (size_t i = 0; i < num_rows; ++i) {
            if (Utils::Util::bit_array_get_fast(null_mask->data, start_row + i))
              Utils::Util::bit_array_reset(&result, i);
          }
        }
        RAPID_COUNT(query_bitpacked_predicate_rows_total, num_rows);
        return;
      }
    }

    for (size_t i = 0; i < num_rows; ++i) {
      const TruthValue tv = evaluate_predicate_truth_at_row(context, pred, start_row + i);
      (tv == TruthValue::TRUE_VALUE) ? Utils::Util::bit_array_set(&result, i)
                                     : Utils::Util::bit_array_reset(&result, i);
    }
    return;
  }

  if (cu->has_varlen_pool()) {
    for (size_t i = 0; i < num_rows; ++i) {
      const row_id_t local_row_id = start_row + i;
      const bool is_null = col_id < m_header.null_masks.size() && m_header.null_masks[col_id] &&
                           Utils::Util::bit_array_get(m_header.null_masks[col_id].get(), local_row_id);
      if (is_null) {
        const uchar *null_value = nullptr;
        (pred->evaluate(null_value) == TruthValue::TRUE_VALUE) ? Utils::Util::bit_array_set(&result, i)
                                                               : Utils::Util::bit_array_reset(&result, i);
        continue;
      }

      size_t value_len{0};
      auto data_guard = cu->resolve_data(local_row_id, value_len);
      const uchar *value = data_guard.get();
      const TruthValue tv = pred->evaluate(value, value_len);
      (tv == TruthValue::TRUE_VALUE) ? Utils::Util::bit_array_set(&result, i)
                                     : Utils::Util::bit_array_reset(&result, i);
    }
    return;
  }

  auto dict = cu->dictionary();
  if (dict && (cu->real_type() == MYSQL_TYPE_ENUM || cu->real_type() == MYSQL_TYPE_SET)) dict = nullptr;
  if (dict) {
    const auto mask = pred->dictionary_mask(cu->shared_dictionary());
    size_t masked_rows{0}, scalar_rows{0};
    for (size_t i = 0; i < num_rows; ++i) {
      const row_id_t local_row_id = start_row + i;
      const bool is_null = col_id < m_header.null_masks.size() && m_header.null_masks[col_id] &&
                           Utils::Util::bit_array_get(m_header.null_masks[col_id].get(), local_row_id);
      if (is_null) {
        const uchar *null_value = nullptr;
        const TruthValue tv = pred->evaluate(null_value);
        (tv == TruthValue::TRUE_VALUE) ? Utils::Util::bit_array_set(&result, i)
                                       : Utils::Util::bit_array_reset(&result, i);
        continue;
      }

      auto data_guard = cu->resolve_data(local_row_id);
      if (!data_guard.get()) {
        Utils::Util::bit_array_reset(&result, i);
        continue;
      }
      uint32 str_id{0};
      std::memcpy(&str_id, data_guard.get(), sizeof(str_id));
      if (mask && str_id < mask->size()) {
        ++masked_rows;
        (*mask)[str_id] ? Utils::Util::bit_array_set(&result, i) : Utils::Util::bit_array_reset(&result, i);
        continue;
      }
      ++scalar_rows;
      std::string_view decoded = dict->get_view(str_id);
      SHANNON_THREAD_LOCAL std::string decode_buf;
      if (decoded.data() == nullptr) {  // compressed entry: nothing to borrow
        decode_buf = dict->get(str_id);
        decoded = decode_buf;
      }
      const uchar *value = reinterpret_cast<const uchar *>(decoded.data());
      const TruthValue tv = pred->evaluate(value, decoded.size());
      (tv == TruthValue::TRUE_VALUE) ? Utils::Util::bit_array_set(&result, i)
                                     : Utils::Util::bit_array_reset(&result, i);
    }
    if (pred->has_mysql_like()) {
      RAPID_COUNT(query_like_mask_rows_total, masked_rows);
      RAPID_COUNT(query_like_scalar_rows_total, scalar_rows);
    } else {
      RAPID_COUNT(query_dictionary_predicate_rows_total, masked_rows);
    }
    return;
  }

  // Fixed-width values live at contiguous, CU-owned addresses (base + row*width),
  // so the batch pointer list is pure arithmetic -- no per-row resolve_data()
  // guard construction, and no null-mask probe at all when the column is NOT NULL.
  bit_array_t *null_mask = (col_id < m_header.null_masks.size() && m_header.null_masks[col_id])
                               ? m_header.null_masks[col_id].get()
                               : nullptr;
  const size_t width = cu->get_normalized_length();
  const uchar *const base = (start_row + num_rows <= m_header.capacity) ? cu->get_data_address(start_row) : nullptr;

  std::vector<const uchar *> values(num_rows);
  if (base && !null_mask) {
    for (size_t i = 0; i < num_rows; ++i) values[i] = base + i * width;
  } else if (base) {
    for (size_t i = 0; i < num_rows; ++i)
      values[i] = Utils::Util::bit_array_get_fast(null_mask->data, start_row + i) ? nullptr : base + i * width;
  } else {
    // Range straddles capacity (should not happen for a well-formed scan) --
    // fall back to the per-row resolver, which bounds-checks each id.
    for (size_t i = 0; i < num_rows; ++i) {
      const row_id_t local_row_id = start_row + i;
      const bool is_null = null_mask && Utils::Util::bit_array_get(null_mask, local_row_id);
      auto data_ptr = is_null ? VarlenDataPool::VarlenReadGuard{} : cu->resolve_data(local_row_id);
      values[i] = data_ptr.get();
    }
  }
  const_cast<Simple_Predicate *>(pred)->evaluate(values, num_rows, result);
}

bool Imcu::is_row_visible(Rapid_scan_context *context, row_id_t local_row_id, Transaction::ID reader_txn_id,
                          uint64 reader_scn) const {
  ut_a(context);
  context->m_extra_info.m_trxid = reader_txn_id;
  context->m_extra_info.m_scn = reader_scn;

  const size_t num_rows = get_row_count();
  if (local_row_id >= num_rows) return false;

  {
    bit_array_t visibility_mask(1);
    check_visibility_batch(context, local_row_id, 1, visibility_mask);
    if (!Utils::Util::bit_array_get(&visibility_mask, 0))
      return false;  // row is invisible (uncommitted insert, or committed delete)
  }

  return true;
}

::ReadView *Imcu::chunk_gate_view(Transaction *reader_trx) const {
  // An uncommitted delta is decided per row, and a reader without a ReadView has
  // no creator horizon at all: neither case can be judged per chunk.
  if (m_header.txn_journal == nullptr || reader_trx == nullptr) return nullptr;
  if (!m_header.txn_journal->is_all_committed()) return nullptr;
  if (!reader_trx->has_snapshot()) return nullptr;

  return reader_trx->get_snapshot();
}

void Imcu::set_base_visibility_locked(row_id_t start_row, size_t count, bit_array_t &visibility_mask) const {
  // delete_count == 0 is proof that no del_mask bit is set, which collapses the
  // range into a single memset. It is read under m_header_mutex because
  // set_tombstone_locked() sets the bit *before* it bumps the counter.
  if (m_header.delete_count.load(std::memory_order_acquire) == 0) {
    visibility_mask.set();
    return;
  }

  auto *tombstones = m_header.del_mask.get();
  if (tombstones == nullptr) {
    visibility_mask.set();
    return;
  }

  for (size_t i = 0; i < count; ++i) {
    Utils::Util::bit_array_get(tombstones, static_cast<row_id_t>(start_row + i))
        ? Utils::Util::bit_array_reset(&visibility_mask, i)
        : Utils::Util::bit_array_set(&visibility_mask, i);
  }
}

void Imcu::check_visibility_batch(Rapid_scan_context *context, row_id_t start_row, size_t count,
                                  bit_array_t &visibility_mask) const {
  // Contiguous-range form of check_visibility_for_rows.  Kept separate so a
  // full scan does not allocate and fill a row-id vector for every chunk it
  // walks; the visibility rule itself is still is_row_visible().

  // Base-image fast path: when no journal entry can hide a row from this
  // reader's snapshot, the stored slot values are what it must see and
  // del_mask decides the rest. Without it a single versioned row -- or a
  // tombstone left by GC as the chain floor -- forces a journal walk for all
  // rows of the IMCU, on every scan, for the life of the table.
  std::shared_lock lock(m_header_mutex);
  if (journal_ignorable_for(context->m_trx)) {
    set_base_visibility_locked(start_row, count, visibility_mask);
    RAPID_COUNT(query_visibility_base_image_rows_total, count);
    return;
  }

  // The journal holds a delta this reader may not be able to see, but it is
  // only a delta somewhere: a chunk whose newest writer the ReadView already
  // sees still comes straight out of the base image.
  ::ReadView *view = chunk_gate_view(context->m_trx);
  if (view != nullptr) {
    bit_array_t *tombstones = m_header.del_mask.get();
    const bool any_tombstones = tombstones != nullptr && m_header.delete_count.load(std::memory_order_acquire) != 0;
    size_t base_rows{0}, probed_rows{0}, i{0};
    while (i < count) {
      const row_id_t row_id = static_cast<row_id_t>(start_row + i);
      const size_t chunk_end = (static_cast<size_t>(row_id) / SHANNON_BATCH_NUM + 1) * SHANNON_BATCH_NUM;
      const size_t span = std::min<size_t>(count - i, chunk_end - static_cast<size_t>(row_id));

      const uint64_t newest_writer = m_header.txn_journal->chunk_max_writer(row_id);
      if (newest_writer == 0 || view->sees(static_cast<trx_id_t>(newest_writer))) {
        // Nothing in this chunk can be hidden by a delta; the tombstone bitmap
        // still can. delete_count == 0 proves it holds no bit at all.
        for (size_t bit = 0; bit < span; ++bit) {
          const row_id_t current = static_cast<row_id_t>(row_id + bit);
          const bool visible = !any_tombstones || !Utils::Util::bit_array_get(tombstones, current);
          visible ? Utils::Util::bit_array_set(&visibility_mask, i + bit)
                  : Utils::Util::bit_array_reset(&visibility_mask, i + bit);
        }
        base_rows += span;
      } else {
        for (size_t bit = 0; bit < span; ++bit) {
          const row_id_t current = static_cast<row_id_t>(row_id + bit);
          const bool physical_visible = tombstones == nullptr || !Utils::Util::bit_array_get(tombstones, current);
          const bool visible =
              m_header.txn_journal->is_row_visible(current, context->m_extra_info.m_trxid, context->m_extra_info.m_scn,
                                                   physical_visible, context->m_trx, context->m_table_name.c_str());
          visible ? Utils::Util::bit_array_set(&visibility_mask, i + bit)
                  : Utils::Util::bit_array_reset(&visibility_mask, i + bit);
        }
        probed_rows += span;
      }
      i += span;
    }
    RAPID_COUNT(query_visibility_base_image_rows_total, base_rows);
    RAPID_COUNT(query_visibility_per_row_rows_total, probed_rows);
    return;
  }

  RAPID_COUNT(query_visibility_per_row_rows_total, count);
  auto *tombstones = m_header.del_mask.get();
  for (size_t i = 0; i < count; ++i) {
    const row_id_t row_id = static_cast<row_id_t>(start_row + i);
    const bool physical_visible = tombstones == nullptr || !Utils::Util::bit_array_get(tombstones, row_id);
    const bool visible =
        m_header.txn_journal->is_row_visible(row_id, context->m_extra_info.m_trxid, context->m_extra_info.m_scn,
                                             physical_visible, context->m_trx, context->m_table_name.c_str());
    visible ? Utils::Util::bit_array_set(&visibility_mask, i) : Utils::Util::bit_array_reset(&visibility_mask, i);
  }
}

void Imcu::check_visibility_for_rows(Rapid_scan_context *context, const std::vector<row_id_t> &row_ids,
                                     bit_array_t &visibility_mask) const {
  std::shared_lock lock(m_header_mutex);
  // Same base-image fast path as the contiguous form. "All entries committed"
  // alone would be wrong here -- an older RR snapshot can still need a version
  // committed after its ReadView -- so the gate also requires every entry
  // writer to sit below the reader's ReadView low-water mark.
  if (journal_ignorable_for(context->m_trx)) {
    auto *tombstones = m_header.del_mask.get();
    if (tombstones == nullptr) {
      visibility_mask.set();
      RAPID_COUNT(query_visibility_base_image_rows_total, row_ids.size());
      return;
    }
    for (size_t i = 0; i < row_ids.size(); ++i) {
      Utils::Util::bit_array_get(tombstones, row_ids[i]) ? Utils::Util::bit_array_reset(&visibility_mask, i)
                                                         : Utils::Util::bit_array_set(&visibility_mask, i);
    }
    RAPID_COUNT(query_visibility_base_image_rows_total, row_ids.size());
    return;
  }

  // Same per-chunk rule as the contiguous form: a gathered row whose chunk
  // holds nothing newer than this snapshot is served from the base image.
  ::ReadView *view = chunk_gate_view(context->m_trx);
  if (view != nullptr) {
    auto *tombstones = m_header.del_mask.get();
    for (size_t i = 0; i < row_ids.size(); ++i) {
      const uint64_t newest_writer = m_header.txn_journal->chunk_max_writer(row_ids[i]);
      if (newest_writer == 0 || view->sees(static_cast<trx_id_t>(newest_writer))) {
        (tombstones != nullptr && Utils::Util::bit_array_get(tombstones, row_ids[i]))
            ? Utils::Util::bit_array_reset(&visibility_mask, i)
            : Utils::Util::bit_array_set(&visibility_mask, i);
        continue;
      }
      const bool physical_visible = tombstones == nullptr || !Utils::Util::bit_array_get(tombstones, row_ids[i]);
      const bool visible =
          m_header.txn_journal->is_row_visible(row_ids[i], context->m_extra_info.m_trxid, context->m_extra_info.m_scn,
                                               physical_visible, context->m_trx, context->m_table_name.c_str());
      visible ? Utils::Util::bit_array_set(&visibility_mask, i) : Utils::Util::bit_array_reset(&visibility_mask, i);
    }
    return;
  }

  {
    auto *tombstones = m_header.del_mask.get();
    for (size_t i = 0; i < row_ids.size(); ++i) {
      const row_id_t row_id = row_ids[i];
      const bool physical_visible = tombstones == nullptr || !Utils::Util::bit_array_get(tombstones, row_id);
      const bool visible =
          m_header.txn_journal->is_row_visible(row_id, context->m_extra_info.m_trxid, context->m_extra_info.m_scn,
                                               physical_visible, context->m_trx, context->m_table_name.c_str());
      visible ? Utils::Util::bit_array_set(&visibility_mask, i) : Utils::Util::bit_array_reset(&visibility_mask, i);
    }
  }
  RAPID_COUNT(query_visibility_per_row_rows_total, row_ids.size());
}

void Imcu::evaluate_predicates_for_rows(Rapid_scan_context *context,
                                        const std::vector<std::unique_ptr<Predicate>> &predicates,
                                        const std::vector<row_id_t> &row_ids, bit_array_t &result) {
  // A scan over consecutive rows is one interval, so evaluate it in a single
  // call: a bit-packed column then matches its range on whole words instead of
  // rebuilding a one-row mask per row.
  bool contiguous = result.rows >= row_ids.size();
  for (size_t i = 1; i < row_ids.size() && contiguous; ++i) contiguous = row_ids[i] == row_ids[i - 1] + 1;
  if (contiguous && !row_ids.empty()) {
    evaluate_predicates_vectorized(context, predicates, row_ids.front(), row_ids.size(), result);
    return;
  }

  for (size_t i = 0; i < row_ids.size(); ++i) {
    bit_array_t row_result(1);
    evaluate_predicates_vectorized(context, predicates, row_ids[i], 1, row_result);
    if (Utils::Util::bit_array_get(&row_result, 0))
      Utils::Util::bit_array_set(&result, i);
    else
      Utils::Util::bit_array_reset(&result, i);
  }
}

bool Imcu::read_row(Rapid_scan_context *context, row_id_t local_row_id, const std::vector<uint32> &col_indices,
                    RowBuffer &output) {
  std::shared_lock mutation_lock(m_mutation_mutex);
  const size_t num_rows = get_row_count();
  if (local_row_id >= num_rows) return false;

  {
    bit_array_t visibility_mask(1);
    check_visibility_batch(context, local_row_id, 1, visibility_mask);
    if (!Utils::Util::bit_array_get(&visibility_mask, 0)) return false;
  }

  output.set_row_id(m_header.start_row + local_row_id);
  for (uint32 col_idx : col_indices) {
    auto *cu = get_cu(col_idx);
    if (!cu) {
      output.set_column_null(col_idx);
      continue;
    }

    const bool current_is_null = col_idx < m_header.null_masks.size() && m_header.null_masks[col_idx] &&
                                 Utils::Util::bit_array_get(m_header.null_masks[col_idx].get(), local_row_id);

    // Every branch below either copies out of the cell or points at CU-owned
    // memory, so one cell can serve the whole column loop.
    VisibleCell &cell = context->probe_cell;
    if (!cu->get_visible_cell(local_row_id, current_is_null, context->m_extra_info.m_trxid, context->m_extra_info.m_scn,
                              context->m_trx, context->m_table_name.c_str(), cell) ||
        cell.is_null || cell.slot == nullptr) {
      output.set_column_null(col_idx);
      continue;
    }

    auto *dict = cu->dictionary();
    if (dict && cu->real_type() != MYSQL_TYPE_ENUM && cu->real_type() != MYSQL_TYPE_SET) {
      uint32 dict_id{0};
      std::memcpy(&dict_id, cell.slot, sizeof(dict_id));
      std::string_view decoded = dict->get_view(dict_id);
      SHANNON_THREAD_LOCAL std::string decode_buf;
      if (decoded.data() == nullptr) {  // compressed entry: nothing to borrow
        decode_buf = dict->get(dict_id);
        decoded = decode_buf;
      }
      output.set_column_copy(col_idx, reinterpret_cast<const uchar *>(decoded.data()), decoded.size(), cu->type());
      continue;
    }

    if (cu->has_varlen_pool()) {
      VarlenDataPool::VarlenReference ref{};
      std::memcpy(&ref, cell.slot, std::min(sizeof(ref), cu->get_normalized_length()));

      if (ref.length == 0) {
        static const uchar kEmpty = 0;
        output.set_column_copy(col_idx, &kEmpty, 0, cu->type());
        continue;
      }

      if (ref.is_inline()) {
        if (cu->get_normalized_length() <= sizeof(ref)) {
          output.set_column_null(col_idx);
          continue;
        }
        const uchar *inline_data = cell.slot + sizeof(ref);
        output.set_column_copy(col_idx, inline_data, cell.logical_length, cu->type());
        continue;
      }

      auto data_guard = cu->resolve_data(ref);
      const uchar *data_ptr = data_guard.get();
      if (!data_ptr) {
        output.set_column_null(col_idx);
        continue;
      }
      output.set_column_copy(col_idx, data_ptr, cell.logical_length, cu->type());
      continue;
    }

    // Historical fixed-width slots are owned by `cell` and cannot be exposed
    // zero-copy beyond this iteration. Current slots remain CU-owned.
    if (!cell.owned_slot.empty()) {
      output.set_column_copy(col_idx, cell.slot, cell.logical_length, cu->type());
    } else {
      output.set_column_zero_copy(col_idx, cell.slot, cell.logical_length, cu->type());
    }
  }
  return true;
}

void Imcu::update_storage_index() {
  if (!m_header.storage_index) return;

  std::unique_lock<std::shared_mutex> dml_lock(m_mutation_mutex);

  // The frontier, not current_rows: allocate_row_id() bumps current_rows
  // before the row's cells are written, and a rolled-back insert leaves that
  // slot reserved but never written. Walking up to current_rows reads those
  // slots -- uninitialized dictionary ids and varlen references -- and folds
  // them into the zone map. clear_dirty() below then re-arms pruning on it.
  const size_t num_rows = get_row_count();

  // The first pass after a load is the last point where every value of a column
  // is known, so bit-pack the columns that opted in here. pack() is idempotent
  // and takes each CU's data lock; it runs before the header lock below so the
  // two orders can never invert.
  for (auto &[col_idx, cu] : m_column_units) {
    (void)col_idx;
    if (cu) cu->pack(num_rows);
  }

  std::unique_lock lock(m_header_mutex);

  // Hold pruning off for the whole rebuild. reset_stats() blanks min/max, and
  // a reader that reached the index in between would prune on [DBL_MAX,
  // lowest] and skip an IMCU that still holds rows. Readers under the mutation
  // lock cannot get there, but the ones that only consult the index (cost
  // estimation) can.
  m_header.storage_index->invalidate_pruning();
  m_header.storage_index->reset_stats();
  if (num_rows == 0) {
    m_header.storage_index->clear_dirty();
    m_header.last_modified = std::chrono::system_clock::now();
    return;
  }

  for (auto &[col_idx, cu] : m_column_units) {
    if (!cu) continue;

    Field *source_field = cu->get_source_field();
    if (!source_field) continue;
    enum_field_types field_type = cu->type();
    bool is_numeric = is_numeric_type(field_type) || is_temporal_type(field_type) ||
                      (cu->real_type() == MYSQL_TYPE_ENUM || cu->real_type() == MYSQL_TYPE_SET);

    for (size_t row_idx = 0; row_idx < num_rows; row_idx++) {
      // Deleted rows are folded in, not skipped.  A tombstone is only invisible
      // to readers whose snapshot is newer than the DELETE: an uncommitted
      // DELETE, or one a longer-running reader must not see, still has to be
      // returned by a scan. Rebuilding min/max/has_null from the survivors alone
      // narrowed the zone map around rows that were still live for somebody, and
      // clear_dirty() below then re-armed pruning on it -- can_skip_imcu() runs
      // ahead of any visibility check, so the whole IMCU disappeared from the
      // result.
      //
      // Including them can only widen [min,max] and only set has_null, which is
      // the safe direction: pruning is allowed to skip less, never more.
      if (m_header.null_masks[col_idx] && Utils::Util::bit_array_get(m_header.null_masks[col_idx].get(), row_idx)) {
        m_header.storage_index->update_null(col_idx);
        continue;
      }

      // A packed cell has no slot image to resolve: decode the code instead.
      // BITPACK only applies to fixed-width integers, so the string branches
      // below are unreachable for it.
      if (cu->is_bitpacked()) {
        std::array<uchar, 16> slot{};
        const size_t width = cu->get_normalized_length();
        if (width > slot.size() || !cu->decode_packed_slot(row_idx, slot.data())) continue;
        if (is_numeric) {
          m_header.storage_index->update(
              col_idx, Utils::Util::get_field_numeric<double>(source_field, slot.data(), nullptr,
                                                              m_owner_table->meta().db_low_byte_first));
        }
        continue;
      }

      size_t data_len{0};
      auto data_guard = cu->resolve_data(row_idx, data_len);
      const uchar *data = data_guard.get();
      if (!data) continue;

      if (is_numeric) {
        double numeric_val = Utils::Util::get_field_numeric<double>(source_field, data, nullptr,
                                                                    m_owner_table->meta().db_low_byte_first);
        m_header.storage_index->update(col_idx, numeric_val);
        continue;
      }

      switch (field_type) {
        case MYSQL_TYPE_VARCHAR:
        case MYSQL_TYPE_VAR_STRING:
        case MYSQL_TYPE_STRING: {
          auto *dict = cu->dictionary();
          if (dict && cu->real_type() != MYSQL_TYPE_ENUM && cu->real_type() != MYSQL_TYPE_SET) {
            uint32 dict_id{0};
            std::memcpy(&dict_id, data, sizeof(dict_id));
            m_header.storage_index->update_string_stats(col_idx, dict->get(dict_id));
          } else {
            const size_t str_len = data_len;
            m_header.storage_index->update_string_stats(col_idx,
                                                        std::string(reinterpret_cast<const char *>(data), str_len));
          }
        } break;
        case MYSQL_TYPE_BLOB:
        case MYSQL_TYPE_TINY_BLOB:
        case MYSQL_TYPE_MEDIUM_BLOB:
        case MYSQL_TYPE_LONG_BLOB: {
          // resolve_data() already points at the logical BLOB payload.  Do not
          // reinterpret payload bytes as a packed Field_blob header/pointer.
          const size_t blob_len = data_len;
          m_header.storage_index->update_string_stats(
              col_idx, std::string(reinterpret_cast<const char *>(data), std::min(blob_len, size_t(256))));
        } break;
        default:
          break;
      }
    }
  }

  // The loop above only saw current slot values. An UPDATE's old value lives
  // solely in the column's version chain, so while any chain is non-empty a
  // snapshot reader can still be owed a value outside the rebuilt [min,max] (or
  // a NULL that is no longer in the null mask). clear_dirty() re-arms pruning, and
  // can_skip_imcu() runs ahead of any visibility check -- so leave pruning
  // invalidated until garbage_collect() has purged the history and the next
  // rebuild runs. Skipping less is always safe.
  bool has_history{false};
  for (auto &[col_idx, cu] : m_column_units) {
    (void)col_idx;
    if (cu && cu->has_version_in_range(0, num_rows)) {
      has_history = true;
      break;
    }
  }
  if (!has_history) m_header.storage_index->clear_dirty();
  m_header.last_modified = std::chrono::system_clock::now();
}

void Imcu::commit_transaction(Transaction::ID txn_id, uint64_t commit_scn) {
  if (m_header.txn_journal && !m_header.txn_journal->has_transaction(txn_id)) return;

  std::unique_lock<std::shared_mutex> dml_lock(m_mutation_mutex);

  // Finalize column before-images first. Publishing the row journal afterwards
  // prevents a new reader from seeing a committed UPDATE row while its value
  // version still looks ACTIVE.
  for (auto &[col_idx, cu] : m_column_units) {
    (void)col_idx;
    if (cu) cu->commit_transaction(txn_id, commit_scn);
  }

  if (m_header.txn_journal) m_header.txn_journal->commit_transaction(txn_id, commit_scn);
}

bool Imcu::rollback_transaction(Transaction::ID txn_id) {
  if (m_header.txn_journal && !m_header.txn_journal->has_transaction(txn_id)) return true;

  std::unique_lock<std::shared_mutex> dml_lock(m_mutation_mutex);
  bool ok{true}, restored_any{false};

  for (auto &[col_idx, cu] : m_column_units) {
    if (!cu) continue;

    std::vector<CU::RollbackCell> restored;
    if (!cu->rollback_transaction(txn_id, restored)) ok = false;

    if (!restored.empty()) {
      restored_any = true;
      std::unique_lock header_lock(m_header_mutex);
      for (const auto &cell : restored) {
        if (cell.is_null) {
          if (auto *null_mask = ensure_null_mask_locked(col_idx)) Utils::Util::bit_array_set(null_mask, cell.row_id);
        } else if (col_idx < m_header.null_masks.size() && m_header.null_masks[col_idx]) {
          Utils::Util::bit_array_reset(m_header.null_masks[col_idx].get(), cell.row_id);
        }
      }
    }
  }

  // INSERT/DELETE physical state is reconciled only after UPDATE slots have
  // been restored, so every externally observable intermediate state is at
  // least as old as the aborting transaction.
  size_t tombstones_created{0};
  if (m_header.txn_journal) {
    // An aborted DELETE clears a bit, so an existing bitmap must always reach
    // the journal; only an aborted INSERT needs one allocated for it.
    bit_array_t *tombstones = nullptr;
    {
      std::shared_lock header_lock(m_header_mutex);
      tombstones = m_header.del_mask.get();
    }
    if (tombstones == nullptr && m_header.txn_journal->has_insert_entries(txn_id)) {
      std::unique_lock header_lock(m_header_mutex);
      tombstones = ensure_del_mask_locked();
    }
    tombstones_created = m_header.txn_journal->abort_transaction(txn_id, tombstones);
    // Aborted INSERTs leave a tombstone behind, which is exactly what an
    // is_fully_visible() fast path would otherwise mistake for "no deletions".
    // Aborted DELETEs only clear bits, and the counter is intentionally
    // monotonic, so nothing is rolled back here.
    if (tombstones_created > 0) {
      std::unique_lock header_lock(m_header_mutex);
      add_tombstones_locked(tombstones_created);
    }
#ifndef NDEBUG
    {
      std::shared_lock header_lock(m_header_mutex);
      assert_tombstone_counter_consistent();
    }
#endif
  }

  // New tombstones hide rows, so this IMCU is no longer in the state its
  // storage index was published for -- same reason delete_row() invalidates.
  if (restored_any || tombstones_created > 0) {
    if (m_header.storage_index) m_header.storage_index->invalidate_pruning();
    increment_version();
  }
  return ok;
}

size_t Imcu::garbage_collect(uint64 min_active_scn, uint64_t source_trx_limit) {
  const auto start = std::chrono::steady_clock::now();
  auto &cfg = shannon_rpd_engine_cfg;
  ulonglong min_versions, batch_size;
  double ratio_threshold;
  {
    std::lock_guard<std::mutex> lock(cfg.gc_mutex);
    min_versions = cfg.gc_min_version;
    batch_size = cfg.gc_batch_size;
    ratio_threshold = cfg.gc_version_ratio_threshold;
  }
  size_t versions = m_header.txn_journal ? m_header.txn_journal->get_entry_count() : 0;
  for (const auto &[column, cu] : m_column_units)
    if (cu) versions += cu->get_version_count(nullptr);
  const size_t rows = get_row_count();
  if (versions < min_versions || (rows && static_cast<double>(versions) / rows < ratio_threshold)) return 0;

  const size_t limit = static_cast<size_t>(std::min<ulonglong>(batch_size, SIZE_MAX));
  size_t purged{0};
  if (m_header.txn_journal) purged = m_header.txn_journal->purge(min_active_scn, limit, source_trx_limit);
  for (auto &[column, cu] : m_column_units)
    if (cu && purged < limit) purged += cu->purge_versions(nullptr, min_active_scn, limit - purged, source_trx_limit);

  // Reclaimed varlen blocks have a different unit from MVCC versions.
  for (auto &[column, cu] : m_column_units)
    if (cu && cu->has_varlen_pool()) cu->get_varlen_pool()->reclaim();

  // UPDATE falls back to canonical slots because the version journal stores slot
  // images, and pack() refuses a column that still has a chain. Losing the last
  // before-image is therefore the first moment the packed stream can come back;
  // pack() is idempotent and re-checks the chain itself.
  if (purged > 0) {
    const size_t live_rows = get_row_count();
    for (auto &[column, cu] : m_column_units)
      if (cu && !cu->is_bitpacked()) cu->pack(live_rows);
  }
  m_header.last_gc_time = std::chrono::system_clock::now();
  const auto duration =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
  RapidMonitor::rapid_counter_gc_run(0, purged, min_active_scn, duration);
  return purged;
}

std::shared_ptr<Imcu> Imcu::compact() {
  // Compaction is intentionally disabled for now (Option A: stable row ids).
  //
  // Physically renumbering surviving rows (the previous implementation) breaks
  // the global row-id contract: the primary/secondary indexes still hold
  // `imcu.start_row + old_local_row_id`, but the local ids would shift after
  // compaction, so subsequent index lookups would resolve to the wrong record.
  //
  // Until an index / reorg framework maintains an old->new row-id remap (or
  // until compaction keeps slots stable), we must not renumber rows.  Returning
  // nullptr keeps the original IMCU in place and makes callers skip compaction.
  return nullptr;
}

bool Imcu::repopulate_allowed() const {
  std::shared_lock lock(m_mutation_mutex);
  return repopulate_allowed_locked();
}

bool Imcu::repopulate_allowed_locked() const {
  if (m_active_readers.load(std::memory_order_acquire) != 0) return false;
  if (has_uncommitted_changes()) return false;

  const auto &coordinator = TransactionCoordinator::instance();
  const auto scn_limit = coordinator.get_gc_safe_scn();
  const auto source_limit = coordinator.get_gc_source_trx_limit();
  for (const CU *cu : m_cu_array)
    if (cu && !cu->versions_reclaimable(scn_limit, source_limit)) return false;
  return true;
}

bool Imcu::copy_base_cell(CU *src, CU *dst, row_id_t local_row_id) {
  if (src == nullptr || dst == nullptr) return false;

  if (src->is_bitpacked()) {
    uchar slot[sizeof(int64_t)];
    if (!src->decode_packed_slot(local_row_id, slot)) return false;
    return dst->write(nullptr, local_row_id, slot, src->get_normalized_length()) == ShannonBase::SHANNON_SUCCESS;
  }

  if (src->has_varlen_pool()) {
    size_t logical_length{0};
    auto value = src->resolve_data(local_row_id, logical_length);
    if (logical_length != 0 && !value.get()) return false;
    const uchar empty = 0;
    return dst->write(nullptr, local_row_id, value.get() ? value.get() : &empty, logical_length) ==
           ShannonBase::SHANNON_SUCCESS;
  }

  if (src->uses_dictionary_encoding()) {
    uint32 code{0};
    std::memcpy(&code, src->get_data_address(local_row_id), sizeof(code));
    const std::string value = src->dictionary()->get(code);
    return dst->write(nullptr, local_row_id, pointer_cast<const uchar *>(value.data()), value.length()) ==
           ShannonBase::SHANNON_SUCCESS;
  }

  return dst->write(nullptr, local_row_id, src->get_data_address(local_row_id), src->get_normalized_length()) ==
         ShannonBase::SHANNON_SUCCESS;
}

bool Imcu::repopulate() try {
  std::unique_lock<std::shared_mutex> dml_lock(m_mutation_mutex);

  const size_t rows = get_row_count();
  if (rows == 0 || !repopulate_allowed_locked()) return false;

  // A committed DELETE can still be invisible to a snapshot. Its row journal
  // describes visibility, but only the base CU contains the deleted payload.
  const bool may_skip_deleted = !m_header.txn_journal || m_header.txn_journal->get_entry_count() == 0;
  std::vector<std::unique_ptr<CU>> candidates(m_cu_array.size());

  for (size_t col = 0; col < m_cu_array.size(); ++col) {
    CU *current = m_cu_array[col];
    if (current == nullptr) continue;
    const uint32 column_id = m_owner_table->meta().fields[col].field_id;

    auto rebuilt =
        std::make_unique<CU>(this, m_owner_table->meta().fields[col], column_id, m_header.capacity, m_memory_pool);
    // Keep the CU zone map fed but not the table-level HLL/histogram: this pass
    // is the same rows again, not new ones.
    if (!rebuilt->get_data_address(0)) return false;
    rebuilt->set_bulk_copy(true);

    for (row_id_t row = 0; row < rows; ++row) {
      if (may_skip_deleted && m_header.del_mask && Utils::Util::bit_array_get(m_header.del_mask.get(), row)) continue;
      if (is_null(column_id, row)) continue;
      if (!copy_base_cell(current, rebuilt.get(), row)) return false;
    }
    rebuilt->set_bulk_copy(false);

    if (current->is_bitpacked()) rebuilt->pack(rows);
    candidates[col] = std::move(rebuilt);
  }

  std::unique_lock header_lock(m_header_mutex);
  if (has_active_readers()) return false;
  for (size_t col = 0; col < candidates.size(); ++col) {
    if (!candidates[col]) continue;
    auto &live = m_column_units.at(m_owner_table->meta().fields[col].field_id);
    live.swap(candidates[col]);
    m_cu_array[col] = live.get();
  }
  increment_version();
  if (m_header.storage_index) m_header.storage_index->invalidate_pruning();
  m_header.last_compact_time = std::chrono::system_clock::now();
  return true;
} catch (const std::bad_alloc &) {
  // The candidate vector owns all unpublished CUs during construction.
  return false;
}

namespace {
constexpr uint32_t kImcuMagic = 0x494D4355u;  // "IMCU" (LE)
constexpr uint16_t kImcuVersion = 1u;

// Upper bound for a single serialized CU payload.  CU::deserialize() enforces
// its own tighter per-CU limits; this only guards the local allocation here.
constexpr size_t kMaxImcuCuPayloadSize = 1u << 28;  // 256 MiB

using Utils::write_pod;

struct MemStreamBuf : std::streambuf {
  MemStreamBuf(const char *data, size_t size) {
    char *p = const_cast<char *>(data);
    setg(p, p, p + size);
  }
};

struct ByteCursor {
  const char *p;
  const char *end;

  bool read(void *dst, size_t n) {
    if (static_cast<size_t>(end - p) < n) return false;
    if (n > 0) std::memcpy(dst, p, n);
    p += n;
    return true;
  }

  template <typename T>
  bool read_pod(T &v) {
    return read(&v, sizeof(T));
  }
};

void write_bit_array(std::ostream &out, const bit_array_t *mask, size_t rows) {
  const uint64_t bytes = (rows + 7) / 8;
  write_pod(out, static_cast<uint64_t>(rows));
  write_pod(out, bytes);
  if (mask) {
    out.write(reinterpret_cast<const char *>(mask->data), bytes);
  } else {
    // Older snapshot readers require full-size bitmaps for tracked columns.
    static constexpr char zeros[4096]{};
    for (size_t left = bytes; left && out;) {
      const size_t chunk = std::min(left, sizeof(zeros));
      out.write(zeros, chunk);
      left -= chunk;
    }
  }
}

// A null @a slot means the column does not track NULLs, so its image must be
// empty. Otherwise a non-empty image allocates the bitmap on the spot: the
// masks are created on first use, so a restart has to recreate them.
bool read_bit_array(ByteCursor &cur, std::unique_ptr<bit_array_t> *slot, size_t capacity) {
  uint64_t rows{0}, bytes{0};
  if (!cur.read_pod(rows) || !cur.read_pod(bytes)) return false;
  if (rows == 0 && bytes == 0) {
    if (slot) slot->reset();
    return true;
  }
  if (slot == nullptr) return false;
  if (rows != capacity || bytes != (capacity + 7) / 8) return false;
  if (static_cast<size_t>(cur.end - cur.p) < bytes) return false;
  if (std::all_of(cur.p, cur.p + bytes, [](char byte) { return byte == 0; })) {
    slot->reset();
    cur.p += bytes;
    return true;
  }
  if (!*slot) *slot = std::make_unique<bit_array_t>(capacity);
  if (!(*slot)->data || (*slot)->size != bytes) return false;
  return cur.read((*slot)->data, bytes);
}
}  // namespace

bool Imcu::write_visibility_masks(std::ostream &out) const {
  std::shared_lock lock(m_header_mutex);
  write_bit_array(out, m_header.del_mask.get(), m_header.capacity);
  write_pod(out, static_cast<uint64_t>(m_header.null_masks.size()));

  for (size_t col = 0; col < m_header.null_masks.size(); ++col) {
    write_bit_array(out, m_header.null_masks[col].get(), get_cu(static_cast<uint32>(col)) ? m_header.capacity : 0);
  }
  return out.good();
}

bool Imcu::serialize(std::ostream &out) const {
  std::ostringstream body(std::ios::binary);

  const uint64_t start_row = static_cast<uint64_t>(m_header.start_row);
  const uint64_t end_row = static_cast<uint64_t>(m_header.end_row);
  const uint64_t capacity = static_cast<uint64_t>(m_header.capacity);
  const uint64_t current_rows = static_cast<uint64_t>(m_header.current_rows.load(std::memory_order_acquire));
  const uint8_t status = static_cast<uint8_t>(m_header.status.load(std::memory_order_acquire));

  write_pod(body, kImcuMagic);
  write_pod(body, kImcuVersion);
  write_pod(body, static_cast<uint16_t>(0));  // flags (reserved)
  write_pod(body, m_header.imcu_id);
  write_pod(body, start_row);
  write_pod(body, end_row);
  write_pod(body, capacity);
  write_pod(body, current_rows);
  write_pod(body, status);
  const uint8_t reserved[7] = {};
  body.write(reinterpret_cast<const char *>(reserved), sizeof(reserved));

  if (!write_visibility_masks(body)) return false;

  // Length-delimited CU payloads (only non-null CUs; column_id disambiguates).
  uint32_t cu_count{0};
  std::ostringstream cus(std::ios::binary);
  for (size_t col = 0; col < m_cu_array.size(); ++col) {
    CU *cu = m_cu_array[col];
    if (!cu) continue;
    std::ostringstream cu_buf(std::ios::binary);
    const int rc = cu->serialize(cu_buf, current_rows);
    if (rc != ShannonBase::SHANNON_SUCCESS) return false;
    const std::string payload = cu_buf.str();
    write_pod(cus, static_cast<uint32_t>(col));
    write_pod(cus, static_cast<uint64_t>(payload.size()));
    cus.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    ++cu_count;
  }

  write_pod(body, cu_count);

  const std::string cu_payloads = cus.str();
  body.write(cu_payloads.data(), static_cast<std::streamsize>(cu_payloads.size()));

  const std::string bytes = body.str();
  const uint32_t crc = Utils::crc32c_compute(bytes.data(), bytes.size(), 0);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));

  write_pod(out, crc);
  return out.good();
}

bool Imcu::deserialize(std::istream &in) {
  const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (data.size() < sizeof(uint32_t)) return false;

  const size_t body_size = data.size() - sizeof(uint32_t);
  uint32_t stored_crc{0};
  std::memcpy(&stored_crc, data.data() + body_size, sizeof(uint32_t));
  const uint32_t computed_crc = Utils::crc32c_compute(data.data(), body_size, 0);
  if (stored_crc != computed_crc) return false;

  ByteCursor cur{data.data(), data.data() + body_size};

  uint32_t magic{0}, imcu_id{0};
  uint16_t version{0}, flags{0};
  uint64_t start_row{0}, end_row{0}, capacity{0}, current_rows{0};
  uint8_t status{0};
  uint8_t reserved[7]{};

  if (!cur.read_pod(magic) || magic != kImcuMagic) return false;
  if (!cur.read_pod(version) || version != kImcuVersion) return false;
  if (!cur.read_pod(flags)) return false;
  if (!cur.read_pod(imcu_id) || imcu_id != m_header.imcu_id) return false;
  if (!cur.read_pod(start_row)) return false;
  if (!cur.read_pod(end_row)) return false;
  if (!cur.read_pod(capacity) || capacity != static_cast<uint64_t>(m_header.capacity)) return false;
  if (!cur.read_pod(current_rows) || current_rows > capacity) return false;
  if (!cur.read_pod(status)) return false;
  if (!cur.read(reserved, sizeof(reserved))) return false;
  if (end_row < start_row || (end_row - start_row) != capacity) return false;

  if (!read_bit_array(cur, &m_header.del_mask, m_header.capacity)) return false;

  uint64_t nm_count{0};
  if (!cur.read_pod(nm_count) || nm_count > m_header.null_masks.size()) return false;
  for (uint64_t i = 0; i < nm_count; ++i) {
    const bool tracked = get_cu(static_cast<uint32>(i)) != nullptr;
    if (!read_bit_array(cur, tracked ? &m_header.null_masks[i] : nullptr, m_header.capacity)) return false;
  }

  uint32_t cu_count{0};
  if (!cur.read_pod(cu_count) || cu_count > m_cu_array.size()) return false;

  for (uint32_t i = 0; i < cu_count; ++i) {
    uint32_t column_id{0};
    uint64_t payload_size{0};

    if (!cur.read_pod(column_id) || !cur.read_pod(payload_size)) return false;
    if (payload_size > kMaxImcuCuPayloadSize) return false;
    if (static_cast<uint64_t>(cur.end - cur.p) < payload_size) return false;
    if (column_id >= m_cu_array.size() || !m_cu_array[column_id]) return false;

    MemStreamBuf msb(cur.p, static_cast<size_t>(payload_size));
    std::istream cu_in(&msb);
    const int rc = m_cu_array[column_id]->deserialize(nullptr, cu_in);
    if (rc != ShannonBase::SHANNON_SUCCESS) return false;
    cur.p += static_cast<ptrdiff_t>(payload_size);
  }

  // All validation passed — commit to live header state.
  m_header.start_row = static_cast<row_id_t>(start_row);
  m_header.end_row = static_cast<row_id_t>(end_row);
  set_current_rows(static_cast<size_t>(current_rows));
  m_header.status.store(static_cast<imcu_header_t::Status>(status), std::memory_order_release);

  // The tombstone counter is not part of the on-disk image because it is
  // derivable from del_mask, but it IS load-bearing: is_fully_visible() reads
  // "delete_count == 0" as proof that no row is tombstoned and lets callers skip
  // the per-row visibility walk. Rebuild it here, otherwise a recovered table
  // would resurrect its deleted rows.
  rebuild_tombstone_counter();

  return true;
}

double ImcuPruningAnalyzer::estimate_skip_ratio(Item *condition) {
  if (!condition || !m_rpd_table) return 0.0;

  std::vector<RangeCondition> ranges;
  extract_range_conditions(condition, ranges);

  if (ranges.empty()) return 0.0;

  // Get total number of IMCUs for the table
  const auto &table_meta = m_rpd_table->meta();
  size_t total_imcus = table_meta.total_imcus.load(std::memory_order_relaxed);

  if (total_imcus == 0) return 0.0;

  // For each range condition, estimate the number of skippable IMCUs
  // Take the maximum across multiple conditions (optimistic estimate)
  size_t max_skippable{0};

  for (const auto &rc : ranges) {
    // Get column statistics
    if (rc.col_idx >= table_meta.fields.size()) continue;

    const auto &field_meta = table_meta.fields[rc.col_idx];
    const auto *col_stats = field_meta.statistics.get();

    size_t skippable = estimate_skippable_imcus(col_stats, rc, total_imcus);
    max_skippable = std::max(max_skippable, skippable);
  }

  return static_cast<double>(max_skippable) / total_imcus;
}

double ImcuPruningAnalyzer::estimate_row_selectivity(Item *condition) {
  if (!condition || !m_rpd_table) return 1.0;

  std::vector<RangeCondition> ranges;
  extract_range_conditions(condition, ranges);

  if (ranges.empty()) return 1.0;

  const auto &table_meta = m_rpd_table->meta();

  // Multiply selectivities of multiple conditions (assuming independence)
  double selectivity{1.0};

  for (const auto &rc : ranges) {
    if (rc.col_idx >= table_meta.fields.size()) continue;

    const auto &field_meta = table_meta.fields[rc.col_idx];
    const auto *col_stats = field_meta.statistics.get();

    double sel = estimate_row_selectivity_from_range(col_stats, rc);
    selectivity *= sel;
  }

  return std::max(0.0, std::min(1.0, selectivity));
}

void ImcuPruningAnalyzer::extract_range_conditions(Item *item, std::vector<RangeCondition> &out) {
  if (!item) return;

  if (item->type() == Item::COND_ITEM) {
    auto *cond = static_cast<Item_cond *>(item);

    // AND: recursively extract all subconditions
    if (cond->functype() == Item_func::COND_AND_FUNC) {
      List_iterator<Item> it(*cond->argument_list());
      Item *child;
      while ((child = it++)) {
        extract_range_conditions(child, out);
      }
      return;
    }

    // OR: not handled (conservative estimate)
    if (cond->functype() == Item_func::COND_OR_FUNC) {
      return;
    }
  }

  if (item->type() == Item::FUNC_ITEM) {
    auto *func = static_cast<Item_func *>(item);
    RangeCondition range;

    // BETWEEN
    if (func->functype() == Item_func::BETWEEN) {
      if (extract_between_range(static_cast<Item_func_between *>(func), range)) {
        out.push_back(range);
      }
      return;
    }

    // IN
    if (func->functype() == Item_func::IN_FUNC) {
      if (extract_in_range(static_cast<Item_func_in *>(func), range)) {
        out.push_back(range);
      }
      return;
    }

    // IS NULL / IS NOT NULL
    if (func->functype() == Item_func::ISNULL_FUNC || func->functype() == Item_func::ISNOTNULL_FUNC) {
      if (extract_null_range(func, range)) {
        out.push_back(range);
      }
      return;
    }

    // Simple comparisons (=, !=, <, <=, >, >=)
    if (extract_simple_range(func, range)) {
      out.push_back(range);
    }
  }
}

bool ImcuPruningAnalyzer::extract_simple_range(Item_func *func, RangeCondition &range) {
  if (func->argument_count() != 2) return false;

  Item *left = func->arguments()[0];
  Item *right = func->arguments()[1];

  Item *col_item{nullptr}, *val_item{nullptr};
  bool reversed{false};

  if (left->type() == Item::FIELD_ITEM && right->const_item()) {
    col_item = left;
    val_item = right;
    reversed = false;
  } else if (right->type() == Item::FIELD_ITEM && left->const_item()) {
    col_item = right;
    val_item = left;
    reversed = true;
  } else {
    return false;  // Not in col op const form
  }

  if (!get_column_index(col_item, &range.col_idx, &range.col_type)) {
    return false;
  }

  // The range this class produces is numeric: lower_bound/upper_bound are
  // doubles, and estimate_skippable_imcus_from_zone_maps() compares them with
  // CU::get_min_value()/get_max_value().  A string bound cannot be expressed in
  // that domain, so reporting no range is the only safe answer -- assigning
  // numeric bounds from an unparsed string left `value` uninitialized and
  // pruned on garbage.
  double value{0.0};
  if (!extract_numeric_value(val_item, &value)) {
    return false;
  }

  Item_func::Functype op = func->functype();
  if (reversed) {
    // Reverse operator (value op col → col op' value)
    switch (op) {
      case Item_func::LT_FUNC:
        op = Item_func::GT_FUNC;
        break;
      case Item_func::LE_FUNC:
        op = Item_func::GE_FUNC;
        break;
      case Item_func::GT_FUNC:
        op = Item_func::LT_FUNC;
        break;
      case Item_func::GE_FUNC:
        op = Item_func::LE_FUNC;
        break;
      default:
        break;
    }
  }

  switch (op) {
    case Item_func::EQ_FUNC:
      // col = value
      range.is_equality = true;
      range.equality_value = value;
      range.lower_bound = value;
      range.upper_bound = value;
      range.lower_inclusive = true;
      range.upper_inclusive = true;
      break;

    case Item_func::NE_FUNC:
      // col != value (does not generate a range, cannot be used for IMCU pruning)
      return false;

    case Item_func::LT_FUNC:
      // col < value
      range.upper_bound = value;
      range.upper_inclusive = false;
      break;

    case Item_func::LE_FUNC:
      // col <= value
      range.upper_bound = value;
      range.upper_inclusive = true;
      break;

    case Item_func::GT_FUNC:
      // col > value
      range.lower_bound = value;
      range.lower_inclusive = false;
      break;

    case Item_func::GE_FUNC:
      // col >= value
      range.lower_bound = value;
      range.lower_inclusive = true;
      break;

    default:
      return false;
  }

  return true;
}

bool ImcuPruningAnalyzer::extract_between_range(Item_func_between *between, RangeCondition &range) {
  if (between->argument_count() != 3) return false;
  // NOT BETWEEN is the complement of a range.  Collapsing it to [min, max]
  // would make the zone map skip every IMCU that does hold matching rows.
  if (between->negated) return false;

  Item *col_item = between->arguments()[0];
  Item *min_item = between->arguments()[1];
  Item *max_item = between->arguments()[2];

  // Check column
  if (col_item->type() != Item::FIELD_ITEM) return false;
  if (!get_column_index(col_item, &range.col_idx, &range.col_type)) {
    return false;
  }

  // Check constants
  if (!min_item->const_item() || !max_item->const_item()) {
    return false;
  }

  // Extract boundary values
  double min_val, max_val;
  if (!extract_numeric_value(min_item, &min_val) || !extract_numeric_value(max_item, &max_val)) {
    return false;
  }

  // col BETWEEN min AND max
  range.lower_bound = min_val;
  range.upper_bound = max_val;
  range.lower_inclusive = true;
  range.upper_inclusive = true;

  return true;
}

bool ImcuPruningAnalyzer::extract_in_range(Item_func_in *in_func, RangeCondition &range) {
  if (in_func->argument_count() < 2) return false;
  // NOT IN is the complement of the value list, not the span between its
  // extremes; treating it as [min, max] would prune matching IMCUs.
  if (in_func->negated) return false;

  Item *col_item = in_func->arguments()[0];

  // Check column
  if (col_item->type() != Item::FIELD_ITEM) return false;
  if (!get_column_index(col_item, &range.col_idx, &range.col_type)) {
    return false;
  }

  // Extract all values, find min and max
  double min_val = std::numeric_limits<double>::max();
  double max_val = std::numeric_limits<double>::lowest();
  bool found_any{false};

  for (uint i = 1; i < in_func->argument_count(); ++i) {
    Item *val_item = in_func->arguments()[i];
    if (!val_item->const_item()) continue;

    double value;
    if (extract_numeric_value(val_item, &value)) {
      min_val = std::min(min_val, value);
      max_val = std::max(max_val, value);
      found_any = true;
    }
  }

  if (!found_any) return false;

  // col IN (v1, v2, v3) → col BETWEEN min(v1,v2,v3) AND max(v1,v2,v3)
  range.lower_bound = min_val;
  range.upper_bound = max_val;
  range.lower_inclusive = true;
  range.upper_inclusive = true;

  return true;
}

bool ImcuPruningAnalyzer::extract_null_range(Item_func *func, RangeCondition &range) {
  if (func->argument_count() != 1) return false;

  Item *col_item = func->arguments()[0];
  if (col_item->type() != Item::FIELD_ITEM) return false;

  if (!get_column_index(col_item, &range.col_idx, &range.col_type)) {
    return false;
  }

  // IS NULL / IS NOT NULL use special markers
  // No numeric range generated here, return false
  // Let StorageIndex handle NULL statistics directly
  return false;
}

size_t ImcuPruningAnalyzer::estimate_skippable_imcus(const ColumnStatistics *col_stats, const RangeCondition &rc,
                                                     size_t total_imcus) {
  if (total_imcus == 0) return 0;

  // Per-IMCU zone maps are always more accurate than any table-level estimate:
  // they give an exact count rather than a statistical guess.  Prefer them
  // whenever the table pointer is available (which it always should be when
  // called from estimate_skip_ratio / estimate_row_selectivity).
  if (m_rpd_table) {
    return estimate_skippable_imcus_from_zone_maps(rc, total_imcus);
  }

  // Fall back to table-level global min/max when we have no table handle.
  if (col_stats) {
    const auto &basic = col_stats->get_basic_stats();
    return estimate_skippable_imcus_from_minmax(basic.min_value, basic.max_value, rc, total_imcus);
  }

  // No statistics available at all.
  return 0;
}

size_t ImcuPruningAnalyzer::estimate_skippable_imcus_from_minmax(double global_min, double global_max,
                                                                 const RangeCondition &rc, size_t total_imcus) {
  // Query range
  double query_min = rc.lower_bound;
  double query_max = rc.upper_bound;

  // Global range
  if (global_max <= global_min) return 0;  // Invalid range

  // Check overlap
  if (!has_overlap(query_min, query_max, global_min, global_max)) {
    // No overlap → all IMCUs are skippable
    return total_imcus;
  }

  // Calculate overlap ratio
  double overlap_ratio = calculate_overlap_ratio(query_min, query_max, global_min, global_max);

  // Skip ratio = 1 - overlap ratio
  double skip_ratio = 1.0 - overlap_ratio;

  return static_cast<size_t>(total_imcus * skip_ratio);
}

size_t ImcuPruningAnalyzer::estimate_skippable_imcus_from_zone_maps(const RangeCondition &rc, size_t total_imcus) {
  // Walk every IMCU and count those whose column zone map [min, max] has no
  // overlap with the query range.  This gives an *exact* skippable count,
  // not an estimate, and correctly respects open/closed bound semantics.
  size_t skippable_count{0};

  m_rpd_table->foreach_imcu([&](Imcu *imcu) {
    const auto *cu = imcu->get_cu(rc.col_idx);
    if (!cu) return;  // Column not stored in this IMCU → cannot skip

    const double imcu_min = cu->get_min_value();
    const double imcu_max = cu->get_max_value();

    // Determine "no overlap" with correct open/closed semantics:
    //
    //  Query lower bound:
    //   inclusive (>=): IMCU is below if imcu_max <  lower_bound
    //   exclusive (>):  IMCU is below if imcu_max <= lower_bound
    //
    //  Query upper bound:
    //   inclusive (<=): IMCU is above if imcu_min >  upper_bound
    //   exclusive (<):  IMCU is above if imcu_min >= upper_bound
    const bool below_range = rc.lower_inclusive ? (imcu_max < rc.lower_bound) : (imcu_max <= rc.lower_bound);
    const bool above_range = rc.upper_inclusive ? (imcu_min > rc.upper_bound) : (imcu_min >= rc.upper_bound);

    if (below_range || above_range) {
      ++skippable_count;
    }
  });

  return skippable_count;
}

double ImcuPruningAnalyzer::estimate_row_selectivity_from_range(const ColumnStatistics *col_stats,
                                                                const RangeCondition &rc) {
  if (!col_stats) return 0.1;  // No statistics, default to 10%.

  return rc.is_equality ? col_stats->estimate_equality_selectivity(rc.equality_value)
                        : col_stats->estimate_range_selectivity(rc.lower_bound, rc.upper_bound);
}

bool ImcuPruningAnalyzer::extract_numeric_value(Item *item, double *value) {
  if (!item || !value) return false;

  if (item->is_null()) return false;

  switch (item->result_type()) {
    case INT_RESULT: {
      longlong int_val = item->val_int();
      *value = static_cast<double>(int_val);
      return true;
    }
    case REAL_RESULT:
    case DECIMAL_RESULT: {
      *value = item->val_real();
      return true;
    }
    case STRING_RESULT: {
      // Try to convert string to number
      String str_val;
      String *str = item->val_str(&str_val);
      if (str) {
        char *end;
        *value = std::strtod(str->c_ptr(), &end);
        return (end != str->c_ptr());  // Conversion successful
      }
      return false;
    }
    default:
      return false;
  }
}

bool ImcuPruningAnalyzer::extract_string_value(Item *item, std::string *value) {
  if (!item || !value) return false;

  if (item->is_null()) return false;

  if (item->result_type() == STRING_RESULT) {
    String str_val;
    String *str = item->val_str(&str_val);
    if (str) {
      value->assign(str->ptr(), str->length());
      return true;
    }
  }

  return false;
}

bool ImcuPruningAnalyzer::get_column_index(Item *item, uint32_t *col_idx, enum_field_types *col_type) {
  if (!item || item->type() != Item::FIELD_ITEM) {
    return false;
  }

  auto *field_item = static_cast<Item_field *>(item);
  Field *field = field_item->field;

  if (!field) return false;

  *col_idx = field->field_index();
  if (col_type) {
    *col_type = field->type();
  }

  return true;
}

bool ImcuPruningAnalyzer::has_overlap(double min1, double max1, double min2, double max2) {
  // Check if [min1, max1] and [min2, max2] overlap
  return !(max1 < min2 || max2 < min1);
}

double ImcuPruningAnalyzer::calculate_overlap_ratio(double min1, double max1, double min2, double max2) {
  if (!has_overlap(min1, max1, min2, max2)) {
    return 0.0;
  }

  // Overlap interval
  double overlap_min = std::max(min1, min2);
  double overlap_max = std::min(max1, max2);
  double overlap_range = overlap_max - overlap_min;

  // Query range
  double query_range = max1 - min1;
  if (query_range <= 0) return 0.0;

  return overlap_range / query_range;
}
}  // namespace Imcs
}  // namespace ShannonBase
