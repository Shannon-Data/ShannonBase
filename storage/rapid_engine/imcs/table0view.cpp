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
#include "storage/rapid_engine/imcs/table0view.h"
#include "storage/rapid_engine/executor/iterators/record_iterator.h"
#include "storage/rapid_engine/executor/iterators/table_scan_iterator.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/populate/log_binlog.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <sstream>
#include <thread>
#include <type_traits>
#include <utility>  // std::pair

#include "include/my_base.h"  //key_range
#include "sql/debug_sync.h"
#include "sql/field.h"                      //field
#include "sql/table.h"                      //TABLE
#include "storage/innobase/include/univ.i"  //ut_a

#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/populate/log_commons.h"  //shannon_pop_buff
#include "storage/rapid_engine/populate/log_propagation.h"

#include "storage/innobase/include/mach0data.h"
#include "storage/rapid_engine/trx/transaction.h"  //Transaction
#include "storage/rapid_engine/utils/utils.h"      //Blob

#include "storage/rapid_engine/imcs/cu.h"         //CU
#include "storage/rapid_engine/imcs/imcs.h"       //IMCS
#include "storage/rapid_engine/imcs/predicate.h"  //predicate
#include "storage/rapid_engine/imcs/table.h"      //RapidTable

namespace ShannonBase {
namespace Imcs {
RapidCursor::RapidCursor(TABLE *source, RpdTable *rpd)
    : m_inited{false}, m_data_source(source), m_rpd_table(rpd), m_src_rpd_table(rpd) {
  // if m_rapid_table is null, means we will get its real imp by part_id when it used.
  ut_a(m_data_source);
  m_scan_state.reset();
}

int RapidCursor::open() {
  m_scan_state.reset();
  return ShannonBase::SHANNON_SUCCESS;
}

int RapidCursor::close() {
  if (m_inited.load(std::memory_order_acquire)) return end();

  reset_index_runtime_state(true);
  clear_start_range();
  clear_end_range();
  m_scan_state.reset();
  return ShannonBase::SHANNON_SUCCESS;
}

int RapidCursor::init() {
  if (m_inited.load(std::memory_order_acquire)) return ShannonBase::SHANNON_SUCCESS;

  m_scan_context = std::make_unique<Rapid_scan_context>();
  m_scan_context->m_thd = current_thd;
  m_scan_context->m_extra_info.m_keynr = m_active_index;

  m_scan_context->m_trx = ShannonBase::Transaction::get_or_create_trx(current_thd);
  if (m_scan_context->m_trx == nullptr) return HA_ERR_GENERIC;

  if (m_scan_context->m_trx->begin() != ShannonBase::SHANNON_SUCCESS) return HA_ERR_GENERIC;

  m_scan_context->m_extra_info.m_trxid = m_scan_context->m_trx->get_id();
  m_scan_context->m_extra_info.m_scn = Populate::CommittedBinlog::query_scn(current_thd);
  if (current_thd->is_error()) return HA_ERR_GENERIC;

  ::ReadView *read_view = m_scan_context->m_trx->acquire_snapshot();
  if (m_scan_context->m_trx->isolation_level() > ShannonBase::Transaction::ISOLATION_LEVEL::READ_UNCOMMITTED &&
      read_view == nullptr) {
    return HA_ERR_GENERIC;
  }

  /*
    HeatWave-style query-demand synchronization. The ordering is a correctness
    requirement, not merely an optimization:

      1. acquire the exact primary InnoDB ReadView;
      2. capture the table's current propagation watermark;
      3. trigger propagation and wait only for that watermark;
      4. start the Rapid scan.

    Capturing the watermark before ReadView would allow a primary transaction
    to commit between the two operations: the new ReadView could then see that
    transaction while Rapid had not been required to materialize it.

    We deliberately do not recapture the watermark while waiting. DML that is
    enqueued after this point cannot become newly visible in the already-fixed
    ReadView, so chasing later changes would only starve analytical queries
    under continuous OLTP traffic.
  */
  DBUG_SIGNAL_WAIT_FOR(current_thd, "rapid_pause_cursor_snapshot", "rapid_cursor_snapshot_ready",
                       "rapid_cursor_snapshot_continue");
  RpdTable *barrier_table = m_rpd_table != nullptr ? m_rpd_table : m_src_rpd_table;
  if (barrier_table == nullptr) return HA_ERR_GENERIC;

  const table_id_t table_id = barrier_table->meta().table_id;
  auto *execution = dynamic_cast<Rapid_execution_context *>(current_thd->lex->secondary_engine_execution_context());
  if (!execution || !execution->m_committed_binlog_view) {
    const auto barrier = ShannonBase::Populate::Populator::request_table_barrier(table_id);
    if (barrier.state == ShannonBase::Populate::Populator::PropagationBarrier::State::BROKEN) {
      my_error(ER_SECONDARY_ENGINE, MYF(0),
               "Rapid table has failed DML propagation and must be reloaded before secondary-engine reads");
      return HA_ERR_GENERIC;
    }

    if (barrier.needs_wait()) {
      const auto deadline =
          std::chrono::steady_clock::now() +
          std::chrono::milliseconds(ShannonBase::RpdEngineConfig::Configuration().query_sync_timeout_ms);
      for (;;) {
        if (std::chrono::steady_clock::now() >= deadline) {
          my_error(ER_SECONDARY_ENGINE, MYF(0), "CAPTURE synchronization timed out");
          return HA_ERR_GENERIC;
        }

        if (current_thd != nullptr && current_thd->killed) return HA_ERR_GENERIC;

        // buffer_generation is not optional here. Without it the generation check
        // inside the wait is disabled, so an unload+reload during the wait leaves
        // this loop watching a replacement buffer whose change ids restarted at 0
        // and whose detached flag is false -- a watermark it can never reach, and
        // the loop has no deadline.
        const auto wait_ms = std::max<int64_t>(
            1, std::min<int64_t>(
                   ShannonBase::Populate::QUERY_PROPAGATION_WAIT_SLICE_MS,
                   std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
                       .count()));
        const auto wait_result = ShannonBase::Populate::Populator::wait_table_applied_for(
            table_id, barrier.required_change_id, wait_ms, barrier.buffer_generation);

        if (wait_result == ShannonBase::Populate::Populator::TablePropagationWaitResult::APPLIED) break;

        if (wait_result == ShannonBase::Populate::Populator::TablePropagationWaitResult::BROKEN) {
          my_error(ER_SECONDARY_ENGINE, MYF(0),
                   "Rapid table DML propagation failed while waiting for the query watermark; reload required");
          return HA_ERR_GENERIC;
        }

        if (wait_result == ShannonBase::Populate::Populator::TablePropagationWaitResult::GONE) {
          my_error(ER_SECONDARY_ENGINE, MYF(0), "Rapid table was unloaded while waiting for DML propagation");
          return HA_ERR_GENERIC;
        }

        // PENDING after the timed condition-variable wait is not an error. It is
        // only a chance to observe query cancellation or Populator shutdown.
        if (!ShannonBase::Populate::Populator::active()) {
          my_error(ER_SECONDARY_ENGINE, MYF(0),
                   "Rapid change propagation stopped before the query watermark was applied");
          return HA_ERR_GENERIC;
        }
      }
    }

  } else if (Populate::IsPropagationBroken(table_id)) {
    my_error(ER_SECONDARY_ENGINE, MYF(0), "Rapid table propagation failed; reload required");
    return HA_ERR_GENERIC;
  }

  switch_scan_imcus(m_rpd_table);

  m_scan_context->m_schema_name = const_cast<char *>(m_data_source->s->db.str);
  m_scan_context->m_table_name = const_cast<char *>(m_data_source->s->table_name.str);
  m_scan_context->limit = 0;
  m_scan_context->rows_returned = 0;

  init_col_chunks();

  m_scan_state.reset();
  m_rows_skipped = 0;
  m_rows_returned = 0;
  m_last_returned_rowid = INVALID_ROW_ID;

  m_projection_columns.clear();
  m_proj_cols_cache.clear();
  m_proj_cols_dirty = true;
  m_scan_predicates.clear();
  m_use_storage_index = true;
  m_scan_limit = HA_POS_ERROR;
  m_scan_offset = 0;

  m_inited.store(true, std::memory_order_release);
  return ShannonBase::SHANNON_SUCCESS;
}

int RapidCursor::end() {
  if (!m_inited.load(std::memory_order_acquire)) {
    reset_index_runtime_state(true);
    clear_start_range();
    clear_end_range();
    return ShannonBase::SHANNON_SUCCESS;
  }

  reset_index_runtime_state(true);
  clear_start_range();
  clear_end_range();

  for (auto &imcu : m_scan_imcus) {
    if (imcu) imcu->release_reader();
  }

  m_scan_imcus.clear();

  m_scan_state.reset();
  m_rows_skipped = 0;
  m_rows_returned = 0;
  m_last_returned_rowid = INVALID_ROW_ID;

  m_inited.store(false, std::memory_order_release);
  return ShannonBase::SHANNON_SUCCESS;
}

void RapidCursor::reset_scan() {
  // Rewind scan position only — keep the transaction, snapshot, and IMCU readers alive.
  m_scan_state.reset();
  m_rows_skipped = 0;
  m_rows_returned = 0;
  m_last_returned_rowid = INVALID_ROW_ID;

  // Re-init column chunks so the vectorized scan sees fresh buffers.
  init_col_chunks();

  if (m_scan_context) {
    m_scan_context->limit = 0;
    m_scan_context->rows_returned = 0;
  }
}

void RapidCursor::switch_scan_imcus(RpdTable *new_table) {
  for (auto &imcu : m_scan_imcus) {
    if (imcu) imcu->release_reader();
  }

  m_scan_imcus.clear();

  m_rpd_table = new_table;
  if (!m_rpd_table) return;

  // Acquire readers on a consistent snapshot.  A concurrent compact may swap
  // an IMCU between get_imcus() and acquire; retry with a fresh snapshot.
  for (;;) {
    std::vector<std::shared_ptr<Imcu>> snapshot = m_rpd_table->get_imcus();

    bool all_acquired{true};
    size_t acquired{0};
    for (auto &imcu : snapshot) {
      if (!imcu) continue;

      if (!imcu->try_acquire_reader()) {
        all_acquired = false;
        break;
      }

      ++acquired;
    }

    if (all_acquired) {
      m_scan_imcus = std::move(snapshot);
      return;
    }

    // Release the readers acquired so far and retry with a fresh snapshot.
    size_t to_release = acquired;
    for (auto &imcu : snapshot) {
      if (!imcu) continue;

      if (to_release == 0) break;

      imcu->release_reader();
      --to_release;
    }

    std::this_thread::yield();
  }
}

void RapidCursor::active_table(std::shared_ptr<ShannonBase::Imcs::RpdTable> rpd_table) {
  // Hold the previous table until this function returns: switch_scan_imcus()
  // releases its IMCU reader pins, and the old table must not be freed before
  // that happens.
  [[maybe_unused]] auto previous_table = std::move(m_active_partition_guard);
  m_active_partition_guard = std::move(rpd_table);

  const bool had_active_index = (m_active_index != MAX_KEY);
  reset_index_runtime_state(false);
  switch_scan_imcus(m_active_partition_guard.get());
  m_scan_state.reset();

  if (had_active_index) (void)bind_active_index_iterator();
}

void RapidCursor::clear_start_range() {
  m_start_range_length = 0;
  m_start_range_keypart_map = 0;
  m_start_range_flag = ha_rkey_function{};
  m_has_start_range = false;
}

void RapidCursor::set_start_range(const key_range *start_range) {
  clear_start_range();
  if (!start_range || start_range->key == nullptr || start_range->length == 0) return;

  m_start_range_length = start_range->length;
  m_start_range_keypart_map = static_cast<uint64_t>(start_range->keypart_map);
  m_start_range_flag = start_range->flag;
  m_has_start_range = true;
}

void RapidCursor::clear_end_range() {
  m_end_range_key.clear();
  m_end_range_length = 0;
  m_end_range_storage_length = 0;
  m_end_range_keypart_map = 0;
  m_end_range_flag = ha_rkey_function{};
  m_has_end_range = false;
  m_end_range_key_complete = false;
  m_end_key.clear();
}

void RapidCursor::set_end_range(const key_range *end_range) {
  clear_end_range();
  if (!end_range || end_range->length == 0 || end_range->key == nullptr) return;

  uint copy_length{0};
  if (m_rpd_table != nullptr && m_active_index != MAX_KEY) {
    const auto *index_desc = m_rpd_table->get_art_index_descriptor(static_cast<uint>(m_active_index));
    if (index_desc != nullptr && index_desc->supports_ordered_access() &&
        Index::RapidKeyCodec::RequiredSearchImageLength(*index_desc, end_range->key, end_range->length, &copy_length)) {
      // Deep-copy exactly the bytes MySQL's comparator may inspect. In
      // particular, do not blindly copy a full store_length for a compact
      // final VARCHAR/BLOB boundary: Field::key_cmp() reads only its 2-byte
      // length prefix plus the actual payload.
      m_end_range_key_complete = true;
    }
  }

  if (!m_end_range_key_complete || copy_length == 0) {
    // The range cannot be represented safely by the compiled descriptor. Keep
    // the logical metadata so index_read() can fail closed; do not guess how
    // many bytes exist beyond key_range::length.
    copy_length = end_range->length;
  }

  m_end_range_key.assign(end_range->key, end_range->key + copy_length);
  m_end_range_length = end_range->length;
  m_end_range_storage_length = copy_length;
  m_end_range_keypart_map = static_cast<uint64_t>(end_range->keypart_map);
  m_end_range_flag = end_range->flag;
  m_has_end_range = true;
}

void RapidCursor::reset_index_runtime_state(bool clear_active_index) {
  m_index_iter.reset();
  m_key.clear();
  m_end_key.clear();
  for (auto &chunk : m_col_chunks) chunk.clear();
  m_batch_row_ids.clear();
  m_scan_state.batch_size = 0;
  m_scan_state.row_in_batch = 0;
  m_index_exhausted = false;
  m_index_scan_started = false;
  if (clear_active_index) m_active_index = MAX_KEY;
}

bool RapidCursor::bind_active_index_iterator() {
  m_index_iter.reset();
  if (!m_rpd_table || m_active_index == MAX_KEY) return false;

  const uint keynr = static_cast<uint>(m_active_index);
  const auto *index_desc = m_rpd_table->get_art_index_descriptor(keynr);
  auto *index = m_rpd_table->get_index(keynr);
  if (index_desc == nullptr || index == nullptr || !index->initialized()) return false;

  m_index_iter.reset(new Index::Art_Iterator(index->impl()));
  return true;
}

void RapidCursor::init_col_chunks() {
  const size_t cap =
      std::max(static_cast<size_t>(SHANNON_BATCH_NUM), static_cast<size_t>(ShannonBase::SHANNON_ROWS_IN_CHUNK));
  const uint nfields = m_data_source->s->fields;

  if (m_col_chunks.size() != nfields) {  // Schema changed or first call: full rebuild.
    m_col_chunks.clear();
    m_col_chunks.reserve(nfields);
    for (uint ind = 0; ind < nfields; ++ind) {
      Field *fld = m_data_source->field[ind];
      const bool explicitly_projected =
          std::find(m_projection_columns.begin(), m_projection_columns.end(), ind) != m_projection_columns.end();
      const bool active = (bitmap_is_set(m_data_source->read_set, ind) || explicitly_projected) &&
                          !fld->is_flag_set(NOT_SECONDARY_FLAG);
      m_col_chunks.emplace_back(active ? fld : nullptr, active ? cap : 0);
    }
  } else {
    for (uint ind = 0; ind < nfields; ++ind) {
      Field *fld = m_data_source->field[ind];
      const bool explicitly_projected =
          std::find(m_projection_columns.begin(), m_projection_columns.end(), ind) != m_projection_columns.end();
      const bool active = (bitmap_is_set(m_data_source->read_set, ind) || explicitly_projected) &&
                          !fld->is_flag_set(NOT_SECONDARY_FLAG);
      m_col_chunks[ind].reset(active ? fld : nullptr, active ? cap : 0);
    }
  }

  m_batch_row_ids.reserve(SHANNON_BATCH_NUM);

  // Bind CursorState to the (now stable) vector addresses.
  m_scan_state.bind(&m_col_chunks, &m_batch_row_ids);

  // Invalidate projection cache — read_set may have changed.
  m_proj_cols_dirty = true;
}

const std::vector<uint32_t> &RapidCursor::projection_columns() const {
  if (!m_proj_cols_dirty) return m_proj_cols_cache;

  m_proj_cols_cache.clear();
  m_proj_cols_cache.reserve(m_data_source->s->fields);

  for (uint32_t idx = 0; idx < m_data_source->s->fields; ++idx) {
    Field *fld = m_data_source->field[idx];
    const bool secondary = !fld->is_flag_set(NOT_SECONDARY_FLAG);
    const bool in_read_set = bitmap_is_set(m_data_source->read_set, idx) && secondary;
    const bool in_explicit =
        std::find(m_projection_columns.begin(), m_projection_columns.end(), idx) != m_projection_columns.end() &&
        secondary;
    if (in_read_set || in_explicit) m_proj_cols_cache.push_back(idx);
  }

  m_proj_cols_dirty = false;
  return m_proj_cols_cache;
}

int RapidCursor::populate_row_from_chunks(size_t row_idx) {
  for (uint32_t col_idx = 0; col_idx < m_data_source->s->fields; ++col_idx) {
    Field *fld = m_data_source->field[col_idx];
    if (!bitmap_is_set(m_data_source->read_set, col_idx) || fld->is_flag_set(NOT_SECONDARY_FLAG)) continue;

    const auto &chunk = m_col_chunks[col_idx];
    if (!chunk.valid()) continue;

    // One implementation of cell -> Field, shared with index rebuild after a
    // snapshot restore: both have to reconstruct the same value, because the
    // ART key is encoded from the record image this produces.
    auto resolve = [&]() { return resolve_blob_from_chunk(col_idx, row_idx); };
    const int store_rc =
        Table::store_cell_to_field(m_rpd_table->meta(), fld, col_idx,
                                   chunk.nullable(row_idx) ? nullptr : chunk.data(row_idx), chunk.width(), resolve);
    if (store_rc != ShannonBase::SHANNON_SUCCESS) return store_rc;
  }

  return ShannonBase::SHANNON_SUCCESS;
}

std::pair<const uchar *, size_t> RapidCursor::resolve_blob_from_chunk(uint32_t col_idx, size_t row_in_batch) {
  const auto &chunk = m_col_chunks[col_idx];
  if (chunk.has_varlen_payloads()) {
    const uchar *payload{nullptr};
    size_t length{0};
    if (!chunk.varlen_value(row_in_batch, &payload, &length)) return {nullptr, 0};
    return {payload, length};
  }

  VarlenDataPool::VarlenReference ref{};
  std::memcpy(&ref, chunk.data(row_in_batch), std::min(sizeof(ref), chunk.width()));

  if (ref.is_inline()) {
    // The slot must be at least one VarlenReference large and the recorded
    // inline length must actually fit in the slot's payload area, otherwise a
    // corrupt/truncated ref could make the caller read past the chunk buffer.
    if (chunk.width() < sizeof(ref)) return {nullptr, 0};
    const size_t available = chunk.width() - sizeof(ref);
    if (ref.length > available) return {nullptr, 0};
    const uchar *inline_data = chunk.data(row_in_batch) + sizeof(ref);
    return {inline_data, ref.length};
  }

  if (row_in_batch >= m_batch_row_ids.size()) return {nullptr, 0};
  const row_id_t global_row_id = m_batch_row_ids[row_in_batch];

  for (const auto &imcu : m_scan_imcus) {
    if (!imcu) continue;

    const auto start = imcu->get_start_row();
    const auto cap = imcu->get_capacity();
    if (global_row_id < start || global_row_id >= start + cap) continue;

    auto *cu = imcu->get_cu(col_idx);
    if (!cu) return {nullptr, 0};

    // Copy the payload out of the pool under the pool lock.  The returned
    // pointer aliases m_blob_scratch, which stays valid for the duration of
    // populate_row_from_chunks() (it is never retained past this call).
    auto *pool = cu->get_varlen_pool();
    if (pool) {
      m_blob_scratch.resize(ref.length);
      size_t copied{0};
      if (!pool->copy_data(ref, m_blob_scratch.data(), m_blob_scratch.size(), copied) || copied != ref.length) {
        return {nullptr, 0};
      }

      return {m_blob_scratch.data(), copied};
    }
    // Fallback for CU without a varlen pool (should not happen for
    // pool references, but handle gracefully).
    return {nullptr, 0};
  }

  return {nullptr, 0};
}

namespace {
// Rows a batch may still add to every projected chunk. The batch size is a request;
// the chunk capacity is the limit: the IMCU has already consumed the physical rows
// when add() refuses, so an unclamped request loses them.
size_t ChunkRoom(std::pmr::vector<ShannonBase::Executor::ColumnChunk> &chunks,
                 const std::vector<uint32_t> &projection) {
  size_t room = std::numeric_limits<size_t>::max();
  for (uint32_t col : projection) {
    if (col >= chunks.size() || !chunks[col].valid()) return 0;

    auto &chunk = chunks[col];
    room = std::min(room, chunk.remaining());
  }

  return room;
}

inline bool QueryKilled(const Rapid_scan_context *context) {
  return context != nullptr && context->m_thd != nullptr && context->m_thd->killed;
}
}  // namespace

int RapidCursor::next(uchar *buf) {
  // ut_a(m_inited.load(std::memory_order_acquire));
  if (!m_inited.load(std::memory_order_acquire)) init();

  // Refill the column-chunk batch whenever the current one is exhausted.
  if (m_scan_state.is_exhausted()) {
    if (m_scan_state.exhausted.load(std::memory_order_acquire)) return HA_ERR_END_OF_FILE;

    for (auto &chunk : m_col_chunks) chunk.clear();

    size_t read_cnt{0};
    int result = next(SHANNON_BATCH_NUM, m_col_chunks, read_cnt);
    if (result != ShannonBase::SHANNON_SUCCESS) return result;

    m_scan_state.commit_batch(read_cnt);
    m_batch_fetch_count.fetch_add(1, std::memory_order_relaxed);
  }

  // Populate MySQL field buffers from the columnar chunk for the current row.
  int status = populate_row_from_chunks(m_scan_state.row_in_batch);
  if (status) return HA_ERR_GENERIC;

  m_last_returned_rowid = m_batch_row_ids[m_scan_state.row_in_batch];

  m_scan_state.advance_row();
  m_total_rows_scanned.fetch_add(1, std::memory_order_relaxed);
  return ShannonBase::SHANNON_SUCCESS;
}

boost::asio::awaitable<int> RapidCursor::next_async(uchar *buf) {
  // The handler schedules this coroutine on the reader pool. Use the same
  // refill and row materialization as a synchronous scan.
  co_return next(buf);
}

int RapidCursor::next(size_t batch_size, std::pmr::vector<ShannonBase::Executor::ColumnChunk> &col_chunks,
                      size_t &read_cnt, const std::vector<std::unique_ptr<Predicate>> *join_range) {
  read_cnt = 0;

  // A deferred batch is completed later, which LIMIT/OFFSET and a missing scan
  // context cannot support. Reject before any cursor movement.
  const bool any_deferred = std::any_of(col_chunks.begin(), col_chunks.end(),
                                        [](const Executor::ColumnChunk &chunk) { return chunk.deferred(); });
  DBUG_EXECUTE_IF("rapid_late_read_unsupported", {
    if (any_deferred) return HA_ERR_WRONG_COMMAND;
  });

  if (any_deferred && (m_scan_limit != HA_POS_ERROR || m_scan_offset != 0 || !m_scan_context))
    return HA_ERR_WRONG_COMMAND;

  if (col_chunks.size() != m_data_source->s->fields) return HA_ERR_GENERIC;

  // Fast-path: source already drained.
  if (m_scan_state.exhausted.load(std::memory_order_acquire)) return HA_ERR_END_OF_FILE;

  // Phase 1: OFFSET — scan-and-discard rows until the skip quota is met
  //
  // Runs at most once per cursor lifetime because m_rows_skipped is monotonic.
  // An empty projection is passed so IMCU scan avoids materialising any column
  // data for skipped rows; predicates still apply, so only qualifying rows
  // count toward the offset.
  if (m_scan_offset > 0 && m_rows_skipped < m_scan_offset) {
    const ha_rows to_skip = m_scan_offset - m_rows_skipped;

    // Lightweight receiver: counts qualifying rows, stores nothing.
    struct SkipRecv : RecieverBase {
      ha_rows &skipped;

      explicit SkipRecv(ha_rows &s) : skipped(s) {}

      void on_row(row_id_t, const std::vector<const uchar *> &) noexcept { ++skipped; }

      ha_rows rows_received() const { return skipped; }
    } skip_recv{m_rows_skipped};

    const std::vector<uint32_t> empty_proj;  // no column data needed while skipping
    scan_batch_internal(static_cast<size_t>(to_skip), empty_proj, skip_recv);

    if (QueryKilled(m_scan_context.get())) return HA_ERR_QUERY_INTERRUPTED;

    if (m_rows_skipped < m_scan_offset) return HA_ERR_END_OF_FILE;

    if (m_scan_state.exhausted.load(std::memory_order_acquire)) return HA_ERR_END_OF_FILE;
  }

  // Phase 2: LIMIT — early-exit and per-batch cap
  //
  // m_rows_returned tracks how many rows have been handed to the caller across
  // ALL prior calls to this function (both the row-by-row path via next(uchar*)
  // and the direct vectorised path used by VectorizedTableScanIterator).
  if (m_scan_limit != HA_POS_ERROR) {
    if (m_rows_returned >= m_scan_limit) return HA_ERR_END_OF_FILE;

    // Cap the batch so we never return more than the remaining quota in one go.
    const ha_rows remaining_quota = m_scan_limit - m_rows_returned;
    if (static_cast<ha_rows>(batch_size) > remaining_quota) batch_size = static_cast<size_t>(remaining_quota);
  }

  // Phase 3: columnar batch fetch. The chunk vector is the projection: a valid,
  // non-deferred chunk is a column this read must fill.
  std::vector<uint32_t> projection_cols;
  projection_cols.reserve(col_chunks.size());
  for (size_t col = 0; col < col_chunks.size(); ++col) {
    if (!col_chunks[col].valid() || col_chunks[col].deferred()) continue;

    projection_cols.push_back(static_cast<uint32_t>(col));
  }

  batch_size = std::min(batch_size, ChunkRoom(col_chunks, projection_cols));
  if (batch_size == 0) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid batch scan: output chunk has no room");
    return HA_ERR_GENERIC;
  }

