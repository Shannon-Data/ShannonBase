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

   The fundmental code for imcs.
*/
#include "storage/rapid_engine/executor/iterators/nested_loop_iterator.h"
#include "storage/rapid_engine/executor/iterators/filter_iterator.h"

#include <cmath>
#include <utility>

#include "sql/item.h"
#include "sql/iterators/timing_iterator.h"
#include "sql/join_optimizer/access_path.h"
#include "sql/join_optimizer/walk_access_paths.h"
#include "sql/opt_trace.h"
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/cost/cost.h"
#include "storage/rapid_engine/executor/iterators/materialize_iterator.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/optimizer/utils.h"
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
bool VectorizedNestedLoopIterator::CanVectorize(AccessPath *path) {
  bool supported = path && path->type == AccessPath::NESTED_LOOP_JOIN;
  if (!supported) return false;

  const JoinType type = path->nested_loop_join().join_type;
  if (type != JoinType::INNER && type != JoinType::OUTER && type != JoinType::SEMI && type != JoinType::ANTI)
    return false;

  size_t tables{0};
  WalkTablesUnderAccessPath(
      path,
      [&](TABLE *table) {
        // Partition_helper rows are native, so price that boundary up front.
        if (!table || !table->s || !table->read_set || table->part_info != nullptr || ++tables > 64) {
          supported = false;
          return false;
        }

        for (uint i = 0; i < table->s->fields; ++i) {
          if (!bitmap_is_set(table->read_set, i)) continue;

          Field *field = table->field[i];
          if (!field || Utils::Util::is_off_page(field) ||
              (Utils::Util::normalized_length(field) != field->pack_length() && !RecordDictionary(field) &&
               Utils::Decimal::WidthForField(field) == 0))
            supported = false;
          // A four-byte CHAR/VARCHAR still holds SQL bytes, not a dictionary ID.
          if (field && Utils::Util::is_string(field->type()) && field->real_type() != MYSQL_TYPE_ENUM &&
              field->real_type() != MYSQL_TYPE_SET && !RecordDictionary(field))
            supported = false;
        }

        return false;
      },
      true);
  return supported;
}

bool SelectVectorizedNestedLoop(THD *thd, AccessPath *path, bool batch_consumer) {
  if (!thd || !VectorizedNestedLoopIterator::CanVectorize(path)) return false;

  bool force{false};

  DBUG_EXECUTE_IF("rapid_disable_vectorized_nlj", { return false; });

  DBUG_EXECUTE_IF("rapid_force_vectorized_nlj", { force = true; });

  if (!batch_consumer && !force) return false;

  double columns{0}, strings{0}, width{0}, record_width{0};
  WalkTablesUnderAccessPath(
      path,
      [&](TABLE *table) {
        record_width += table->s->null_bytes + 1;
        for (uint i = 0; i < table->s->fields; ++i) {
          if (!bitmap_is_set(table->read_set, i)) continue;

          const Field *field = table->field[i];
          ++columns;
          width += Utils::Util::normalized_length(field);
          record_width += field->pack_length();
          strings += RecordDictionary(field) != nullptr;
        }

        return false;
      },
      true);
  using NestedLoopBatchEstimator = ShannonBase::Optimizer::RpdCostEstimator::NestedLoopBatchEstimator;
  using ShannonBase::Optimizer::RapidCostConstants;
  const double budget = std::min<size_t>(Optimizer::Utils::hash_join_memory_budget(thd), 2 * SHANNON_MB);
  auto work = NestedLoopBatchEstimator::estimate(
      path->num_output_rows(), columns, strings, width, record_width, budget, RapidCostConstants::kHashBuildPerRow,
      RapidCostConstants::kVectorDecompCostPerCell, RapidCostConstants::kHashLookupPerRow,
      RapidCostConstants::kArtRangeSetupCost, RapidCostConstants::kHashBuildCopyPerByte);
  // A sorted semijoin consumes the entire outer stream even when few
  // probes match. Price the scalar sort-to-record boundary on rejected
  // probes as well as the rows emitted to the aggregate.
  const auto &loop = path->nested_loop_join();
  if (work.valid && loop.join_type == JoinType::SEMI && loop.outer->type == AccessPath::SORT &&
      loop.outer->num_output_rows() > path->num_output_rows())
    work.scalar += (loop.outer->num_output_rows() - path->num_output_rows()) * RapidCostConstants::kHashBuildPerRow;

  const bool selected = force || work.choose_batches();
  Opt_trace_object trace(&thd->opt_trace, "rapid_nested_loop_transport");
  trace.add("batch_consumer", batch_consumer)
      .add("estimates_valid", work.valid)
      .add("output_rows", path->num_output_rows())
      .add("projected_columns", columns)
      .add("dictionary_columns", strings)
      .add("retained_bytes", work.retained_bytes)
      .add("budget_bytes", budget)
      .add("scalar_cost", work.scalar)
      .add("batch_cost", work.batches)
      .add("chosen_batches", selected)
      .add("forced_for_test", force);
  return selected;
}

namespace detail {
bool BatchNestedLoop::Init() {
  if (m_pfs) m_inner->EndPSIBatchModeIfStarted();
  m_skip_outer_init = false;
  m_enabled = false;
  m_outer_pos = m_outer_rows = m_inner_pos = m_inner_rows = 0;
  m_outer_eof = m_inner_eof = m_probe = m_found = m_outer_bound = false;
  m_output_nulls.clear();
  m_inner_block->clear();
  m_inner_block_rows = 0;
  m_inner_block_bytes = 0;
  m_inner_active = nullptr;
  m_window_active = false;
  m_outer_batch = dynamic_cast<BatchReadable *>(m_outer->real_iterator());
  m_inner_batch = dynamic_cast<BatchReadable *>(m_inner->real_iterator());

  const auto trace_mode = [&](const char *mode, const char *reason) {
    if (!thd()->opt_trace.is_started()) return;
    Opt_trace_object wrapper(&thd()->opt_trace);
    Opt_trace_object trace(&thd()->opt_trace, "rapid_nested_loop_init");
    trace.add_alnum("mode", mode).add_alnum("reason", reason).add("serial_lookup", m_serial_lookup);
  };
  const auto fallback = [&](const char *reason) {
    trace_mode("native", reason);
    return m_native.Init();
  };

  // The inner side is initialized per outer row; its SupportsBatchRead() is
  // checked then, so nothing may consume input before that.
  if (m_outer_tables.tables().empty() || m_inner_tables.tables().empty() || !m_outer_batch || !m_inner_batch)
    return fallback("non_batch_input");

  if (m_outer->Init()) return true;

  // A native fallback must reuse this execution, including its Init() side effects.
  m_skip_outer_init = true;
  if (!m_outer_batch->SupportsBatchRead()) return fallback("outer_batch_unavailable");

  for (const auto &entry : m_outer_tables.tables()) {
    if (entry.table->is_nullable() && !m_outer_batch->PreservesBatchNullRows()) return fallback("outer_null_rows");
  }

  for (const auto &entry : m_inner_tables.tables()) {
    if (entry.table->is_nullable() && !m_inner_batch->PreservesBatchNullRows()) return fallback("inner_null_rows");
  }

  if (!m_reservation) return AllocationError("Rapid batch nested loop workspace allocation failed");

  size_t width{32}, decode{0};
  for (const auto &entry : m_tables.tables()) {
    for (const auto &column : entry.columns) {
      width += Utils::Util::normalized_length(column.field) + 1;
      decode = std::max(decode, static_cast<size_t>(column.field->pack_length()));
    }
  }

  m_capacity = SelectBatchRows(width, m_reservation.bytes(), 4);
  // A parallel inner lookup can gather several batches per dispatch.
  // Keep space for both keys and expanding results in cache (only keys
  // for EQ_REF), retaining the four-buffer and two-range memory bound.
  auto *record = dynamic_cast<VectorizedRecordIterator *>(m_inner_batch);
  const double fanout = m_type == JoinType::INNER && record ? record->LookupFanout() : -1.0;
  if ((m_inner_single_row || fanout > 1.0) && Parallel::MaxThreads(thd()) > 1) {
    const size_t bytes = m_reservation.bytes();
    const size_t cache_rows = SelectBatchRows(width, bytes, m_inner_single_row ? 1 : 2);
    const size_t range_rows = IndexProbeWindow::RangeRows(m_inner_single_row, fanout);
    const size_t key_bytes = 4 * width + 2 * (sizeof(IndexProbeWindow::Range) + range_rows * sizeof(row_id_t));
    const size_t window = std::min({Parallel::ParallelSource::kBatchRows, cache_rows, bytes / key_bytes});
    if (m_inner_single_row) {
      m_capacity = std::max(m_capacity, window);
    } else if (window > m_capacity && fanout < range_rows) {
      // Enlarging just the RowID window can leave the first gather too
      // little space and force a cursor replay. Request idle memory for
      // projected matches first. Keep the original size on refusal.
      size_t inner_bytes = 1;
      for (const auto &entry : m_inner_tables.tables()) {
        for (const auto &column : entry.columns) inner_bytes += Utils::Util::normalized_length(column.field) + 1;
      }
      const size_t want = window * (key_bytes + static_cast<size_t>(std::ceil(fanout)) * inner_bytes);
      m_memory.set_limit(ResMgmt::grow_query_memory(m_reservation, ResMgmt::QueryMemoryOperator::kNestedLoop, want));
      if (m_memory.limit() >= want) m_capacity = window;
    }
  }
  if (m_capacity == 0) return AllocationError("Rapid batch nested loop row exceeds its workspace");

  if (!Prepare(m_outer_tables, m_outer_chunks) || !Prepare(m_inner_tables, m_inner_chunks) ||
      !ShannonBase::Utils::Reserve(m_outer_nulls, m_capacity) ||
      !ShannonBase::Utils::Reserve(m_inner_nulls, m_capacity) ||
      !ShannonBase::Utils::Reserve(m_output_nulls, m_capacity) || !ShannonBase::Utils::Reserve(m_decode, decode))
    return AllocationError("Rapid batch nested loop buffers allocation failed");

  m_decode.resize(decode);
  trace_mode("batch", "eligible");
  m_enabled = true;
  return false;
}

bool BatchNestedLoop::SupportsBatchRead() const { return m_enabled; }

bool BatchNestedLoop::PreservesBatchNullRows() const { return true; }

int BatchNestedLoop::Read() { return m_native.Read(); }

void BatchNestedLoop::SetNullRowFlag(bool value) {
  m_outer->SetNullRowFlag(value);
  m_inner->SetNullRowFlag(value);
}

void BatchNestedLoop::UnlockRow() {
  if (m_enabled)
    m_inner->UnlockRow();
  else
    m_native.UnlockRow();
}

void BatchNestedLoop::EndPSIBatchModeIfStarted() {
  m_outer->EndPSIBatchModeIfStarted();
  m_inner->EndPSIBatchModeIfStarted();
}

bool BatchNestedLoop::PushbackBatchTail(const std::pmr::vector<ColumnChunk> &, size_t, size_t) { return true; }

bool BatchNestedLoop::BatchNullRow(TABLE *table, size_t row) const {
  size_t bit{0};
  for (const auto &entry : m_tables.tables()) {
    if (entry.table == table) return row < m_output_nulls.size() && (m_output_nulls[row] & (uint64_t{1} << bit));
    ++bit;
  }

  return false;
}

int BatchNestedLoop::ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  const int result = ReadBatchImpl(chunks, capacity, rows);
  if (result != 0 && result != HA_ERR_END_OF_FILE) EndPSIBatchModeIfStarted();
  return result;
}