  ColumnChunkRecv receiver{this, projection_cols, col_chunks, m_batch_row_ids, read_cnt};
  // A reduction needs every IMCU the scan can still reach to hold the column
  // packed; rows that come from an unpacked CU have no code to read.
  if (receiver.can_reduction()) {
    const std::vector<uint32_t> candidates = receiver.reduced_cols;
    for (uint32_t col : candidates) {
      if (!column_packed_from(col, m_scan_state.curr_imcu_idx)) receiver.drop_reduction(col);
    }

    receiver.finalize_projection();
  }

  scan_batch_internal(batch_size, receiver.effective_proj, receiver, join_range);
  // A refused append means rows were already consumed from the IMCUs.
  if (receiver.append_failed) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid batch scan overflowed its output chunk");
    return HA_ERR_GENERIC;
  }

  if (receiver.reduction_gap) return HA_ERR_GENERIC;
#ifndef NDEBUG
  if (read_cnt > 0) {
    for (uint32_t col : projection_cols) {
      if (!col_chunks[col].has_reduction()) ut_a(col_chunks[col].size() == read_cnt);
    }
  }
#endif
  if (QueryKilled(m_scan_context.get())) return HA_ERR_QUERY_INTERRUPTED;

  if (read_cnt > 0) {
    m_rows_returned += static_cast<ha_rows>(read_cnt);
    return ShannonBase::SHANNON_SUCCESS;
  }