int BatchNestedLoop::ReadBatchImpl(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  rows = 0;
  m_output_nulls.clear();
  capacity = std::min(capacity, m_capacity);
  if (capacity == 0) return 0;
  // Consumers may change their projection between calls, so bind by Field
  // identity once per batch and store indices, never pointers.
  m_output_columns.clear();
  m_outer_bound = false;
  if (!ShannonBase::Utils::Reserve(m_output_columns, chunks.size()))
    return AllocationError("Rapid nested loop output mapping allocation failed");

  for (size_t target = 0; target < chunks.size(); ++target) {
    if (!chunks[target].valid()) continue;

    bool found{false};
    for (bool inner : {false, true}) {
      const auto &source = inner ? m_inner_chunks : m_outer_chunks;
      for (size_t col = 0; col < source.size(); ++col) {
        if (source[col].source_field() != chunks[target].source_field()) continue;

        m_output_columns.push_back({target, col, inner});
        found = true;
        break;
      }

      if (found) break;
    }

    if (!found) return 1;
  }
  while (rows < capacity) {
    if (thd()->killed) {
      thd()->send_kill_message();
      return 1;
    }

    // Start probing the next outer row: bind it, then re-init the inner side.
    if (!m_probe) {
      if (m_outer_pos == m_outer_rows) {
        if (m_outer_eof) return HA_ERR_END_OF_FILE;

        const int error =
            Fetch(m_outer_batch, m_outer_chunks, m_outer_selection, m_outer_nulls, m_outer_rows, m_outer_eof);
        if (error) return error;

        m_outer_pos = 0;
        if (!m_outer_rows) return HA_ERR_END_OF_FILE;
      }

      if (BindOuter()) return 1;

      m_outer_bound = true;

      m_inner->SetNullRowFlag(false);
      if (m_pfs) m_inner->StartPSIBatchMode();
      if (m_inner->Init()) return 1;

      m_inner_active = m_inner_batch->SupportsBatchRead() ? m_inner_batch : nullptr;
      StartLookupWindow();
      if (thd()->is_error()) return 1;
      m_inner_pos = m_inner_rows = 0;
      m_inner_eof = m_found = false;
      m_probe = true;
    }

    if (m_inner_pos == m_inner_rows && !m_inner_eof) {
      // A consumer may overwrite every TABLE buffer after each output batch.
      if (!m_outer_bound && !m_window_active) {
        if (BindOuter()) return 1;

        m_outer_bound = true;
      }

      const int error = m_inner_active ? Fetch(m_inner_active, m_inner_chunks, m_inner_selection, m_inner_nulls,
                                               m_inner_rows, m_inner_eof)
                                       : FetchInnerRows();
      if (error) return error;

      m_inner_pos = 0;
    }

    if (m_inner_pos == m_inner_rows || (m_window_active && m_probe_positions[CurrentInnerRow()] != m_outer_pos)) {
      const bool complement = (m_type == JoinType::OUTER && !m_found) || m_type == JoinType::ANTI;
      if (complement && !Emit(chunks, true)) return 1;

      if (m_window_active && m_outer_pos + 1 < m_outer_rows) {
        ++m_outer_pos;
        m_found = false;
      } else {
        FinishProbe();
      }
      if (complement) ++rows;
      continue;
    }

    m_found = true;
    if (m_type == JoinType::ANTI) {
      FinishProbe();
      continue;
    }
    // Consume a lookup's matching run column by column. A partial output
    // batch resumes at the next logical match of this same outer row.
    size_t count = std::min(capacity - rows, m_inner_rows - m_inner_pos);
    // An inner window needs no complements for skipped outer keys. Gather
    // the outer positions once and copy the inner columns across key
    // boundaries, even when a consumer drains only part of the window.
    const bool across_keys = m_window_active && m_type == JoinType::INNER && !m_inner_single_row;
    if (across_keys) {
      count = std::min(count, Parallel::ParallelSource::kBatchRows);
    } else if (m_window_active) {
      size_t run = 1;
      while (run < count) {
        const size_t pos = m_inner_pos + run;
        if (m_probe_positions[m_inner_selection.empty() ? pos : m_inner_selection[pos]] != m_outer_pos) break;
        ++run;
      }
      count = run;
    }

    if (count > 1 && !m_inner_single_row && m_type != JoinType::SEMI) {
      const size_t outer = CurrentOuterRow();
      uint32_t positions[Parallel::ParallelSource::kBatchRows];
      if (across_keys) {
        for (size_t i = 0; i < count; ++i) {
          const size_t pos = m_inner_pos + i;
          const size_t logical = m_probe_positions[m_inner_selection.empty() ? pos : m_inner_selection[pos]];
          if (logical >= m_outer_rows) return 1;
          positions[i] = m_outer_selection.empty() ? logical : m_outer_selection[logical];
          m_output_nulls.push_back(m_outer_nulls[logical] | m_inner_nulls[pos]);
          m_outer_pos = logical;
        }
      }
      for (const auto &column : m_output_columns) {
        auto &target = chunks[column.target];
        if (column.inner) {
          const auto &source = m_inner_chunks[column.source];
          if (m_inner_selection.empty()) {
            if (!target.append_range_from(source, m_inner_pos, count)) return 1;
          } else if (!target.append_rows_from(source, m_inner_selection.data() + m_inner_pos, count)) {
            return 1;
          }
        } else if (across_keys) {
          if (!target.append_rows_from(m_outer_chunks[column.source], positions, count)) return 1;
        } else {
          const auto &source = m_outer_chunks[column.source];
          for (size_t i = 0; i < count; ++i) {
            if (!target.append_from(source, outer)) return 1;
          }
        }
      }

      if (!across_keys) {
        const uint64_t flags = m_outer_nulls[m_outer_pos];
        for (size_t i = 0; i < count; ++i) m_output_nulls.push_back(flags | m_inner_nulls[m_inner_pos + i]);
      }
      rows += count;
      m_inner_pos += count;
      continue;
    }

    if (!Emit(chunks, false)) return 1;

    ++rows;
    ++m_inner_pos;
    // An EQ_REF window holds one result per matching key. Let the position
    // map advance to the next key, including any intervening missing keys.
    if (m_type == JoinType::SEMI || (m_inner_single_row && !m_window_active)) FinishProbe();
  }

  return 0;
}

void BatchNestedLoop::StartLookupWindow() {
  const bool previous_window = std::exchange(m_window_active, false);
  if (!m_inner_active || m_outer_pos || m_outer_rows < 2 || (m_type != JoinType::INNER && m_type != JoinType::OUTER) ||
      m_inner_tables.tables().size() != 1)
    return;

  auto *input = m_inner_active;
  if (auto *filter = dynamic_cast<VectorizedFilterIterator *>(input))
    input = filter->LocalLookupInput(m_inner_tables.tables().begin()->table);

  auto *record = dynamic_cast<VectorizedRecordIterator *>(input);
  auto *lookup = record ? record->LookupInput() : nullptr;
  Field *key = lookup ? lookup->DirectProbeField() : nullptr;
  if (!key) return;

  for (const auto &chunk : m_outer_chunks) {
    if (chunk.source_field() != key || chunk.width() != key->pack_length()) continue;

    if (!Utils::Reserve(m_probe_positions, m_capacity)) return;

    // Grow only after observing actual fanout. A short grant can still
    // consume every candidate through the cursor, so do not evict siblings.
    if (previous_window && m_window.values && m_outer_rows >= m_window.count) {
      size_t candidates = 0;
      for (const auto &range : m_lookup_ranges) candidates += range.count;
      const size_t needed = candidates * m_window.stride;
      if (needed > m_lookup_values.size()) {
        const size_t want = m_reservation.bytes() + (needed - m_lookup_values.size());
        m_memory.set_limit(ResMgmt::grow_query_memory(m_reservation, ResMgmt::QueryMemoryOperator::kNestedLoop, want));
      }
    }

    m_window = {&chunk, &m_outer_selection, &m_probe_positions, m_outer_rows};
    lookup->StartWindow(&m_window);
    // A short first window may have occupied the grant with value copies.
    // Retire its buffers before admitting a larger set of RowID ranges.
    const size_t range_rows = IndexProbeWindow::RangeRows(m_inner_single_row, record->LookupFanout());
    const size_t range_bytes = sizeof(IndexProbeWindow::Range) + range_rows * sizeof(row_id_t);
    if (m_outer_rows * range_rows > m_lookup_ids.capacity() && m_lookup_ids.capacity()) {
      std::pmr::vector<row_id_t>(&m_memory).swap(m_lookup_ids);
      std::pmr::vector<uchar>(&m_memory).swap(m_lookup_values);
      std::pmr::vector<IndexProbeWindow::Range>(&m_memory).swap(m_lookup_ranges);
    }

    // Preserve headroom for output selection and lookahead.
    if ((m_outer_rows <= m_lookup_ranges.capacity() && m_outer_rows * range_rows <= m_lookup_ids.capacity()) ||
        m_outer_rows <= (m_memory.limit() - m_memory.used()) / (2 * range_bytes)) {
      if (!m_serial_lookup &&
          lookup->PrefetchWindow(m_lookup_ranges, m_lookup_ids, range_rows, m_lookup_values, m_memory))
        return;
    }

    if (thd()->opt_trace.is_started()) {
      Opt_trace_object wrapper(&thd()->opt_trace);
      Opt_trace_object trace(&thd()->opt_trace, "rapid_lookup_window");
      trace.add("keys", static_cast<ulonglong>(m_outer_rows));
    }
    m_window_active = true;
    return;
  }
}

bool BatchNestedLoop::Prepare(const pack_rows::TableCollection &tables, std::pmr::vector<ColumnChunk> &chunks) {
  chunks.clear();
  size_t count{0};
  for (const auto &entry : tables.tables()) count += entry.table->s->fields;
  if (!ShannonBase::Utils::Reserve(chunks, count)) return false;

  for (const auto &entry : tables.tables()) {
    for (uint i = 0; i < entry.table->s->fields; ++i) {
      chunks.emplace_back(bitmap_is_set(entry.table->read_set, i) ? entry.table->field[i] : nullptr, m_capacity,
                          &m_memory);
      if (chunks.back().failed()) return false;
    }
  }

  return true;
}

int BatchNestedLoop::Fetch(BatchReadable *source, std::pmr::vector<ColumnChunk> &chunks,
                           std::pmr::vector<uint32_t> &selection, std::pmr::vector<uint64_t> &nulls, size_t &rows,
                           bool &eof) {
  for (auto &chunk : chunks) chunk.clear();

  const int result = source->ReadSelectedBatch(chunks, m_capacity, rows, selection);
  if (result != 0 && result != HA_ERR_END_OF_FILE) return result;

  eof = result == HA_ERR_END_OF_FILE || rows == 0;
  nulls.assign(rows, 0);
  size_t bit{0};
  for (const auto &entry : m_tables.tables()) {
    if (entry.table->is_nullable()) {
      for (size_t row = 0; row < rows; ++row) {
        if (source->BatchNullRow(entry.table, row)) nulls[row] |= uint64_t{1} << bit;
      }
    }

    ++bit;
  }

  return 0;
}