  return HA_ERR_END_OF_FILE;
}

CU *RapidCursor::reduce_column_cu(uint32 col, row_id_t global_rowid) const {
  const size_t per_imcu = rows_per_imcu();
  if (per_imcu == 0) return nullptr;

  const size_t imcu_idx = static_cast<size_t>(global_rowid / per_imcu);
  if (imcu_idx >= m_scan_imcus.size() || !m_scan_imcus[imcu_idx]) return nullptr;

  CU *cu = m_scan_imcus[imcu_idx]->get_cu(col);
  return (cu != nullptr && cu->is_bitpacked()) ? cu : nullptr;
}

size_t RapidCursor::rows_per_imcu() const { return m_rpd_table ? m_rpd_table->meta().rows_per_imcu : 0; }

bool RapidCursor::column_packed_from(uint32 col, size_t from_imcu) const {
  for (size_t idx = from_imcu; idx < m_scan_imcus.size(); ++idx) {
    if (!m_scan_imcus[idx]) continue;

    const CU *cu = m_scan_imcus[idx]->get_cu(col);
    if (cu == nullptr || !cu->is_bitpacked()) return false;
  }

  return true;
}

std::unique_ptr<Executor::Parallel::ParallelSource> RapidCursor::create_parallel_source(
    ResMgmt::BoundedMemoryResource *memory, const std::pmr::vector<Field *> &fields, bool index_reverse) {
  if (!m_scan_context || m_scan_limit != HA_POS_ERROR || m_scan_offset != 0 || m_data_source->part_info) return {};
  for (Field *field : fields) {
    if (!field || field->table != m_data_source || field->is_flag_set(NOT_SECONDARY_FLAG)) return {};
  }

  // Only a fresh forward cursor can be replayed if a key changes mid-scan.
  if (m_index_iter != nullptr) {
    if (index_reverse || m_index_scan_started || m_index_exhausted || m_rows_returned != 0 || m_rows_skipped != 0 ||
        m_scan_state.row_in_batch != 0 || m_scan_state.batch_size != 0 || m_active_index == MAX_KEY)
      return {};

    const auto *desc = m_rpd_table->get_art_index_descriptor(static_cast<uint>(m_active_index));
    auto *index = m_rpd_table->get_index(static_cast<uint>(m_active_index));
    if (desc == nullptr || index == nullptr || !index->initialized()) return {};

    if (index->has_versioned_keys()) return {};

    size_t row_bound{0};
    for (const auto &imcu : m_scan_imcus) {
      if (imcu) row_bound += imcu->get_row_count();
    }

    if (row_bound < 2 * Executor::Parallel::ParallelScanState::kClaimRows) return {};
    return std::make_unique<Executor::Parallel::IndexScanSource>(memory, m_scan_context.get(), m_scan_imcus,
                                                                 m_scan_predicates, fields, index, row_bound);
  }

  if (m_scan_state.curr_row_idx.load(std::memory_order_acquire) != 0) return {};
  return std::make_unique<Executor::Parallel::TableScanSource>(memory, m_scan_context.get(), m_scan_imcus,
                                                               m_scan_predicates, fields, m_use_storage_index);
}