bool BatchNestedLoop::MaterializeInnerBlock() {
  // Only the batch path can be drained here, and only tables that cannot produce
  // NULL rows: the parallel transport carries no per-row table NULL channel.
  auto *batch = (m_inner_batch != nullptr && m_inner_batch->SupportsBatchRead()) ? m_inner_batch : nullptr;
  if (batch == nullptr) return false;

  constexpr size_t capacity{Parallel::ParallelSource::kBatchRows};
  std::pmr::vector<ColumnChunk> read(&m_memory);
  if (!Prepare(m_inner_tables, read)) return false;

  for (auto &chunk : read) {
    if (chunk.valid() && !chunk.grow(capacity)) return false;
  }

  m_inner_block->clear();
  m_inner_block_rows = 0;
  m_inner_block_bytes = 0;
  if (!ShannonBase::Utils::Reserve(*m_inner_block, read.size())) return false;

  for (const auto &chunk : read) {
    m_inner_block->emplace_back(chunk.valid() ? chunk.source_field() : nullptr, chunk.valid() ? capacity : 0,
                                &m_memory);
    if (m_inner_block->back().failed()) return false;
  }

  // The whole reservation may be spent here: the block is the only thing the
  // parallel phase needs to keep alive.
  const size_t budget = m_reservation.bytes();
  for (;;) {
    for (auto &chunk : read) chunk.clear();
    size_t rows{0};
    const int result = batch->ReadBatch(read, capacity, rows);
    if (result != 0 && result != HA_ERR_END_OF_FILE) return false;

    size_t row_bytes{0};
    for (const auto &chunk : *m_inner_block) {
      if (chunk.valid()) row_bytes += chunk.width() + 1;
    }

    if (rows != 0 && budget != 0 && m_inner_block_bytes + rows * row_bytes > budget) return false;

    if (rows != 0) {
      const size_t needed = m_inner_block_rows + rows;
      for (auto &chunk : *m_inner_block) {
        if (chunk.valid() && chunk.capacity() < needed && !chunk.grow(std::max(needed, chunk.capacity() * 2)))
          return false;
      }

      for (size_t col = 0; col < m_inner_block->size(); ++col) {
        auto &target = (*m_inner_block)[col];
        if (target.valid() && !target.append_range_from(read[col], 0, rows)) return false;
      }
    }

    m_inner_block_rows += rows;
    m_inner_block_bytes += rows * row_bytes;
    if (result == HA_ERR_END_OF_FILE) break;

    if (rows == 0) return false;
  }

  return m_inner_block_rows > 0;
}

int BatchNestedLoop::FetchInnerRows() {
  for (auto &chunk : m_inner_chunks) chunk.clear();

  m_inner_selection.clear();
  m_inner_nulls.clear();
  m_inner_rows = 0;
  while (m_inner_rows < m_capacity) {
    const int result = m_inner->Read();
    if (result != 0) {
      if (result == -1) {
        m_inner_eof = true;
        return 0;
      }

      return result;
    }

    for (auto &chunk : m_inner_chunks) {
      if (!chunk.valid()) continue;

      Field *field = chunk.source_field();
      if (field->is_null()) {
        if (!chunk.add(nullptr, 0, true)) return 1;

        continue;
      }

      auto dictionary = RecordDictionary(field);
      if (dictionary) {
        String view;
        const String *value = field->val_str(&view);
        if (!value) return 1;

        int64 id{-1};
        if (field->type() == MYSQL_TYPE_STRING)
          id = dictionary->find_id(
              std::string_view(reinterpret_cast<const char *>(field->field_ptr()), field->pack_length()));
        if (id < 0) id = dictionary->find_id(std::string_view(value->ptr(), value->length()));
        if (id < 0 || static_cast<uint64_t>(id) > UINT32_MAX) return 1;

        const uint32 code = static_cast<uint32>(id);
        if (!chunk.add(reinterpret_cast<const uchar *>(&code), sizeof(code), false)) return 1;
      } else if (Utils::Decimal::WidthForField(field) != 0) {
        uchar slot[16];
        if (!Utils::Decimal::EncodeFieldImageToSlot(field, field->field_ptr(), field->pack_length(), slot) ||
            !chunk.add(slot, Utils::Decimal::WidthForField(field), false))
          return 1;
      } else if (!chunk.add(field->field_ptr(), field->pack_length(), false))
        return 1;
    }

    uint64_t flags{0};
    size_t bit{0};
    for (const auto &entry : m_tables.tables()) {
      if (entry.table->has_null_row()) flags |= uint64_t{1} << bit;
      ++bit;
    }

    m_inner_nulls.push_back(flags);
    ++m_inner_rows;
  }

  return 0;
}

bool BatchNestedLoop::BindOuter() {
  const size_t row = CurrentOuterRow();

  // Bind the table-level NULL flags of the outer row first.
  size_t bit{0};
  for (const auto &entry : m_tables.tables()) {
    bool outer{false};
    for (const auto &candidate : m_outer_tables.tables()) outer |= candidate.table == entry.table;
    if (outer) {
      if (m_outer_nulls[m_outer_pos] & (uint64_t{1} << bit))
        entry.table->set_null_row();
      else
        entry.table->reset_null_row();
    }

    ++bit;
  }

  for (const auto &chunk : m_outer_chunks) {
    if (!chunk.valid()) continue;

    Field *field = chunk.source_field();
    if (field->table->has_null_row()) continue;

    if (chunk.nullable_fast(row)) {
      field->set_null();
      continue;
    }

    field->set_notnull();

    auto dictionary = Utils::Util::is_string(field->type()) ? m_outer_batch->Dictionary(field) : nullptr;
    if (dictionary) {
      uint32 code;
      std::memcpy(&code, chunk.data_fast(row), sizeof(code));
      const auto decoded = DecodeDictionaryValue(*dictionary, code, m_decode, m_decode.size());
      if (!decoded.data()) return true;

      Utils::ColumnMapGuard write_guard(field->table, Utils::ColumnMapGuard::TYPE::WRITE);
      if (field->store(decoded.data(), decoded.size(), field->charset()) != TYPE_OK) return true;
    } else if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(field) != 0) {
      if (!Utils::Decimal::StoreSlotToField(field, chunk.data_fast(row), chunk.width())) return true;
    } else
      std::memcpy(field->field_ptr(), chunk.data_fast(row), field->pack_length());
  }

  return false;
}

bool BatchNestedLoop::Emit(std::pmr::vector<ColumnChunk> &output, bool complement) {
  const size_t outer_row = CurrentOuterRow();
  const size_t inner_row = complement ? 0 : CurrentInnerRow();
  for (const auto &column : m_output_columns) {
    auto &target = output[column.target];
    const auto &source = column.inner ? m_inner_chunks[column.source] : m_outer_chunks[column.source];
    if (column.inner && complement) {
      // Null-complemented row: the inner side contributes NULLs.
      if (!target.add(nullptr, 0, true)) return false;
    } else if (!target.append_from(source, column.inner ? inner_row : outer_row)) {
      return false;
    }
  }

  // Merge the per-table NULL flags of both sides into one output word.
  uint64_t flags = m_outer_nulls[m_outer_pos];
  if (complement) {
    size_t bit{0};
    for (const auto &entry : m_tables.tables()) {
      for (const auto &inner : m_inner_tables.tables()) {
        if (entry.table == inner.table) flags |= uint64_t{1} << bit;
      }

      ++bit;
    }
  } else
    flags |= m_inner_nulls[m_inner_pos];

  m_output_nulls.push_back(flags);
  return true;
}

void BatchNestedLoop::FinishProbe() {
  if (m_pfs) m_inner->EndPSIBatchModeIfStarted();
  ++m_outer_pos;
  m_probe = false;
}

uint64_t NestedLoopSource::MaxOrdinal() const {
  const uint64_t outer_count = m_outer->MaxOrdinal() + 1;
  // Zero when the inner source produced no rows; the product is the ordinal count otherwise.
  const uint64_t ordinals = outer_count * m_inner_rows;
  return ordinals == 0 ? 0 : ordinals - 1;
}

size_t NestedLoopSource::LocalStateBytes() const {
  size_t bytes = m_outer->LocalStateBytes();
  for (const Field *field : m_inner_fields)
    bytes += sizeof(ColumnChunk) + kBatchRows * (Utils::Util::normalized_length(field) + 1);

  for (const Field *field : m_output_fields)
    bytes += sizeof(ColumnChunk) + kBatchRows * (Utils::Util::normalized_length(field) + 1);

  bytes += kBatchRows * sizeof(uint64_t);
  return bytes;
}

void NestedLoopSource::CommitStats() { m_outer->CommitStats(); }

Parallel::ParallelResultType NestedLoopSource::LocalState::GetData(Parallel::ExecutionContext &context,
                                                                   DataChunk &chunk) {
  if (m_outer_finished || context.Cancelled()) return Parallel::ParallelResultType::kFinished;

  if (!chunk.Prepare(m_source->m_output_fields, Parallel::ParallelSource::kBatchRows)) {
    context.Fail();
    return Parallel::ParallelResultType::kFinished;
  }

  constexpr size_t capacity{Parallel::ParallelSource::kBatchRows};
  for (;;) {
    if (context.Cancelled()) return Parallel::ParallelResultType::kFinished;

    if (!m_have_outer) {
      const Parallel::ParallelResultType result = m_outer_state->GetData(context, m_outer_chunk);
      if (result != Parallel::ParallelResultType::kHaveMoreOutput) {
        if (!context.Ok() || result == Parallel::ParallelResultType::kBlocked) return result;

        m_outer_finished = true;
        if (!chunk.ordinals.empty()) {
          chunk.rows = chunk.ordinals.size();
          chunk.selection.clear();
          return Parallel::ParallelResultType::kHaveMoreOutput;
        }

        return result;
      }

      m_have_outer = true;
      m_outer_pos = 0;
      m_row_active = false;
    }

    const size_t outer_rows = m_outer_chunk.selection.empty() ? m_outer_chunk.rows : m_outer_chunk.selection.size();
    if (m_outer_pos >= outer_rows) {
      m_have_outer = false;
      m_row_active = false;
      continue;
    }

    if (!m_row_active) {
      m_outer_row = m_outer_chunk.selection.empty() ? m_outer_pos : m_outer_chunk.selection[m_outer_pos];
      // ordinals is dense (indexed by chunk row), while outer_pos indexes the
      // selection; always take the ordinal of the chosen row itself.
      m_base = m_outer_chunk.ordinals[m_outer_row] * m_source->m_inner_rows;
      m_slice_start = 0;
      m_inner_i = 0;
      m_row_active = true;
    }
    while (m_slice_start < m_source->m_inner_rows) {
      if (!m_slice_loaded) {
        m_slice_count = std::min(capacity, m_source->m_inner_rows - m_slice_start);
        if (!m_inner_chunk.Prepare(m_source->m_inner_fields, capacity)) {
          context.Fail();
          return Parallel::ParallelResultType::kFinished;
        }
        // The inner block can exceed one transport batch, so replay it in slices.
        if (!m_source->m_inner->ScanRange(m_slice_start, m_slice_count, m_inner_chunk.columns)) {
          context.Fail();
          return Parallel::ParallelResultType::kFinished;
        }

        m_slice_loaded = true;
        m_inner_i = 0;
      }
      // Keep the inner slice across output boundaries. When it contains
      // the entire immutable inner block, reuse it for every outer row.
      const size_t count = std::min(m_slice_count - m_inner_i, capacity - chunk.ordinals.size());
      for (const auto &column : m_source->m_output_columns) {
        auto &target = chunk.columns[column.target];
        if (!target.valid()) continue;

        if (column.inner) {
          if (!target.append_range_from(m_inner_chunk.columns[column.source], m_inner_i, count)) {
            context.Fail();
            return Parallel::ParallelResultType::kFinished;
          }
        } else {
          const auto &outer = m_outer_chunk.columns[column.source];
          for (size_t i = 0; i < count; ++i) {
            if (!target.append_from(outer, m_outer_row)) {
              context.Fail();
              return Parallel::ParallelResultType::kFinished;
            }
          }
        }
      }

      const uint64_t first = m_base + m_slice_start + m_inner_i;
      for (size_t i = 0; i < count; ++i) chunk.ordinals.push_back(first + i);
      m_inner_i += count;
      if (m_inner_i == m_slice_count) {
        m_slice_start += m_slice_count;
        m_slice_loaded = m_slice_count == m_source->m_inner_rows;
      }

      if (chunk.ordinals.size() == capacity) {
        chunk.rows = capacity;
        return Parallel::ParallelResultType::kHaveMoreOutput;
      }
    }

    m_row_active = false;
    ++m_outer_pos;
  }
}