int RapidCursor::complete_projection(std::pmr::vector<Executor::ColumnChunk> &chunks,
                                     const std::pmr::vector<uint32_t> &selection) {
  if (!m_scan_context || selection.empty()) return HA_ERR_GENERIC;

  std::vector<uint32_t> projection;
  for (size_t col = 0; col < chunks.size(); ++col) {
    if (chunks[col].deferred() && !chunks[col].has_reduction()) projection.push_back(col);
  }

  if (projection.empty()) return 0;

  const size_t extent = size_t(selection.back()) + 1;
  if (extent > m_batch_row_ids.size()) return HA_ERR_GENERIC;

  for (uint32_t col : projection) {
    auto &chunk = chunks[col];
    if (extent > chunk.capacity() || chunk.width() != m_rpd_table->meta().fields[col].normalized_length)
      return HA_ERR_GENERIC;

    chunk.resize(extent);
    std::memset(chunk.mutable_null_mask_data(), 0xff, (extent + 7) / 8);
    chunk.undefer();
  }

  const size_t rows_per_imcu = m_rpd_table->meta().rows_per_imcu;
  const std::vector<std::unique_ptr<Predicate>> no_predicates;
  std::vector<uint32_t> offsets;
  size_t start{0};
  while (start < selection.size()) {
    if (selection[start] >= m_batch_row_ids.size()) return HA_ERR_GENERIC;

    const size_t imcu_index = m_batch_row_ids[selection[start]] / rows_per_imcu;
    if (imcu_index >= m_scan_imcus.size() || !m_scan_imcus[imcu_index]) return HA_ERR_GENERIC;

    offsets.clear();
    size_t end{start};
    for (; end < selection.size(); ++end) {
      const uint32_t physical = selection[end];
      if (physical >= m_batch_row_ids.size() || (end && physical <= selection[end - 1])) return HA_ERR_GENERIC;

      const row_id_t id = m_batch_row_ids[physical];
      if (id / rows_per_imcu != imcu_index) break;

      offsets.push_back(id % rows_per_imcu);
    }

    size_t received = start;
    bool failed{false};
    const auto collect = [&](row_id_t id, const std::vector<const uchar *> &values) {
      // Dropping the final callback reaches the missing-row check after the
      // gather; changing the first ID reaches the separate alignment check.
      DBUG_EXECUTE_IF("rapid_late_projection_missing_row", {
        if (received + 1 == end) return;
      });

      DBUG_EXECUTE_IF("rapid_late_projection_misaligned_row", {
        if (received == start) id = INVALID_ROW_ID;
      });

      if (failed || received >= end || id != m_batch_row_ids[selection[received]]) {
        failed = true;
        return;
      }

      const uint32_t physical = selection[received++];
      std::string varlen_scratch;
      for (size_t j = 0; j < projection.size(); ++j) {
        auto &chunk = chunks[projection[j]];
        // Preserve physical selection indexes. Rejected positions carry only
        // NULL placeholders; no CU reads or payload copies are made for them.
        if (values[j]) {
          if (chunk.varlen_capable()) {
            CU *cu = m_scan_imcus[imcu_index]->get_cu(projection[j]);
            const uchar *payload{nullptr};
            size_t payload_len{0};
            if (cu == nullptr || !cu->copy_varlen_cell(values[j], varlen_scratch, &payload, &payload_len) ||
                !chunk.set_varlen(physical, payload, payload_len, false)) {
              failed = true;
              return;
            }
            continue;
          }

          std::memcpy(chunk.mutable_data(physical), values[j], chunk.width());
          chunk.mutable_null_mask_data()[physical >> 3] &= ~(uint8_t{1} << (physical & 7));
        }
      }
    };

    const auto returned = m_scan_context->rows_returned;
    m_scan_imcus[imcu_index]->scan_rows_vectorized(m_scan_context.get(), offsets, no_predicates, projection, collect);
    m_scan_context->rows_returned = returned;
    if (failed || received != end) return HA_ERR_GENERIC;

    start = end;
  }

  RAPID_COUNT(query_late_projection_cells_total, selection.size() * projection.size());
  return 0;
}

// Random access (position / rnd_pos)
row_id_t RapidCursor::position(const unsigned char *) {
  // handler::position() may be called even when the primary-key columns are
  // absent from TABLE::read_set (Duplicate Weedout for SELECT COUNT(*) is one
  // example). Reconstructing the row id from the record is therefore unsafe
  // and also mutates the active index iterator. Every successful row and
  // batch read already records the physical row id, so use that stable value.
  return m_last_returned_rowid;
}

int RapidCursor::rnd_pos(uchar *buff, uchar *pos) {
  row_id_t rowid{0};
  std::memcpy(&rowid, pos, sizeof(row_id_t));

  size_t rows_per_imcu = m_rpd_table->meta().rows_per_imcu;
  for (auto &chunk : m_col_chunks) chunk.clear();
  m_batch_row_ids.clear();

  const auto &proj = projection_columns();
  const size_t imcu_idx = rowid / rows_per_imcu;
  if (imcu_idx >= m_scan_imcus.size()) return HA_ERR_KEY_NOT_FOUND;

  auto imcu = m_scan_imcus[imcu_idx];
  if (!imcu) return HA_ERR_KEY_NOT_FOUND;

  m_single_row_offset[0] = static_cast<uint32_t>(rowid % rows_per_imcu);
  size_t start_cnt{0};
  ColumnChunkRecv receiver{this, proj, m_col_chunks, m_batch_row_ids, start_cnt};
  auto collector = [&](row_id_t rid, const std::vector<const uchar *> &row_data) { receiver.on_row(rid, row_data); };
  imcu->scan_rows_vectorized(m_scan_context.get(), m_single_row_offset, m_scan_predicates, proj, collector);

  if (m_batch_row_ids.empty()) return HA_ERR_KEY_NOT_FOUND;

  m_scan_state.commit_batch(1);
  int status = populate_row_from_chunks(0);
  if (status) return HA_ERR_GENERIC;

  m_last_returned_rowid = m_batch_row_ids[0];
  m_scan_state.advance_row();
  return ShannonBase::SHANNON_SUCCESS;
}

int RapidCursor::locate(row_id_t start_row_id) {
  m_scan_state.seek(start_row_id, m_rpd_table->meta().rows_per_imcu);
  return ShannonBase::SHANNON_SUCCESS;
}

int RapidCursor::index_init(uint keynr, bool sorted) {
  (void)sorted;
  if (!m_rpd_table) return HA_ERR_WRONG_INDEX;

  const auto *index_desc = m_rpd_table->get_art_index_descriptor(keynr);
  auto *index = m_rpd_table->get_index(keynr);
  if (index_desc == nullptr || index == nullptr || !index->initialized()) {
    std::ostringstream oss;
    oss << m_data_source->s->db.str << "." << m_data_source->s->table_name.str << " index not found";
    my_error(ER_SECONDARY_ENGINE_DDL, MYF(0), oss.str().c_str());
    return HA_ERR_KEY_NOT_FOUND;
  }

  m_active_index = static_cast<int8_t>(keynr);
  int ret = init();
  if (ret != ShannonBase::SHANNON_SUCCESS) {
    m_active_index = MAX_KEY;
    return ret;
  }

  if (m_scan_context) m_scan_context->m_extra_info.m_keynr = m_active_index;

  reset_index_runtime_state(false);
  // init() is a no-op on a live cursor, so a re-init (correlated subquery, LATERAL,
  // nested-loop inner side) would inherit the previous pass's OFFSET/LIMIT state.
  m_rows_skipped = 0;
  m_rows_returned = 0;
  m_last_returned_rowid = INVALID_ROW_ID;
  if (!bind_active_index_iterator()) {
    (void)end();
    return HA_ERR_KEY_NOT_FOUND;
  }

  return ShannonBase::SHANNON_SUCCESS;
}

int RapidCursor::index_end() { return end(); }

std::vector<uint32_t> RapidCursor::index_projection(const std::vector<uint32_t> &projection) const {
  auto result = projection;
  const auto *desc = m_rpd_table->get_art_index_descriptor(static_cast<uint>(m_active_index));
  if (desc) {
    for (const auto &part : desc->parts) {
      if (std::find(result.begin(), result.end(), part.field_index) == result.end()) result.push_back(part.field_index);
    }
  }

  return result;
}

bool RapidCursor::visible_index_key_matches(Imcu *imcu, const std::vector<uint32_t> &projection,
                                            const std::vector<const uchar *> &cells, const uchar *key,
                                            size_t key_length) {
  const auto *desc = m_rpd_table->get_art_index_descriptor(static_cast<uint>(m_active_index));
  if (!desc) return false;

  const auto *key_index = m_rpd_table->get_index(desc->key_name);
  if (key_index == nullptr) return false;  // fail closed rather than dereference

  if (!key_index->has_versioned_keys()) return true;

  const auto &meta = m_rpd_table->meta();
  // Each BLOB Field retains its payload pointer until key encoding is done.
  VarlenDataPool::VarlenReadGuard varlen_guard;
  for (size_t i = 0; i < desc->parts.size(); ++i) {
    const uint32 col = desc->parts[i].field_index;
    const auto found = std::find(projection.begin(), projection.end(), col);
    if (found == projection.end()) return false;

    const uchar *cell = cells[found - projection.begin()];
    const size_t width = meta.fields[col].normalized_length;
    auto resolve = [&]() { return Table::resolve_varlen_cell(imcu, col, cell, width, varlen_guard); };
    if (Table::store_cell_to_field(meta, m_data_source->field[col], col, cell, width, resolve)) return false;
  }

  Index::RapidKeyCodec::KeyBuffer visible_key;
  return Index::RapidKeyCodec::EncodeRowKey(*desc, m_data_source->record[0], meta.col_offsets.data(),
                                            meta.null_byte_offsets.data(), meta.null_bitmasks.data(), &visible_key) &&
         visible_key.size() == key_length && std::memcmp(visible_key.data(), key, key_length) == 0;
}