std::unique_ptr<Parallel::LocalSourceState> NestedLoopSource::CreateLocalState(Parallel::ExecutionContext &context) {
  auto outer_state = m_outer->CreateLocalState(context);
  if (!outer_state) {
    if (context.Ok()) context.Fail();
    return nullptr;
  }

  return std::make_unique<LocalState>(this, context, std::move(outer_state));
}

size_t LookupKeySource::LocalStateBytes() const {
  size_t bytes = LookupSource::kKeys * sizeof(uint64_t);
  for (auto *field : m_fields)
    bytes += sizeof(ColumnChunk) + LookupSource::kKeys * (Utils::Util::normalized_length(field) + 1);
  return bytes;
}

Parallel::ParallelResultType LookupKeySource::Local::GetData(Parallel::ExecutionContext &context, DataChunk &chunk) {
  using Result = Parallel::ParallelResultType;
  const size_t begin = m_source.m_next.fetch_add(LookupSource::kKeys, std::memory_order_relaxed);
  if (begin >= m_source.m_rows || context.Cancelled()) return Result::kFinished;
  const size_t count = std::min(LookupSource::kKeys, m_source.m_rows - begin);
  if (!chunk.Prepare(m_source.m_fields, LookupSource::kKeys)) {
    context.Fail();
    return Result::kFinished;
  }
  for (auto &out : chunk.columns) {
    const auto &columns = m_source.m_columns;
    const auto it = std::find_if(columns.begin(), columns.end(), [&](const ColumnChunk &input) {
      return input.valid() && input.source_field() == out.source_field();
    });
    if (it == columns.end() || !out.append_range_from(*it, begin, count)) {
      context.Fail();
      return Result::kFinished;
    }
  }
  for (size_t i = 0; i < count; ++i) chunk.ordinals.push_back(begin + i);
  chunk.rows = count;
  return Result::kHaveMoreOutput;
}

std::unique_ptr<Parallel::LocalSourceState> LookupKeySource::CreateLocalState(Parallel::ExecutionContext &) {
  return std::make_unique<Local>(*this);
}