namespace {

bool MysqlKeyPartMapLength(const ArtIndexDescriptor &index_desc, uint64_t keypart_map, uint *key_len) {
  if (key_len == nullptr || keypart_map == 0) return false;

  uint length{0};
  size_t part_no{0};
  while (keypart_map != 0) {
    // MySQL only accepts prefix keypart maps for index_read_map().
    if ((keypart_map & 1ULL) == 0 || part_no >= index_desc.parts.size()) return false;

    length += index_desc.parts[part_no].store_length;
    keypart_map >>= 1;
    ++part_no;
  }

  *key_len = length;
  return length != 0;
}

}  // namespace

// index read.
int RapidCursor::position_index(const uchar *key, uint key_len, ha_rkey_function find_flag, bool *reverse) {
  ut_a(m_active_index != MAX_KEY);
  if (key_len == 0 && key != nullptr) return HA_ERR_WRONG_COMMAND;

  const auto *index_desc =
      m_rpd_table == nullptr ? nullptr : m_rpd_table->get_art_index_descriptor(static_cast<uint>(m_active_index));
  if (index_desc == nullptr) return HA_ERR_WRONG_INDEX;

  const bool ordered = index_desc->supports_ordered_access();
  const bool physical_first = find_flag == HA_READ_KEY_OR_NEXT && key == nullptr && key_len == 0;
  if (!ordered && find_flag != HA_READ_KEY_EXACT && !physical_first) {
    return HA_ERR_WRONG_COMMAND;
  }
  // An equality range is bounded by the key itself, so the HA_READ_KEY_EXACT
  // case below ignores the end range and scans the prefix class. Every other
  // find_flag would have to compare keys, which an exact-only ART cannot do.
  if (!ordered && find_flag != HA_READ_KEY_EXACT && (m_has_start_range || m_has_end_range)) return HA_ERR_WRONG_COMMAND;

  // index_read_map() expands keypart_map to complete store_length bytes. Keep
  // that expanded key_len as the backing-image size, but preserve the original
  // key_range::length as the logical MySQL comparison boundary.
  uint logical_key_len = key_len;
  if (m_has_start_range) {
    uint mapped_key_len{0};
    const bool valid_start = m_start_range_flag == find_flag && m_start_range_length <= index_desc->key_length &&
                             MysqlKeyPartMapLength(*index_desc, m_start_range_keypart_map, &mapped_key_len) &&
                             m_start_range_length <= mapped_key_len && mapped_key_len == key_len;
    if (valid_start) logical_key_len = m_start_range_length;
    clear_start_range();
    if (!valid_start) return HA_ERR_WRONG_COMMAND;
  }

  m_key.clear();
  if (key_len != 0 && !Index::RapidKeyCodec::EncodeSearchKey(*index_desc, key, logical_key_len, key_len, &m_key)) {
    return HA_ERR_WRONG_COMMAND;
  }

  const uchar *start_ptr = m_key.empty() ? nullptr : m_key.data();
  const uint start_len = static_cast<uint>(m_key.size());

  const uchar *end_ptr{nullptr};
  uint end_len{0};
  bool end_incl{false};
  m_end_key.clear();
  // An exact read is bounded by the search key itself, so the end range adds
  // nothing -- and set_end_range() only compiles a key image for an ordered
  // index, so materializing it here would fail closed on an exact-only ART.
  if (find_flag != HA_READ_KEY_EXACT && m_has_end_range && m_end_range_length > 0) {
    uint compare_image_len{0};
    if (!m_end_range_key_complete ||
        !Index::RapidKeyCodec::RequiredSearchImageLength(*index_desc, m_end_range_key.data(), m_end_range_length,
                                                         &compare_image_len) ||
        compare_image_len > m_end_range_storage_length || compare_image_len > m_end_range_key.size() ||
        !Index::RapidKeyCodec::EncodeSearchKey(*index_desc, m_end_range_key.data(), m_end_range_length,
                                               m_end_range_storage_length, &m_end_key)) {
      return HA_ERR_WRONG_COMMAND;
    }
    end_ptr = m_end_key.data();
    end_len = static_cast<uint>(m_end_key.size());
    // MySQL end-range flags map to inclusivity as follows:
    //   HA_READ_BEFORE_KEY  -> strict less-than  (< X): key == X is out of range
    //   HA_READ_AFTER_KEY   -> less-or-equal     (<= X): key == X is in range
    //   HA_READ_KEY_EXACT   -> single key match  (== X)
    end_incl = (m_end_range_flag != HA_READ_BEFORE_KEY);
  }

  if (!m_index_iter) return HA_ERR_INTERNAL_ERROR;

  *reverse = false;
  switch (find_flag) {
    case HA_READ_KEY_EXACT: {  // (=), including a multipart-prefix equality range.
      if (!start_ptr) return HA_ERR_WRONG_COMMAND;

      m_index_iter->init_scan(start_ptr, start_len, true, start_ptr, start_len, true);
    } break;

    case HA_READ_KEY_OR_NEXT: {  // (>=), nullptr means index_first().
      m_index_iter->init_scan(start_ptr, start_len, true, end_ptr, end_len, end_incl);
    } break;

    case HA_READ_AFTER_KEY: {  // (>). For a multipart prefix, skip the whole prefix group.
      if (!start_ptr) return HA_ERR_WRONG_COMMAND;

      m_index_iter->init_scan(start_ptr, start_len, false, end_ptr, end_len, end_incl);
    } break;

    // ReverseIndexRangeScanIterator uses PREFIX_LAST_OR_PREV for a
    // closed upper bound. Missing prefixes must fall back to a predecessor.
    case HA_READ_PREFIX_LAST_OR_PREV:
    case HA_READ_KEY_OR_PREV: {  // (<=), native ART seek_le().
      if (!start_ptr) return HA_ERR_WRONG_COMMAND;

      m_index_iter->init_reverse_scan(nullptr, 0, false, start_ptr, start_len, true);
      *reverse = true;
    } break;

    case HA_READ_BEFORE_KEY: {  // (<), nullptr means index_last().
      m_index_iter->init_reverse_scan(nullptr, 0, false, start_ptr, start_len, false);
      *reverse = true;
    } break;

    case HA_READ_PREFIX_LAST: {
      if (!start_ptr) return HA_ERR_WRONG_COMMAND;
      // [prefix, prefix] plus reverse positioning lands directly on the
      // rightmost physical key/value belonging to the prefix equivalence class.
      m_index_iter->init_reverse_scan(start_ptr, start_len, true, start_ptr, start_len, true);
      *reverse = true;
    } break;

    default:
      return HA_ERR_WRONG_COMMAND;
  }

  m_index_exhausted = false;
  m_index_scan_started = true;
  m_scan_state.commit_batch(0);
  m_scan_state.row_in_batch = 0;
  return ShannonBase::SHANNON_SUCCESS;
}

int RapidCursor::index_seek(const uchar *key, uint key_len, bool reverse) {
  bool direction{false};
  return position_index(key, key_len, reverse ? HA_READ_PREFIX_LAST : HA_READ_KEY_EXACT, &direction);
}

int RapidCursor::index_read(uchar * /*buf*/, const uchar *key, uint key_len, ha_rkey_function find_flag) {
  bool reverse{false};
  const int error = position_index(key, key_len, find_flag, &reverse);
  if (error) return error;

  // Position, then read exactly one row -- the same step index_next() and
  // index_prev() take. The candidate walk, the skip of ART entries whose row
  // the bound ReadView cannot see, and the versioned-key re-check all live in
  // index_row(), so there is one walk rather than one per entry point.
  const int status = index_row(reverse);
  // A positioned read answers "no such key"; only a navigation call reports EOF.
  return status == HA_ERR_END_OF_FILE ? HA_ERR_KEY_NOT_FOUND : status;
}

int RapidCursor::index_row(bool reverse) {
  // One row per call, like ha_innobase::index_next(): the caller drives the
  // loop and stops on HA_ERR_END_OF_FILE. Only the window refill needs a
  // retry, and that lives in index_row_impl().
  if (m_scan_state.row_in_batch >= m_scan_state.batch_size) {
    const int rc = index_row_impl(reverse);
    if (rc != ShannonBase::SHANNON_SUCCESS) return rc;
  }

  const size_t idx = m_scan_state.row_in_batch;
  if (populate_row_from_chunks(idx) != ShannonBase::SHANNON_SUCCESS) return HA_ERR_GENERIC;

  m_last_returned_rowid = m_batch_row_ids[idx];
  m_scan_state.advance_row();
  m_total_rows_scanned.fetch_add(1, std::memory_order_relaxed);
  return ShannonBase::SHANNON_SUCCESS;
}

int RapidCursor::index_row_impl(bool reverse) {
  // index_batch() reports HA_ERR_END_OF_FILE for a window whose every
  // candidate is invisible to the bound ReadView, which is not the end of the
  // index: keep pulling windows until one holds a row or the ART itself is
  // exhausted.
  while (!m_index_exhausted) {
    const int rc = index_batch(reverse);
    if (rc != ShannonBase::SHANNON_SUCCESS && rc != HA_ERR_END_OF_FILE) return rc;

    if (m_scan_state.batch_size > 0) return ShannonBase::SHANNON_SUCCESS;
  }

  return HA_ERR_END_OF_FILE;
}

int RapidCursor::index_next(uchar * /*buf*/) {
  if (!m_index_iter) return HA_ERR_INTERNAL_ERROR;

  return index_row(/*reverse=*/false);
}

int RapidCursor::index_next_batch(size_t batch_size, std::pmr::vector<ShannonBase::Executor::ColumnChunk> &col_chunks,
                                  size_t &read_cnt, bool reverse, bool append, Executor::IndexProbeWindow *probes) {
  read_cnt = 0;
  if (!m_index_iter) return HA_ERR_INTERNAL_ERROR;

  // This path hands over the whole batch, so it must not start part-way
  // through one that index_row() was still draining row by row.
  ut_a(m_scan_state.row_in_batch == 0 || m_scan_state.row_in_batch >= m_scan_state.batch_size);

  // index_init() binds the iterator but leaves it unpositioned, and an ordered
  // whole-index scan has no key to seek to. Start at the end the direction
  // calls for.
  if (probes && probes->ranges) {
    // The worker positioned its own iterator. Resume from the buffered
    // ordinal without repeating the seek on the coordinator's ART cursor.
    m_index_scan_started = true;
    m_index_exhausted = false;
    set_scan_limit(HA_POS_ERROR, 0);
  } else if (!m_index_scan_started) {
    if (reverse)
      m_index_iter->init_reverse_scan(nullptr, 0, false, nullptr, 0, false);
    else
      m_index_iter->init_scan(nullptr, 0, true, nullptr, 0, false);

    m_index_scan_started = true;
    m_index_exhausted = false;
  }

  // OFFSET: the rows already arrive in the query's final order, so the skipped
  // ones are simply the first m_scan_offset of them. An empty projection runs
  // the same predicate and visibility filtering while materializing nothing,
  // so only qualifying rows count against the quota.
  if (m_scan_offset > 0 && m_rows_skipped < m_scan_offset) {
    static const std::vector<uint32_t> kCountOnly;
    while (m_rows_skipped < m_scan_offset) {
      if (m_index_exhausted) return HA_ERR_END_OF_FILE;

      if (QueryKilled(m_scan_context.get())) return HA_ERR_QUERY_INTERRUPTED;

      const int rc = index_batch(reverse, static_cast<size_t>(m_scan_offset - m_rows_skipped), &kCountOnly);
      if (rc != ShannonBase::SHANNON_SUCCESS && rc != HA_ERR_END_OF_FILE) return rc;

      m_rows_skipped += m_scan_state.batch_size;
    }

    m_scan_state.commit_batch(0);
    m_scan_state.row_in_batch = 0;
  }

  // LIMIT: likewise answered by the first rows the index yields. Capping the
  // fill is the point -- otherwise the scan materializes a whole batch to
  // return a handful of rows.
  if (m_scan_limit != HA_POS_ERROR) {
    if (m_rows_returned >= m_scan_limit) return HA_ERR_END_OF_FILE;

    const ha_rows remaining = m_scan_limit - m_rows_returned;
    if (static_cast<ha_rows>(batch_size) > remaining) batch_size = static_cast<size_t>(remaining);
  }

  // The batch is materialized straight into the caller's chunks, so their shape
  // and capacity must hold before any index position is consumed.
  const auto &batch_proj = projection_columns();
  if (col_chunks.size() != m_col_chunks.size()) return HA_ERR_INTERNAL_ERROR;

  if (!append) {
    for (auto &chunk : col_chunks) chunk.clear();
  }
  size_t capacity_rows = batch_size;
  for (uint32_t col : batch_proj) {
    if (col >= col_chunks.size()) return HA_ERR_INTERNAL_ERROR;

    const auto &target = col_chunks[col];
    if (!target.valid() || target.width() != m_rpd_table->meta().fields[col].normalized_length)
      return HA_ERR_INTERNAL_ERROR;

    capacity_rows = std::min(capacity_rows, target.remaining());
  }

  if (capacity_rows == 0) return HA_ERR_GENERIC;

  if (m_scan_state.row_in_batch >= m_scan_state.batch_size) {
    // The cap counts index entries, not surviving rows, so a window whose
    // candidates are all invisible yields nothing without exhausting the
    // index. Keep filling rather than reporting the scan finished.
    for (;;) {
      if (m_index_exhausted) return HA_ERR_END_OF_FILE;

      if (QueryKilled(m_scan_context.get())) return HA_ERR_QUERY_INTERRUPTED;

      const int rc = index_batch(reverse, capacity_rows, nullptr, &col_chunks, probes);
      if (rc == ShannonBase::SHANNON_SUCCESS) break;

      if (rc != HA_ERR_END_OF_FILE) return rc;

      if (m_index_exhausted) return HA_ERR_END_OF_FILE;
    }
  } else {
    // An undrained row-mode batch lives in m_col_chunks and cannot be handed
    // over without a copy; only a failed populate can leave that state behind.
    return HA_ERR_INTERNAL_ERROR;
  }

  if (m_scan_state.batch_size == 0) return HA_ERR_END_OF_FILE;

  // A short batch is normal at the end of the index; only an empty one is EOF.
  read_cnt = m_scan_state.batch_size;
  m_scan_state.commit_batch(0);
  m_scan_state.row_in_batch = 0;
  m_rows_returned += read_cnt;

  return ShannonBase::SHANNON_SUCCESS;
}

int RapidCursor::index_prev(uchar * /*buf*/) {
  if (!m_index_iter) return HA_ERR_INTERNAL_ERROR;

  const auto *index_desc =
      m_rpd_table == nullptr ? nullptr : m_rpd_table->get_art_index_descriptor(static_cast<uint>(m_active_index));
  if (index_desc == nullptr || !index_desc->supports_ordered_access()) return HA_ERR_WRONG_COMMAND;

  return index_row(/*reverse=*/true);
}

template <typename Offset>
static bool AppendPhysicalColumns(Rapid_scan_context &context, size_t start, const Offset *offsets, size_t count,
                                  std::pmr::vector<Executor::ColumnChunk> &chunks,
                                  const std::vector<uint32_t> *projection, size_t span);