std::unique_ptr<Parallel::ParallelSource> BatchNestedLoop::CreateParallelSource(
    ResMgmt::BoundedMemoryResource *memory, const std::pmr::vector<Field *> &fields) {
  if (m_serial_lookup) return {};
  const auto isolation = ResMgmt::work_governor().mode();
  if (isolation == ResMgmt::IsolationMode::AUTO || isolation == ResMgmt::IsolationMode::STRICT_CPU || !m_enabled ||
      m_probe || m_outer_pos != 0 || m_outer_rows != 0 || m_outer_eof || m_outer_tables.tables().empty() ||
      m_inner_tables.tables().empty())
    return {};

  const auto belongs_to = [](const pack_rows::TableCollection &tables, const Field *field) {
    for (const auto &entry : tables.tables()) {
      if (entry.table == field->table) return true;
    }

    return false;
  };

  std::pmr::vector<Field *> outer_fields(memory), inner_fields(memory);
  std::pmr::vector<ParallelJoinColumn> output_columns(memory);
  if (!ShannonBase::Utils::Reserve(output_columns, fields.size())) return {};
  for (Field *field : fields) {
    if (belongs_to(m_outer_tables, field)) {
      output_columns.push_back({output_columns.size(), outer_fields.size(), false});
      outer_fields.push_back(field);
    } else if (belongs_to(m_inner_tables, field)) {
      output_columns.push_back({output_columns.size(), inner_fields.size(), true});
      inner_fields.push_back(field);
    } else
      return {};
  }
  if (outer_fields.empty()) return {};

  // Init the inner side once so a filter/lookup chain exposes its compiled
  // condition and cursor snapshot before workers are launched.
  if (m_inner->Init()) return {};

  VectorizedFilterIterator *filter = dynamic_cast<VectorizedFilterIterator *>(m_inner_batch);
  BatchReadable *lookup_input = filter != nullptr ? filter->batch_input() : m_inner_batch;
  VectorizedLookup *lookup{nullptr};
  if (auto *record = dynamic_cast<VectorizedRecordIterator *>(lookup_input))
    lookup = record->LookupInput();
  else
    lookup = dynamic_cast<VectorizedLookup *>(lookup_input);
  Item *condition = filter != nullptr ? filter->condition() : nullptr;

  if (lookup != nullptr) {
    Field *key = lookup->ParallelProbeField();
    if (key == nullptr || m_inner_tables.tables().size() != 1) return {};

    if (std::find(outer_fields.begin(), outer_fields.end(), key) == outer_fields.end()) {
      if (!ShannonBase::Utils::Reserve(outer_fields, outer_fields.size() + 1)) return {};
      outer_fields.push_back(key);
    }

    if (condition != nullptr) {
      bool supported{true};
      WalkItem(condition, enum_walk::POSTFIX, [&](Item *item) {
        if (item->type() != Item::FIELD_ITEM) return false;

        Field *field = down_cast<Item_field *>(item)->field;
        if (field == nullptr) return false;

        auto &target = belongs_to(m_inner_tables, field) ? inner_fields : outer_fields;
        if (!belongs_to(m_inner_tables, field) && !belongs_to(m_outer_tables, field)) {
          supported = false;
          return false;
        }
        if (std::find(target.begin(), target.end(), field) == target.end()) {
          if (!ShannonBase::Utils::Reserve(target, target.size() + 1)) supported = false;
          if (supported) target.push_back(field);
        }
        return !supported;
      });

      if (!supported) return {};
    }

    // Outer child filters and joins may reference columns outside the final
    // output; request every active outer field so their parallel sources can
    // remain self-contained.
    for (const auto &entry : m_outer_tables.tables()) {
      TABLE *table = entry.table;
      if (table == nullptr || table->s == nullptr || table->read_set == nullptr) return {};
      for (uint i = 0; i < table->s->fields; ++i) {
        if (!bitmap_is_set(table->read_set, i)) continue;

        Field *field = table->field[i];
        if (field == nullptr || field->is_flag_set(NOT_SECONDARY_FLAG)) continue;

        if (std::find(outer_fields.begin(), outer_fields.end(), field) != outer_fields.end()) continue;

        if (!ShannonBase::Utils::Reserve(outer_fields, outer_fields.size() + 1)) return {};
        outer_fields.push_back(field);
      }
    }

    auto outer = m_outer_batch->CreateParallelSource(memory, outer_fields);
    if (!outer || outer->MaxThreads() < 2) {
      if (m_inner_single_row || m_type != JoinType::INNER ||
          !dynamic_cast<VectorizedNestedLoopIterator *>(m_outer_batch))
        return {};
      for (const auto &entry : m_outer_tables.tables())
        if (entry.table->is_nullable()) return {};

      // Leave the fetched batch in the serial cursor. An incomplete window,
      // failed admission or worker retry resumes at its first row.
      constexpr size_t limit = Parallel::ParallelSource::kBatchRows;
      if (!Utils::Reserve(m_outer_nulls, limit)) return {};
      for (auto &column : m_outer_chunks) {
        if (column.valid() && (column.varlen_capable() || !column.grow(limit))) return {};
      }
      // The nested-loop child appends dense rows, possibly in batches
      // smaller than our key window. All its tables are non-nullable.
      while (m_outer_rows < limit && !m_outer_eof) {
        size_t rows{0};
        const int result = m_outer_batch->ReadBatch(m_outer_chunks, limit - m_outer_rows, rows);
        if (result != 0 && result != HA_ERR_END_OF_FILE) {
          if (!thd()->is_error()) my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid lookup key batch read failed");
          return {};
        }
        m_outer_rows += rows;
        m_outer_eof = result == HA_ERR_END_OF_FILE || rows == 0;
      }
      m_outer_nulls.resize(m_outer_rows, 0);
      if (!m_outer_eof || m_outer_rows <= LookupSource::kKeys) return {};
      outer = std::make_unique<LookupKeySource>(memory, outer_fields, m_outer_chunks, m_outer_rows);
    }

    if (outer->MaxOrdinal() >= UINT64_MAX / SHANNON_KB) return {};

    return lookup->CreateParallelJoin(memory, condition, m_type, std::move(outer), fields, outer_fields, inner_fields,
                                      output_columns);
  }

  // The non-lookup rescan path still handles only a fresh inner join with
  // immutable, non-nullable inner and outer tables.
  if (m_type != JoinType::INNER) return {};

  for (const auto &entry : m_outer_tables.tables()) {
    if (entry.table->is_nullable()) return {};
  }

  for (const auto &entry : m_inner_tables.tables()) {
    if (entry.table->is_nullable()) return {};
  }

  if (inner_fields.empty()) return {};

  auto outer = m_outer_batch->CreateParallelSource(memory, outer_fields);
  if (!outer || outer->MaxThreads() < 2) return {};

  // Materializing the inner side once is what makes the rescan safe: the block is
  // immutable and outer-independent by construction.
  std::unique_ptr<Parallel::ParallelSource> inner = m_inner_batch->CreateParallelSource(memory, inner_fields);

  // No split at all means a per-outer-row lookup: nothing may be materialized here.
  if (inner == nullptr) return {};

  auto *replay = dynamic_cast<Parallel::ReplayableSource *>(inner.get());
  if (replay == nullptr || replay->RowCount() < 1) {
    // Stream-shaped inner: drain it once, as a hash join drains its build side.
    inner.reset();
    if (!MaterializeInnerBlock()) return {};

    inner = std::make_unique<Parallel::MaterializedSource>(memory, m_inner_block, m_inner_block_rows, inner_fields);
    replay = dynamic_cast<Parallel::ReplayableSource *>(inner.get());
    if (replay == nullptr || replay->RowCount() < 1) return {};
  }

  if (outer->MaxOrdinal() == UINT64_MAX || replay->RowCount() > UINT64_MAX / (outer->MaxOrdinal() + 1)) return {};

  return std::make_unique<NestedLoopSource>(memory, std::move(outer), std::move(inner), replay, fields, outer_fields,
                                            inner_fields, output_columns, replay->RowCount());
}
}  // namespace detail
}  // namespace Executor
}  // namespace ShannonBase