int RapidCursor::index_batch(bool reverse, size_t max_rows, const std::vector<uint32_t> *proj_override,
                             std::pmr::vector<Executor::ColumnChunk> *target, Executor::IndexProbeWindow *probes) {
  if (!m_index_iter || !m_scan_context) {
    m_index_exhausted = true;
    return HA_ERR_END_OF_FILE;
  }

  const size_t rows_per_imcu = m_rpd_table->meta().rows_per_imcu;
  const auto &proj = proj_override != nullptr ? *proj_override : projection_columns();

  // The batch path materializes straight into the caller's buffers.
  auto &sink = target != nullptr ? *target : m_col_chunks;
  if (!target) {
    for (auto &chunk : sink) chunk.clear();
  }
  m_batch_row_ids.clear();
  m_scan_state.commit_batch(0);

  size_t received{0};
  ColumnChunkRecv receiver{this, proj, sink, m_batch_row_ids, received};

  // Candidate window: the row-at-a-time callers keep the small default, the batch
  // path gets the size it asked for, capped by kIndexScanMaxBatch and by the sink.
  size_t window =
      max_rows == std::numeric_limits<size_t>::max() ? kIndexScanBatch : std::min(max_rows, kIndexScanMaxBatch);
  if (!proj.empty()) window = std::min(window, ChunkRoom(sink, proj));
  window = std::max<size_t>(window, 1);

  // ART key bytes are only read by the versioned-key re-check.
  const auto *key_desc = m_rpd_table->get_art_index_descriptor(static_cast<uint>(m_active_index));
  const auto *key_index = key_desc != nullptr ? m_rpd_table->get_index(key_desc->key_name) : nullptr;
  // A completed lookup window was checked for versioned keys on both
  // sides of its ART walk. Later updates cannot change its candidate set.
  const bool cached = probes && probes->ranges;
  // A scattered window still amortizes handler setup across keys. Flush
  // each physical run below but keep filling the same output batch. Use
  // the smaller index window to bound the random-access working set.
  if (cached && !probes->clustered) window = std::min(window, kIndexScanBatch);
  const bool need_keys = !cached && key_desc != nullptr && (key_index == nullptr || key_index->has_versioned_keys());
  // Only versioned ART entries need their key rebuilt from the visible row.
  // Ordinary probes can gather exactly the requested columns (none for OFFSET).
  const auto key_projection = need_keys ? index_projection(proj) : std::vector<uint32_t>{};
  const auto &scan_proj = need_keys ? key_projection : proj;
  // The ART walk re-orders rows and re-checks keys per candidate, so this path
  // keeps every column as values.
  receiver.disable_reductions();

  // Offsets of the current same-IMCU run, materialized in one shot on flush.
  auto &run_offsets = m_run_offsets;
  auto &run_keys = m_run_keys;
  run_offsets.clear();
  run_keys.clear();
  run_offsets.reserve(window);
  size_t run_imcu = std::numeric_limits<size_t>::max();
  Imcu *run_imcu_ptr{nullptr};

  auto flush_run = [&]() {
    const size_t first = m_batch_row_ids.size();
    if (!run_offsets.empty() && run_imcu_ptr != nullptr) {
      size_t candidate{0};
      auto collector = [&](row_id_t rid, const std::vector<const uchar *> &row_data) {
        const auto offset = static_cast<uint32_t>(rid % rows_per_imcu);
        while (candidate < run_offsets.size() && run_offsets[candidate] != offset) ++candidate;
        if (candidate == run_offsets.size()) return;

        const size_t cand = candidate++;
        if (!need_keys ||
            visible_index_key_matches(run_imcu_ptr, scan_proj, row_data, run_keys[cand].data(), run_keys[cand].size()))
          receiver.on_row(rid, row_data);
      };
      // A clustered run already follows physical row order. The range scan
      // checks visibility and decodes packed columns a batch at a time.
      // Verify every adjacent offset: an ART run may repeat or skip rowids.
      const bool contiguous =
          run_offsets.size() > 1 &&
          std::adjacent_find(run_offsets.begin(), run_offsets.end(), [](uint32_t previous, uint32_t next) {
            return static_cast<uint64_t>(previous) + 1 != next;
          }) == run_offsets.end();
      if (contiguous) {
        run_imcu_ptr->scan(m_scan_context.get(), run_offsets.front(), run_offsets.size(), m_scan_predicates, scan_proj,
                           collector, SIZE_MAX, [&](size_t start, const uint16_t *offsets, size_t count) {
                             return !need_keys &&
                                    receiver.on_batch(run_imcu_ptr->get_start_row(), start, offsets, count);
                           });
      } else {
        run_imcu_ptr->scan_rows_vectorized(
            m_scan_context.get(), run_offsets, m_scan_predicates, scan_proj, collector,
            [&](const std::vector<row_id_t> &ids) {
              if (need_keys || ids.size() < 2 || receiver.append_failed) return false;
              const auto last = *std::max_element(ids.begin(), ids.end());
              if (last >= run_imcu_ptr->get_row_count() ||
                  !AppendPhysicalColumns(*m_scan_context, 0, ids.data(), ids.size(), sink, &proj, last + 1))
                return false;
              for (auto id : ids) m_batch_row_ids.push_back(run_imcu_ptr->get_start_row() + id);
              received += ids.size();
              candidate += ids.size();
              return true;
            });
      }
    }

    // Visibility and residual predicates may drop candidates. Compact their
    // outer ordinals in the same order as the accepted row IDs.
    if (probes && m_batch_row_ids.size() - first != run_offsets.size()) {
      auto &positions = *probes->positions;
      const size_t base = positions.size() - run_offsets.size();
      size_t candidate = 0;
      for (size_t i = first; i < m_batch_row_ids.size(); ++i) {
        const auto offset = m_batch_row_ids[i] % rows_per_imcu;
        while (candidate < run_offsets.size() && run_offsets[candidate] != offset) ++candidate;
        if (candidate == run_offsets.size()) {
          receiver.append_failed = true;
          break;
        }
        positions[base + i - first] = positions[base + candidate++];
      }
      positions.resize(base + m_batch_row_ids.size() - first);
    }
    run_offsets.clear();
    run_keys.clear();
  };

  const uchar *key{nullptr};
  uint32_t key_len{0};
  row_id_t rowid{INVALID_ROW_ID};
  // Never hold the tree lock while flushing an IMCU run. Keep each lock
  // interval bounded even for a long ordered index scan.
  auto *art = need_keys ? nullptr : dynamic_cast<Index::Art_Iterator *>(m_index_iter.get());
  std::array<row_id_t, 128> ids;
  size_t next{0}, available{0};
  for (size_t seen = 0; seen < window; ++seen) {
    if (cached) {
      const auto &ranges = *probes->ranges;
      while (probes->offset == ranges[probes->next].count) {
        m_index_exhausted = true;
        if (probes->next + 1 == probes->count) break;
        ++probes->next;
        ++probes->extra_seeks;
        probes->offset = 0;
      }
      const auto &range = ranges[probes->next];
      if (probes->offset == range.count) break;
      rowid = range.ids[probes->offset++];
      m_index_exhausted = probes->offset == range.count;
      if (probes->values && range.value_offset != SIZE_MAX) {
        // Worker slices complete out of order. A cursor-only range can
        // precede a buffered one, including on the same IMCU.
        if (!run_offsets.empty()) flush_run();
        // Workers have already resolved visibility and copied each projected
        // cell under the IMCU read lock. Drain in probe order, even if the
        // consumer requested only a prefix of this key.
        const auto *src = probes->values + range.value_offset + (probes->offset - 1) * probes->stride;
        const auto *mask = src;
        if (!(mask[0] & 1)) continue;
        src += Executor::IndexProbeWindow::MaskBytes(proj.size());
        auto &cells = m_scan_context->row_buffer;
        cells.resize(proj.size());
        for (size_t col = 0; col < proj.size(); ++col) {
          const bool is_null = mask[(col + 1) / 8] & (1u << ((col + 1) % 8));
          cells[col] = is_null ? nullptr : src;
          src += receiver.projection_lengths[col];
        }
        probes->positions->push_back(static_cast<uint32_t>(probes->next));
        receiver.on_row(rowid, cells);
        continue;
      }
    } else if (art) {
      // Keep a physical run open across adjacent equality ranges. Only
      // ordinary ART entries can be combined without retaining per-key images.
      while (next == available) {
        if (m_index_exhausted) {
          if (!probes) break;
          while (probes->next + 1 < probes->count) {
            ++probes->next;
            const size_t row = probes->physical_row();
            if (probes->keys->nullable_fast(row)) continue;
            if (QueryKilled(m_scan_context.get())) return HA_ERR_QUERY_INTERRUPTED;
            const int error = index_seek(probes->keys->data_fast(row), probes->keys->width(), false);
            if (error) return error;
            ++probes->extra_seeks;
            break;
          }
          if (m_index_exhausted) break;
        }
        const size_t requested = std::min(ids.size(), window - seen);
        available = art->read_rowids(ids.data(), requested, reverse);
        next = 0;
        if (available < requested) m_index_exhausted = true;
      }
      if (next == available) break;
      rowid = ids[next++];
    } else if (!(reverse ? m_index_iter->prev(&key, &key_len, &rowid) : m_index_iter->next(&key, &key_len, &rowid))) {
      m_index_exhausted = true;
      break;
    }

    if (rowid == INVALID_ROW_ID) continue;

    const size_t imcu_idx = static_cast<size_t>(rowid / rows_per_imcu);
    if (imcu_idx != run_imcu) {
      flush_run();
      run_imcu = imcu_idx;
      run_imcu_ptr = (imcu_idx < m_scan_imcus.size()) ? m_scan_imcus[imcu_idx].get() : nullptr;
    }

    if (run_imcu_ptr != nullptr) {
      run_offsets.push_back(static_cast<uint32_t>(rowid % rows_per_imcu));
      if (probes) probes->positions->push_back(static_cast<uint32_t>(probes->next));
      if (need_keys) run_keys.emplace_back(key, key + key_len);
    }
  }

  flush_run();

  if (receiver.append_failed) {
    // Candidates were consumed from the iterator but could not be stored.
    m_batch_row_ids.clear();
    m_scan_state.commit_batch(0);
    return HA_ERR_INTERNAL_ERROR;
  }

  m_scan_state.commit_batch(m_batch_row_ids.size());
  return m_batch_row_ids.empty() ? HA_ERR_END_OF_FILE : ShannonBase::SHANNON_SUCCESS;
}

row_id_t RapidCursor::find(uchar *buf) {
  // Not implemented.  Returning INVALID_ROW_ID (rather than a valid-looking 0)
  // keeps an unsupported operation from masquerading as a successful lookup.
  (void)buf;
  return INVALID_ROW_ID;
}

template <typename Offset>
static bool AppendPhysicalColumns(Rapid_scan_context &context, size_t start, const Offset *offsets, size_t count,
                                  std::pmr::vector<Executor::ColumnChunk> &chunks,
                                  const std::vector<uint32_t> *projection, size_t span) {
  // Validate the entire projection before writing. Versions need snapshot
  // resolution, and a pooled slot is a reference rather than its payload.
  if (count == 0) return true;

  if (context.proj_cus.size() != (projection ? projection->size() : chunks.size())) return false;

  auto target = [&](size_t i) -> Executor::ColumnChunk & { return chunks[projection ? (*projection)[i] : i]; };
  for (size_t i = 0; i < context.proj_cus.size(); ++i) {
    if (projection && (*projection)[i] >= chunks.size()) return false;

    const CU *cu = context.proj_cus[i];
    const auto &chunk = target(i);
    if (!cu || !chunk.valid() || chunk.varlen_capable() || chunk.remaining() < count ||
        chunk.width() != cu->get_normalized_length() || cu->has_version_in_range(start, span) ||
        (!context.packed_widths[i] && cu->is_bitpacked()))
      return false;

    context.row_buffer[i] = context.packed_widths[i] ? context.packed_scratch[i].data() : cu->get_data_address(start);
    if (!context.row_buffer[i]) return false;
  }

  // A nearly full selection often has just a few holes. Discover runs
  // once for all projected columns. Arbitrary index order and fragmented
  // selections can always fall back to the exact-width gather below.
  std::array<size_t, 64> ends;
  size_t runs = 0;
  if (offsets && count >= 16 && span >= count && span - count <= count / 16) {
    for (size_t i = 1; i < count; ++i) {
      if (offsets[i] == offsets[i - 1] + 1) continue;
      if (runs == ends.size() - 1) {
        runs = ends.size();
        break;
      }
      ends[runs++] = i;
    }
    if (runs < ends.size() && runs + 1 <= count / 16)
      ends[runs++] = count;
    else
      runs = 0;
  }

  for (size_t i = 0; i < context.proj_cus.size(); ++i) {
    auto &chunk = target(i);
    const size_t width = chunk.width();
    const uchar *src = context.row_buffer[i];
    uchar *dst = chunk.mutable_data_base() + chunk.size() * width;
    if (!offsets) {
      std::memcpy(dst, src, count * width);
    } else if (runs) {
      size_t begin = 0;
      for (size_t run = 0; run < runs; ++run) {
        std::memcpy(dst + begin * width, src + offsets[begin] * width, (ends[run] - begin) * width);
        begin = ends[run];
      }
    } else {
      // Dispatch once per selected column. DATE and packed DECIMAL slots
      // need exact-width loads even at the end of the CU.
      const auto gather = [&]<size_t Width>() {
        const size_t bytes = Width ? Width : width;
        for (size_t j = 0; j < count; ++j) std::memcpy(dst + j * bytes, src + offsets[j] * bytes, bytes);
      };
      switch (width) {
        case 1:
          gather.template operator()<1>();
          break;
        case 2:
          gather.template operator()<2>();
          break;
        case 3:
          gather.template operator()<3>();
          break;
        case 4:
          gather.template operator()<4>();
          break;
        case 7:
          gather.template operator()<7>();
          break;
        case 8:
          gather.template operator()<8>();
          break;
        case 16:
          gather.template operator()<16>();
          break;
        default:
          gather.template operator()<0>();
      }
    }
    // clear() reuses the bitmap. Preserve earlier rows in the first byte.
    auto *bits = chunk.mutable_null_mask_data();
    const size_t first = chunk.size();
    const size_t end = first + count;
    const auto *nulls = context.proj_null_masks[i];
    if (nulls && nulls->data && !offsets && ((first | start | count) & 7) == 0 && start + count <= nulls->rows) {
      std::memcpy(bits + first / 8, nulls->data + start / 8, count / 8);
      chunk.resize(end);
      continue;
    }
    if (first & 7) bits[first >> 3] &= static_cast<uint8_t>((1u << (first & 7)) - 1);
    std::memset(bits + (first + 7) / 8, 0, (end + 7) / 8 - (first + 7) / 8);
    if (nulls && nulls->data) {
      for (size_t j = 0; j < count; ++j) {
        const size_t row = start + (offsets ? offsets[j] : j);
        if (row < nulls->rows && Utils::Util::bit_array_get_fast(nulls->data, row))
          bits[(first + j) >> 3] |= static_cast<uint8_t>(1u << ((first + j) & 7));
      }
    }
    chunk.resize(end);
  }

  return true;
}

bool AppendScanColumns(Rapid_scan_context &context, size_t start, const uint16_t *offsets, size_t count,
                       std::pmr::vector<Executor::ColumnChunk> &chunks, const std::vector<uint32_t> *projection) {
  if (count == 0) return true;

  return AppendPhysicalColumns(context, start, offsets, count, chunks, projection,
                               offsets ? offsets[count - 1] + 1 : count);
}

template <typename Reciever>
size_t RapidCursor::scan_batch_internal(size_t batch_size, const std::vector<uint32_t> &projection_cols, Reciever &recv,
                                        const std::vector<std::unique_ptr<Predicate>> *join_range) {
  auto &st = m_scan_state;
  size_t remaining = batch_size;

  recv.on_batch_begin();

  while (st.curr_imcu_idx < m_scan_imcus.size() && remaining > 0 && recv.accept_more()) {
    // A selective predicate can walk the whole table inside one batch, so honour
    // KILL / max_execution_time here.
    if (m_scan_context && m_scan_context->m_thd && m_scan_context->m_thd->killed) break;

    auto imcu = m_scan_imcus[st.curr_imcu_idx];
    if (!imcu) {
      st.curr_imcu_idx++;
      st.curr_imcu_offset = 0;
      continue;
    }

    // Storage Index pruning
    if (join_range || (m_use_storage_index && !m_scan_predicates.empty())) {
      std::lock_guard<std::mutex> lock(m_predicate_mutex);
      if ((join_range && imcu->can_skip_imcu(*join_range)) ||
          (m_use_storage_index && !m_scan_predicates.empty() && imcu->can_skip_imcu(m_scan_predicates))) {
        // The zone map proved this IMCU unsatisfiable: no row of it is read.
        RAPID_COUNT(query_storage_index_skipped_imcus_total, 1);
        st.curr_imcu_idx++;
        st.curr_imcu_offset = 0;
        continue;
      }
    }

    auto collector_func = [&](row_id_t rowid, const std::vector<const uchar *> &row_data) {
      recv.on_row(rowid, row_data);
    };
    const size_t imcu_rows = imcu->get_row_count();
    // scan()'s limit is a physical range; the output quota travels as max_emitted.
    const size_t physical_range = imcu_rows - std::min(st.curr_imcu_offset, imcu_rows);
    size_t rows_before = recv.rows_received();
    auto collect_batch = [&](size_t start, const uint16_t *offsets, size_t count) {
      if constexpr (std::is_same_v<Reciever, ColumnChunkRecv>) {
        return recv.on_batch(imcu->get_start_row(), start, offsets, count);
      }

      return false;
    };
    size_t rows_examined = imcu->scan(m_scan_context.get(), st.curr_imcu_offset, physical_range, m_scan_predicates,
                                      projection_cols, collector_func, remaining, collect_batch);
    size_t rows_returned = recv.rows_received() - rows_before;

    // Quota tracking uses rows actually returned (callback → on_row).
    remaining -= std::min(remaining, rows_returned);
    // Row-index accounting uses rows examined (all rows the scan touched).
    st.curr_row_idx.fetch_add(rows_examined, std::memory_order_release);

    if (st.curr_imcu_offset + rows_examined >= imcu_rows) {
      st.curr_imcu_idx++;
      st.curr_imcu_offset = 0;
    } else {
      st.curr_imcu_offset += rows_examined;
      if (remaining == 0) break;  // If we got what we needed, break
    }
  }

  if (st.curr_imcu_idx >= m_scan_imcus.size()) {
    st.exhausted.store(true, std::memory_order_release);
  }

  recv.on_batch_end();
  return batch_size - remaining;
}

ColumnChunkRecv::ColumnChunkRecv(RapidCursor *c, const std::vector<uint32_t> &proj,
                                 std::pmr::vector<Executor::ColumnChunk> &ch, std::vector<row_id_t> &ids, size_t &cnt)
    : cursor(c),
      projection_cols(proj),
      chunks(ch),
      row_ids(ids),
      read_cnt(cnt),
      projection_lengths(c->m_recv_projection_lengths),
      reduced_cols(c->m_recv_reduced_cols),
      effective_proj(c->m_recv_effective_proj),
      effective_lengths(c->m_recv_effective_lengths),
      reduced_cus(c->m_recv_reduced_cus) {
  projection_lengths.clear();
  reduced_cols.clear();
  effective_proj.clear();
  effective_lengths.clear();
  reduced_cus.clear();
  // Resolve each projected column's storage width once instead of re-indexing
  // the table metadata for every column of every row.
  projection_lengths.reserve(proj.size());
  const auto &fields = c->table()->meta().fields;
  for (uint32_t col : proj) projection_lengths.push_back(col < fields.size() ? fields[col].normalized_length : 0);

  // A chunk that asked for a reduction carries no values, so the scan must not
  // produce them: leave the column out of the projection the scan walks.
  for (size_t idx = 0; idx < proj.size(); ++idx) {
    if (proj[idx] < chunks.size() && chunks[proj[idx]].reduce_mask() != 0) reduced_cols.push_back(proj[idx]);
  }

  finalize_projection();
}

void ColumnChunkRecv::drop_reduction(uint32_t col) {
  reduced_cols.erase(std::remove(reduced_cols.begin(), reduced_cols.end(), col), reduced_cols.end());
  if (col < chunks.size()) chunks[col].set_reduce_mask(0);
}

void ColumnChunkRecv::finalize_projection() {
  effective_proj.clear();
  effective_lengths.clear();
  for (size_t idx = 0; idx < projection_cols.size(); ++idx) {
    const uint32_t col = projection_cols[idx];
    if (std::find(reduced_cols.begin(), reduced_cols.end(), col) != reduced_cols.end()) continue;

    effective_proj.push_back(col);
    effective_lengths.push_back(projection_lengths[idx]);
  }
}

bool ColumnChunkRecv::on_batch(row_id_t base, size_t start, const uint16_t *offsets, size_t count) {
  if (can_reduction() || append_failed ||
      !AppendScanColumns(*cursor->m_scan_context, start, offsets, count, chunks, &effective_proj))
    return false;

  for (size_t i = 0; i < count; ++i) row_ids.push_back(base + start + (offsets ? offsets[i] : i));
  read_cnt += count;
  return true;
}

void ColumnChunkRecv::on_row(row_id_t rowid, const std::vector<const uchar *> &row_data) {
  if (append_failed) return;
  // Check every target column first: a mid-row failure would leave the chunks
  // with different row counts.
  for (size_t idx = 0; idx < effective_proj.size(); ++idx) {
    const auto col_idx = effective_proj[idx];
    if (col_idx >= chunks.size()) continue;

    auto &chunk = chunks[col_idx];
    if (!chunk.valid() || chunk.full()) {
      append_failed = true;
      return;
    }
  }

  for (size_t idx = 0; idx < effective_proj.size(); ++idx) {
    const auto col_idx = effective_proj[idx];
    if (col_idx >= chunks.size()) continue;

    auto &chunk = chunks[col_idx];
    const uchar *value = row_data[idx];
    if (chunk.varlen_capable()) {
      if (value == nullptr) {
        if (!chunk.add_varlen(nullptr, 0, true)) {
          append_failed = true;
          return;
        }

        continue;
      }

      if (cursor == nullptr) {
        append_failed = true;
        return;
      }

      if (cached_row_imcu == nullptr || rowid < cached_row_begin || rowid >= cached_row_end) {
        cached_row_imcu = nullptr;
        for (const auto &imcu : cursor->m_scan_imcus) {
          if (!imcu) continue;

          const auto start = imcu->get_start_row();
          const auto end = start + imcu->get_capacity();
          if (rowid < start || rowid >= end) continue;

          cached_row_imcu = imcu.get();
          cached_row_begin = start;
          cached_row_end = end;
          break;
        }
      }

      CU *cu = cached_row_imcu != nullptr ? cached_row_imcu->get_cu(col_idx) : nullptr;
      if (cu == nullptr ||
          !cu->visit_varlen_cell(value, cursor->m_recv_varlen_scratch, [&](const uchar *payload, size_t payload_len) {
            return chunk.add_varlen(payload, payload_len, false);
          })) {
        append_failed = true;
        return;
      }
      continue;
    }

    if (!chunk.add(value, effective_lengths[idx], value == nullptr)) {
      append_failed = true;
      return;
    }
  }

  // Reduced columns have no value in this row: accumulate the code instead.
  if (!reduced_cols.empty()) {
    if (!cache_valid || rowid < cached_begin || rowid >= cached_end) {
      const size_t per_imcu = cursor != nullptr ? cursor->rows_per_imcu() : 0;
      if (per_imcu == 0) {
        reduction_gap = true;
        return;
      }

      cached_begin = static_cast<row_id_t>(rowid / per_imcu) * per_imcu;
      cached_end = cached_begin + static_cast<row_id_t>(per_imcu);
      cache_valid = true;
      reduced_cus.clear();
      for (uint32_t col : reduced_cols) {
        CU *cu = cursor->reduce_column_cu(col, rowid);
        if (cu == nullptr) {
          // The column was unpacked after the batch was prepared. Report it
          // instead of answering with a reduction that misses this row.
          reduction_gap = true;
          return;
        }

        reduced_cus.push_back(cu);
      }
    }

    for (size_t idx = 0; idx < reduced_cols.size(); ++idx) {
      Executor::ColumnChunk &chunk = chunks[reduced_cols[idx]];
      if (!reduced_cus[idx]->reduce_packed_row(rowid - cached_begin, chunk.mutable_reduction())) {
        reduction_gap = true;
        return;
      }

      ++chunk.mutable_reduction().rows;
    }
  }

  row_ids.push_back(rowid);
  ++read_cnt;
}
}  // namespace Imcs
}  // namespace ShannonBase
