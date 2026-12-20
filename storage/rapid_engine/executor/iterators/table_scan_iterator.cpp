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

   The fundmental code for imcs.  It's based on mysql executor iterators.
*/
/** The table scan iterator class for IMCS. All specific iterators are all inherited
 * from this. Vectorized, not parallelized: the executor is single-threaded and
 * ColumnChunk is single-consumer (see iterator.h).
 */

#include "storage/rapid_engine/executor/iterators/table_scan_iterator.h"

#include <algorithm>
#include <numeric>

#include "include/my_base.h"
#include "sql/dd/cache/dictionary_client.h"
#include "sql/debug_sync.h"
#include "sql/opt_trace.h"
#include "sql/sql_class.h"
#include "storage/innobase/include/dict0dd.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/imcs/table0view.h"
#include "storage/rapid_engine/imcs/varlen0data.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"

namespace ShannonBase {
namespace Executor {
namespace {
// Latency band of the batch-size controller: growing below kFastBatchMs keeps the
// doubled batch under kSlowBatchMs, so the controller cannot oscillate.
constexpr double kSlowBatchMs{50.0};
constexpr double kFastBatchMs{10.0};
constexpr size_t kAdaptEvery{8};  // batches per decision
constexpr double kEwmaAlpha{0.3};
constexpr double kRowsCap{10000.0};

// A batch of whole kernel blocks leaves no ragged tail block per fetch.
inline size_t AlignBatchRows(size_t rows) {
  if (rows >= SHANNON_BATCH_NUM) return rows / SHANNON_BATCH_NUM * SHANNON_BATCH_NUM;

  return (rows + 3) & ~size_t(3);
}
}  // namespace

VectorizedTableScanIterator::VectorizedTableScanIterator(THD *thd, TABLE *mtable, double expected_rows,
                                                         ha_rows *examined_rows,
                                                         std::unique_ptr<Imcs::Predicate> predicate,
                                                         const std::vector<uint32_t> &projection, ha_rows limit,
                                                         ha_rows offset, bool use_storage_index, int index_no,
                                                         bool reverse)
    : TableRowIterator(thd, mtable),
      m_pushed_predicate{std::move(predicate)},
      m_projected_columns(projection),
      m_limit{limit},
      m_offset{offset},
      m_use_storage_index{use_storage_index},
      m_index_no{index_no},
      m_reverse{reverse},
      m_examined_rows{examined_rows},
      m_batch_size{0},
      m_opt_batch_size{0},
      m_curr_batch_size{0},
      m_curr_row_in_batch{0},
      m_batch_exhausted{true},
      m_eof_reached{false},
      m_fields_cached{false},
      m_cardinality(expected_rows) {
  m_opt_batch_size = CalculateOptimalBatchSize(expected_rows);
  // Chunks are allocated once, for this many rows: a larger request does not grow
  // them, it loses rows (see ColumnChunkRecv::on_row).
  m_chunk_capacity = std::max(m_opt_batch_size, static_cast<size_t>(ShannonBase::SHANNON_ROWS_IN_CHUNK));
  m_max_batch_size = std::min(m_chunk_capacity, m_opt_batch_size * 2);
  m_min_batch_size = std::min(m_opt_batch_size, std::max<size_t>(SHANNON_BATCH_NUM, SHANNON_VECTOR_WIDTH));
  ResetBatchRamp();

  m_metrics.reset();
}

VectorizedTableScanIterator::~VectorizedTableScanIterator() {
  if (table()->file != nullptr) table()->file->ha_index_or_rnd_end();
}

size_t VectorizedTableScanIterator::CalculateOptimalBatchSize(double expected_rows) {
  const size_t base_size = std::max<size_t>(SHANNON_VECTOR_WIDTH, 128);
  size_t l3_cache_size{8 * SHANNON_MB};
#if defined(CACHE_L3_BYTES)
  l3_cache_size = CACHE_L3_BYTES;
#endif

  size_t row_size = EstimateRowSize();
  size_t cache_optimal = l3_cache_size / (row_size * 4);

  // An unknown estimate used to skip the cap and pick up to 131072 rows, while a
  // known one never exceeded 10000: treat "unknown" as "large".
  const size_t rows_based =
      static_cast<size_t>(expected_rows > 0 ? std::min(expected_rows / 10.0, kRowsCap) : kRowsCap);

  size_t candidate = std::min(cache_optimal, rows_based);
  candidate = std::clamp(candidate, base_size, static_cast<size_t>(131072));
  return AlignBatchRows(candidate);
}

bool VectorizedTableScanIterator::FieldRequired(uint field_idx) const {
  Field *field = table()->field[field_idx];
  if (field->is_flag_set(NOT_SECONDARY_FLAG)) return false;

  if (bitmap_is_set(table()->read_set, field_idx)) return true;

  return std::find(m_projected_columns.begin(), m_projected_columns.end(), field_idx) != m_projected_columns.end();
}

size_t VectorizedTableScanIterator::EstimateRowSize() const {
  // Size the batch by the chunk cell width (4 bytes for a dictionary-coded string),
  // not pack_length(), which overstates a VARCHAR(255) utf8mb4 column ~250x.
  size_t total_size{0};
  for (uint idx = 0; idx < table()->s->fields; idx++) {
    if (!FieldRequired(idx)) continue;

    Field *field = table()->field[idx];
    total_size += std::max<size_t>(1, static_cast<size_t>(Utils::Util::normalized_length(field)));
  }

  return total_size > 0 ? total_size : 64;
}

bool VectorizedTableScanIterator::Init() {
  m_cardinality.Reset();
  DBUG_EXECUTE_IF("rapid_iterator_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid iterator allocation failure");
    return true;
  });
  // An ordered scan reads off the ART index instead of in rowid order, and is
  // positioned at whichever end the direction calls for. Everything below is
  // the same either way: the batch it produces is the same shape.
  if (m_index_no >= 0) {
    if (table()->file->ha_index_init(m_index_no, /*sorted=*/true)) return true;
  } else if (table()->file->ha_rnd_init(true)) {
    return true;
  }

  ha_rapid::VectorSpec spec;
  spec.predicate = std::move(m_pushed_predicate);
  spec.projection = &m_projected_columns;
  spec.limit = m_limit;
  spec.offset = m_offset;
  spec.storage_index = m_use_storage_index;
  spec.reverse = m_reverse;
  down_cast<ha_rapid *>(table()->file)->rnd_init(std::move(spec));

  // Row adapters: MySQL Fields of the active projection plus their chunks.
  CacheActiveFields();
  if (PreallocateColumnChunks()) return true;

  m_curr_batch_size = 0;
  m_curr_row_in_batch = 0;
  m_batch_exhausted = true;
  m_eof_reached = false;
  ResetBatchRamp();
  m_metrics.reset();
  m_operator_stats = VectorizedOperatorStats{};

  m_lookahead_count = 0;
  m_lookahead_start = 0;
  for (auto &c : m_lookahead_chunks) c.clear();

  m_imcu_snapshot.clear();
  m_imcu_snapshot_valid = false;

  // Bind the IMCS table backing this scan.
  m_share = ShannonBase::shannon_loaded_tables->get(table()->s->db.str, table()->s->table_name.str);
  if (!m_share) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid table metadata disappeared before scan initialization");
    return true;
  }

  auto table_id = m_share->m_tableid;
  m_rpd_table = Imcs::Imcs::instance()->get_rpd_table(table_id);
  if (!m_rpd_table) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid in-memory table disappeared before scan initialization");
    return true;
  }

  return false;
}

void VectorizedTableScanIterator::CacheActiveFields() {
  if (m_fields_cached) return;

  m_active_fields.clear();
  m_field_indices.clear();

  for (uint ind = 0; ind < table()->s->fields; ind++) {
    if (!FieldRequired(ind)) continue;

    m_active_fields.push_back(table()->field[ind]);
    m_field_indices.push_back(ind);
  }

  m_fields_cached = true;
}

Imcs::Imcu *VectorizedTableScanIterator::LocateImcuForRow(row_id_t global_row_id) {
  const auto find_in_snapshot = [&]() -> Imcs::Imcu * {
    // IMCUs are ordered by non-overlapping row ranges: find the last start <= row id.
    auto it = std::upper_bound(
        m_imcu_snapshot.begin(), m_imcu_snapshot.end(), global_row_id,
        [](row_id_t row, const std::shared_ptr<Imcs::Imcu> &imcu) { return imcu && row < imcu->get_start_row(); });
    while (it != m_imcu_snapshot.begin()) {
      --it;
      if (!*it) continue;

      const auto start = (*it)->get_start_row();
      const auto cap = (*it)->get_capacity();
      return global_row_id >= start && global_row_id - start < cap ? it->get() : nullptr;
    }

    return nullptr;
  };

  if (m_imcu_snapshot_valid) {
    if (Imcs::Imcu *found = find_in_snapshot()) return found;
  }

  // Miss (or first call): refresh once. Concurrent population can append IMCUs
  // after Init(), so a stale snapshot must not be treated as authoritative.
  if (m_rpd_table == nullptr) return nullptr;

  m_imcu_snapshot = m_rpd_table->get_imcus();
  m_imcu_snapshot_valid = true;
  return find_in_snapshot();
}

bool VectorizedTableScanIterator::PreallocateColumnChunks() {
  if (m_col_chunks.size() != static_cast<size_t>(table()->s->fields)) {
    m_col_chunks.assign(table()->s->fields, ShannonBase::Executor::ColumnChunk(nullptr, 0));
  }

  // Sized from the optimum, not from the (ramping) current batch size.
  const auto initial_capacity = m_chunk_capacity;

  uint valid_fields{0};
  for (uint ind = 0; ind < table()->s->fields; ind++) {
    if (!FieldRequired(ind)) continue;

    Field *field = table()->field[ind];
    m_col_chunks[ind] = ShannonBase::Executor::ColumnChunk(field, initial_capacity);
    // A refused buffer cannot be told apart from an unprojected field later.
    if (m_col_chunks[ind].failed()) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid table scan auxiliary memory exhausted");
      return true;
    }

    valid_fields++;
  }

  if (valid_fields == 0 && !m_active_fields.empty()) {
    for (const auto &field : m_active_fields) {
      auto idx = field->field_index();
      if (idx < m_col_chunks.size()) {
        m_col_chunks[idx] = ShannonBase::Executor::ColumnChunk(field, initial_capacity);
        if (m_col_chunks[idx].failed()) {
          my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid table scan auxiliary memory exhausted");
          return true;
        }
      }
    }
  }

  return false;
}

double VectorizedTableScanIterator::UpdatePerformanceMetrics(
    std::chrono::high_resolution_clock::time_point start_time) {
  auto end_time = std::chrono::high_resolution_clock::now();
  auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);
  double read_time = duration.count() / 1000.0;  // in ms.

  m_metrics.avg_batch_time =
      (m_metrics.avg_batch_time * (m_metrics.total_batches - 1) + read_time) / m_metrics.total_batches;
  m_metrics.total_read_time += read_time;
  m_metrics.last_batch_time = end_time;
  return read_time;
}

void VectorizedTableScanIterator::ResetBatchRamp() {
  m_in_ramp = m_min_batch_size < m_opt_batch_size;
  m_batch_size = m_in_ramp ? m_min_batch_size : m_opt_batch_size;
  m_batch_ms_ewma = 0.0;
  m_adapt_samples = 0;
}

void VectorizedTableScanIterator::AdaptBatchSize(double batch_ms) {
  // Slow start: double until the optimum, so a parent that stops early never pays
  // for a full batch up front.
  if (m_in_ramp) {
    m_batch_size = std::min(AlignBatchRows(m_batch_size * 2), m_opt_batch_size);
    if (m_batch_size >= m_opt_batch_size) m_in_ramp = false;
    return;
  }

  // Windowed latency: a cumulative mean could not react once a few hundred batches
  // had accumulated, and averaged in batches of the previous size after a resize.
  m_batch_ms_ewma = m_adapt_samples == 0 ? batch_ms : (1.0 - kEwmaAlpha) * m_batch_ms_ewma + kEwmaAlpha * batch_ms;
  if (++m_adapt_samples < kAdaptEvery) return;

  m_adapt_samples = 0;

  size_t next = m_batch_size;
  if (m_batch_ms_ewma > kSlowBatchMs) {
    next = std::max(AlignBatchRows(m_batch_size / 2), m_min_batch_size);  // bounds kill latency
  } else if (m_batch_ms_ewma < kFastBatchMs) {
    next = std::min(AlignBatchRows(m_batch_size * 2), m_max_batch_size);
  }

  if (next != m_batch_size) {
    m_batch_size = next;
    m_batch_ms_ewma = 0.0;  // the next window must describe the new size
  }
}

bool VectorizedTableScanIterator::ProcessStringField(Field *field, const ShannonBase::Executor::ColumnChunk &col_chunk,
                                                     size_t rowid) {
  // ENUM / SET are stored as raw ordinals / bitmasks (never dictionary-encoded).
  if (field->real_type() == MYSQL_TYPE_ENUM || field->real_type() == MYSQL_TYPE_SET) {
    field->pack(const_cast<uchar *>(field->data_ptr()), col_chunk.data(rowid), field->pack_length());
    return true;
  }

  auto fld_idx = field->field_index();
  if (Utils::Util::is_off_page(field)) {
    if (col_chunk.has_varlen_payloads()) {
      const uchar *payload{nullptr};
      size_t length{0};
      if (!col_chunk.varlen_value(rowid, &payload, &length)) return false;

      if (payload == nullptr) {
        field->set_null();
      } else {
        Utils::Util::store_blob_data(field, reinterpret_cast<const char *>(payload), length);
      }

      return true;
    }

    Imcs::VarlenDataPool::VarlenReference ref{};
    std::memcpy(&ref, col_chunk.data(rowid), std::min(sizeof(ref), col_chunk.width()));

    if (ref.length == 0) {
      // Valid empty value — store as empty, not as NULL/default.
      Utils::Util::store_blob_data(field, "", 0);
      return true;
    }

    if (ref.is_inline()) {
      if (col_chunk.width() < sizeof(ref)) {
        field->reset();  // Slot too small to even hold the reference.
      } else {
        const size_t available = col_chunk.width() - sizeof(ref);
        if (ref.length > available) {
          field->reset();  // Corrupt/truncated inline length — do not over-read.
        } else {
          const uchar *inline_data = col_chunk.data(rowid) + sizeof(ref);
          Utils::Util::store_blob_data(field, reinterpret_cast<const char *>(inline_data), ref.length);
        }
      }

      return true;
    }

    if (rowid >= m_batch_row_ids.size()) {
      field->reset();  // Missing row-to-IMCU mapping — error.
      return true;
    }

    row_id_t global_row_id = m_batch_row_ids[rowid];

    Imcs::Imcu *imcu = LocateImcuForRow(global_row_id);
    auto *cu = imcu ? imcu->get_cu(fld_idx) : nullptr;
    if (!cu) {
      field->reset();
      return true;
    }

    // Resolve the batch's own reference, not the current physical slot (MVCC).
    auto data_guard = cu->resolve_data(ref);
    const uchar *data = data_guard.get();
    if (data && ref.length > 0 && ref.length != UNIV_SQL_NULL) {
      Utils::Util::store_blob_data(field, reinterpret_cast<const char *>(data), ref.length);
    } else {
      field->reset();
    }

    return true;
  }

  // Dictionary-encoded VARCHAR path.
  auto dict = m_rpd_table->meta().fields[fld_idx].dictionary;
  if (dict) {
    auto *data_ptr = reinterpret_cast<const char *>(col_chunk.data(rowid));
    auto str_id = *reinterpret_cast<uint32 *>(const_cast<char *>(data_ptr));
    m_str_buf.resize(field->field_length + 1);
    const auto len = dict->get(str_id, m_str_buf.data(), m_str_buf.size());
    // A failed decode is not an empty value. Storing "" here handed the query a
    // wrong answer with nothing to show for it.
    if (!len.has_value()) return false;

    field->store(m_str_buf.data(), *len, field->charset());
    return true;
  }

  // Non-dictionary VARCHAR fallback — raw inline data.
  field->store(reinterpret_cast<const char *>(col_chunk.data(rowid)), col_chunk.width(), field->charset());
  return true;
}

int VectorizedTableScanIterator::PopulateCurrentRow() {
  const size_t rowid = m_curr_row_in_batch;

  // Cache local references to avoid repeated member access.
  auto &chunks = m_col_chunks;
  auto &fields = m_active_fields;
  auto &indices = m_field_indices;
  const size_t n_fields = fields.size();

  for (size_t i = 0; i < n_fields; ++i) {
    Field *field = fields[i];
    const uint field_idx = indices[i];
    ut_a(field->is_flag_set(NOT_SECONDARY_FLAG) == false);

    // Use nullable_fast() — cached raw pointer + bitwise ops, no bounds check.
    if (chunks[field_idx].nullable_fast(rowid)) {
      field->set_null();
    } else {
      field->set_notnull();
      if (!ProcessFieldData(field, chunks[field_idx], rowid)) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid could not decode a column value");
        return HA_ERR_GENERIC;
      }
      // Count the bytes crossing the column-batch/MySQL-row adapter. For
      // dictionary/varlen values this is the encoded batch width, not decoded
      // payload bytes; decoded payload accounting belongs to the storage layer.
      m_operator_stats.bytes_copied += chunks[field_idx].width();
    }
  }

  ++m_operator_stats.row_materializations;

  return ShannonBase::SHANNON_SUCCESS;
}

int VectorizedTableScanIterator::Read() {
  int result{ShannonBase::SHANNON_SUCCESS};

  if (m_batch_exhausted && !m_eof_reached) {
    result = ReadNextBatch();
    // EOF never carries rows: every cursor entry point zeroes its counter before
    // it can return HA_ERR_END_OF_FILE.
    if (result) {
      if (result == HA_ERR_END_OF_FILE) m_cardinality.Finish(thd(), "scan", m_operator_stats.rows_in);
      return HandleError(result);
    }
  }

  if (m_curr_row_in_batch >= m_curr_batch_size) {
    if (m_eof_reached) {
      m_cardinality.Finish(thd(), "scan", m_operator_stats.rows_in);
      return HandleError(HA_ERR_END_OF_FILE);
    } else {  // read the next batch.
      m_batch_exhausted = true;
      return Read();
    }
  }

  // fill up the data to table->field
  Utils::ColumnMapGuard guard(table(), Utils::ColumnMapGuard::TYPE::WRITE);
  result = PopulateCurrentRow();
  if (result) return HandleError(result);

  // Update cursor position for filesort / ORDER BY so rnd_pos() later
  // can re-read the correct row.
  if (m_curr_row_in_batch < m_batch_row_ids.size()) {
    down_cast<ha_rapid *>(table()->file)->set_vector_rowid(m_batch_row_ids[m_curr_row_in_batch]);
  }

  // move to the next row.
  m_curr_row_in_batch++;
  m_metrics.total_rows++;
  ++m_operator_stats.rows_in;
  ++m_operator_stats.rows_out;
  // Only rewind on a successful refill. An intervening ReadBatch() may
  // reach EOF, in which case Read() must not replay this batch.
  if (m_curr_row_in_batch >= m_curr_batch_size) m_batch_exhausted = true;

  return result;
}

int VectorizedTableScanIterator::ReadNextBatch() {
  // A row deleted under the scan makes a batch come back empty; retry a bounded
  // number of times. The budget is per call and only HA_ERR_RECORD_DELETED spends it.
  constexpr size_t kMaxRetries{10};
  auto *file = down_cast<ha_rapid *>(table()->file);

  for (size_t attempt = 0;; ++attempt) {
    auto batch_start = std::chrono::high_resolution_clock::now();

    ClearBatchData();

    size_t read_cnt{0};
    const int result = file->rnd_next(m_col_chunks, m_batch_size, read_cnt);
    if (result != 0) {
      if (result == HA_ERR_END_OF_FILE) {
        m_eof_reached = true;
        m_curr_batch_size = 0;
        m_curr_row_in_batch = 0;
        return HA_ERR_END_OF_FILE;
      }

      m_metrics.error_count++;
      if (result == HA_ERR_RECORD_DELETED && !thd()->killed && attempt < kMaxRetries) continue;

      return result;
    }

    if (read_cnt == 0) {  // no data read, therefore set to EOF.
      m_eof_reached = true;
      // Leave no stale batch behind: Read() would re-serve its first row.
      m_curr_batch_size = 0;
      m_curr_row_in_batch = 0;
      return HA_ERR_END_OF_FILE;
    }

    m_batch_row_ids = file->vector_row_ids();
    m_curr_batch_size = read_cnt;
    m_curr_row_in_batch = 0;
    m_batch_exhausted = false;
    m_metrics.total_batches++;
    if (m_examined_rows != nullptr) *m_examined_rows += read_cnt;

    AdaptBatchSize(UpdatePerformanceMetrics(batch_start));

    return ShannonBase::SHANNON_SUCCESS;
  }
}

std::shared_ptr<Compress::Dictionary> VectorizedTableScanIterator::Dictionary(const Field *field) const {
  if (field == nullptr || field->table != table() || m_rpd_table == nullptr || !Utils::Util::is_string(field->type()) ||
      Utils::Util::is_off_page(field))
    return nullptr;

  const uint index = field->field_index();
  const auto &fields = m_rpd_table->meta().fields;
  if (index >= fields.size() || fields[index].normalized_length != sizeof(uint32_t)) return nullptr;

  return fields[index].dictionary;
}

int VectorizedTableScanIterator::ReadBatch(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity,
                                           size_t &rows_read) {
  return ReadScanBatch(col_chunks, capacity, rows_read, nullptr);
}

int VectorizedTableScanIterator::ReadScanBatch(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity,
                                               size_t &rows_read,
                                               const std::vector<std::unique_ptr<Imcs::Predicate>> *join_range) {
  rows_read = 0;

  // A plain read fills every projected column; drop any deferral left behind.
  for (ColumnChunk &chunk : col_chunks) chunk.undefer();

  // Consume pushed-back rows first. Keep any partial scalar batch in place
  // so the next Read() can still restore the corresponding physical row ID.
  const bool pushed = m_lookahead_count != 0;
  if (pushed || (!m_batch_exhausted && m_curr_row_in_batch < m_curr_batch_size)) {
    const auto &buffer = pushed ? m_lookahead_chunks : m_col_chunks;
    const size_t start = pushed ? m_lookahead_start : m_curr_row_in_batch;
    const size_t to_copy = std::min(capacity, pushed ? m_lookahead_count : m_curr_batch_size - start);
    if (col_chunks.size() != buffer.size()) return HA_ERR_GENERIC;

    for (size_t ci = 0; ci < col_chunks.size(); ++ci) {
      ColumnChunk &target = col_chunks[ci];
      if (!target.valid()) continue;

      const ColumnChunk &source = buffer[ci];
      if (!source.valid() || source.table() != target.table() || source.field_index() != target.field_index() ||
          !target.append_range_from(source, start, to_copy))
        return HA_ERR_GENERIC;
    }

    if (pushed) {
      m_lookahead_start += to_copy;
      m_lookahead_count -= to_copy;
      if (m_lookahead_count == 0) {
        m_lookahead_start = 0;
        for (auto &c : m_lookahead_chunks) c.clear();
      }
    } else {
      m_curr_row_in_batch += to_copy;
      m_batch_exhausted = m_curr_row_in_batch == m_curr_batch_size;
    }

    rows_read = to_copy;
    m_operator_stats.rows_in += rows_read;
    m_operator_stats.rows_out += rows_read;
    ++m_operator_stats.batches;
    return 0;
  }

  if (m_eof_reached) {
    m_cardinality.Finish(thd(), "scan", m_operator_stats.rows_in);
    return HA_ERR_END_OF_FILE;
  }

  // RapidCursor addresses chunks directly by Field::field_index().
  if (col_chunks.size() != table()->s->fields) return HA_ERR_GENERIC;

  for (uint field_idx = 0; field_idx < table()->s->fields; ++field_idx) {
    if (!FieldRequired(field_idx)) continue;

    if (!col_chunks[field_idx].valid() || col_chunks[field_idx].table() != table() ||
        col_chunks[field_idx].field_index() != field_idx)
      return HA_ERR_GENERIC;
  }

  auto *file = down_cast<ha_rapid *>(table()->file);

  // Fetch straight into the caller's chunks.
  int result = file->rnd_next(col_chunks, capacity, rows_read, nullptr, join_range);

  if (result == HA_ERR_END_OF_FILE) {
    m_eof_reached = true;

    // rows_read may be > 0 for a final partial batch, which is valid.
    if (rows_read > 0) {
      m_operator_stats.rows_in += rows_read;
      m_operator_stats.rows_out += rows_read;
      ++m_operator_stats.batches;
      if (m_examined_rows != nullptr) *m_examined_rows += rows_read;
    }

    m_cardinality.Finish(thd(), "scan", m_operator_stats.rows_in);
    return HA_ERR_END_OF_FILE;
  }

  if (result != 0) return result;

  if (rows_read == 0) {
    m_eof_reached = true;
    m_cardinality.Finish(thd(), "scan", m_operator_stats.rows_in);
    return HA_ERR_END_OF_FILE;
  }

  m_metrics.total_rows += rows_read;
  m_metrics.total_batches++;
  m_operator_stats.rows_in += rows_read;
  m_operator_stats.rows_out += rows_read;
  ++m_operator_stats.batches;
  if (m_examined_rows != nullptr) *m_examined_rows += rows_read;
  return 0;
}

bool VectorizedTableScanIterator::SupportsLateMaterialization() const {
  // Buffered rows already carry a full projection. ART/partition cursors and
  // pushed LIMIT/OFFSET retain their existing cursor contracts.
  return m_index_no < 0 && table()->part_info == nullptr && SupportsRuntimeFilter() && m_lookahead_count == 0 &&
         (m_batch_exhausted || m_curr_row_in_batch >= m_curr_batch_size);
}

std::unique_ptr<Parallel::ParallelSource> VectorizedTableScanIterator::CreateParallelSource(
    ResMgmt::BoundedMemoryResource *memory, const std::pmr::vector<Field *> &fields) {
  // An index scan serves rows in its own order, so it has to hand the scan
  // direction over: only a forward candidate walk can be split into runs.
  if (m_eof_reached) return {};
  if (m_index_no < 0 && (m_operator_stats.rows_in || !SupportsLateMaterialization())) return {};
  return down_cast<ha_rapid *>(table()->file)->create_parallel_source(memory, fields, m_reverse);
}

int VectorizedTableScanIterator::ReadPredicateBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity,
                                                    size_t &rows, const std::pmr::vector<Field *> &fields) {
  rows = 0;
  if (!SupportsLateMaterialization() || chunks.size() != table()->s->fields) return HA_ERR_WRONG_COMMAND;

  if (m_eof_reached) return HA_ERR_END_OF_FILE;

  // The chunk vector is the projection: condition columns are read now, the rest
  // are deferred until the selection is known.
  for (size_t col = 0; col < chunks.size(); ++col) {
    ColumnChunk &chunk = chunks[col];
    Field *field = chunk.source_field();
    if (field == nullptr || field->table != table()) continue;

    if (std::find(fields.begin(), fields.end(), field) != fields.end()) {
      if (!chunk.valid()) return HA_ERR_GENERIC;

      chunk.undefer();
    } else {
      chunk.defer();
    }
  }

  const int result = down_cast<ha_rapid *>(table()->file)->rnd_next(chunks, capacity, rows);
  if (result != 0 && result != HA_ERR_END_OF_FILE) {
    // A rejected read consumed nothing; the caller may retry on the plain path.
    for (ColumnChunk &chunk : chunks) chunk.undefer();
    return result;
  }

  if (result == HA_ERR_END_OF_FILE) m_eof_reached = true;
  m_operator_stats.rows_in += rows;
  m_operator_stats.rows_out += rows;
  ++m_operator_stats.batches;
  if (m_examined_rows != nullptr) *m_examined_rows += rows;
  RAPID_COUNT(query_late_predicate_rows_total, rows);
  if (m_eof_reached) m_cardinality.Finish(thd(), "scan", m_operator_stats.rows_in);
  if (rows) {
    DEBUG_SYNC(thd(), "rapid_late_predicate_batch");
  }

  return result;
}

int VectorizedTableScanIterator::CompleteProjection(std::pmr::vector<ColumnChunk> &chunks,
                                                    const std::pmr::vector<uint32_t> &selection) {
  size_t rows{0};
  return down_cast<ha_rapid *>(table()->file)->rnd_next(chunks, selection.size(), rows, &selection);
}

// The join gathers selected rows directly into its probe storage.
int VectorizedTableScanIterator::ReadFilteredBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity,
                                                   size_t &rows_read, std::pmr::vector<uint32_t> &selection,
                                                   void *owner, RuntimeFilter filter,
                                                   const std::vector<std::unique_ptr<Imcs::Predicate>> *join_range) {
  if (!SupportsRuntimeFilter() || filter == nullptr || capacity == 0) return HA_ERR_GENERIC;

  for (;;) {
    const int result = ReadScanBatch(chunks, capacity, rows_read, join_range);
    if (result != 0 && result != HA_ERR_END_OF_FILE) return result;

    const size_t input_rows = rows_read;
    selection.clear();
    if (!Utils::Reserve(selection, input_rows)) return HA_ERR_OUT_OF_MEM;

    for (size_t row = 0; row < input_rows; ++row) {
      const int keep = filter(owner, chunks, row);
      if (keep < 0) return HA_ERR_GENERIC;

      if (keep) selection.push_back(static_cast<uint32_t>(row));
    }

    rows_read = selection.size();
    if (rows_read == input_rows) selection.clear();  // Identity selection.
    m_operator_stats.rows_out -= input_rows - rows_read;
    if (rows_read || result == HA_ERR_END_OF_FILE || !input_rows) return result;
    // ReadScanBatch appends to its output. Drop the rejected physical rows
    // before refilling the same chunks.
    for (auto &chunk : chunks) chunk.clear();
  }
}

bool VectorizedTableScanIterator::PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row,
                                                    size_t total_rows) {
  ut_a(from_row <= total_rows);
  if (from_row < total_rows) m_cardinality.Invalidate();
  // Unlike VectorizedFilterIterator/VectorizedHashJoinIterator, this call site doesn't track
  // bytes_copied for pushback (matches pre-existing behavior).
  return PushbackBatchTailShared(chunks, from_row, total_rows, &m_lookahead_chunks, &m_lookahead_start,
                                 &m_lookahead_count,
                                 /*bytes_copied=*/nullptr);
}
}  // namespace Executor
}  // namespace ShannonBase

namespace ShannonBase {
namespace Executor {
namespace Parallel {
namespace {
// Snapshot what a parallel scan needs so the source owns it instead of holding
// references into the cursor's mutable scan state.
ScanInputs MakeScanInputs(const Rapid_scan_context *snapshot, const std::vector<std::shared_ptr<Imcs::Imcu>> &imcus,
                          const std::vector<std::unique_ptr<Imcs::Predicate>> &predicates) {
  ScanInputs inputs;
  if (snapshot != nullptr) {
    inputs.trx = snapshot->m_trx;
    inputs.trxid = snapshot->m_extra_info.m_trxid;
    inputs.scn = snapshot->m_extra_info.m_scn;
    inputs.schema_name = snapshot->m_schema_name;
    inputs.table_name = snapshot->m_table_name;
    inputs.owner_thd = snapshot->m_thd;
  }

  inputs.imcus = imcus;
  inputs.predicates.reserve(predicates.size());
  for (const auto &predicate : predicates) {
    if (predicate) inputs.predicates.push_back(predicate->clone());
  }

  return inputs;
}
}  // namespace

TableScanSource::TableScanSource(ResMgmt::BoundedMemoryResource *memory, const Rapid_scan_context *snapshot,
                                 const std::vector<std::shared_ptr<Imcs::Imcu>> &imcus,
                                 const std::vector<std::unique_ptr<Imcs::Predicate>> &predicates,
                                 const std::pmr::vector<Field *> &fields, bool storage_index)
    : m_inputs(MakeScanInputs(snapshot, imcus, predicates)),
      m_fields(fields, memory),
      m_ordinal_bases(memory),
      m_projection_charge(memory, fields.size() * sizeof(uint32_t)),
      m_queue(memory),
      m_storage_index(storage_index) {
  m_projection.reserve(fields.size());
  for (auto *field : fields) m_projection.push_back(field->field_index());
  m_ordinal_bases.reserve(m_inputs.imcus.size());
  uint64_t ordinal{0};
  for (size_t i = 0; i < m_inputs.imcus.size(); ++i) {
    m_ordinal_bases.push_back(ordinal);
    if (m_inputs.imcus[i]) {
      const size_t rows = m_inputs.imcus[i]->get_row_count();
      m_queue.Add(i, rows);
      ordinal += rows;
    }
  }

  m_max_ordinal = ordinal ? ordinal - 1 : 0;

  // Bound the storage scratch from the projection and predicate shape instead of
  // a fixed guess; pipeline buffers use PMR directly.
  size_t projected_width{0}, max_width{0}, depth{0};
  for (auto *field : fields) projected_width += Utils::Util::normalized_length(field);
  for (const auto &imcu : m_inputs.imcus) {
    if (!imcu) continue;

    for (size_t col = 0; col < imcu->get_column_count(); ++col) {
      const auto *cu = imcu->get_cu(col);
      if (cu && cu->field()) max_width = std::max<size_t>(max_width, cu->field()->pack_length());
    }

    break;  // Every IMCU shares the table schema.
  }

  const auto visit = [&](const auto &self, const Imcs::Predicate *pred, size_t level) -> void {
    depth = std::max(depth, level);
    if (pred && pred->is_compound())
      for (const auto &child : static_cast<const Imcs::Compound_Predicate *>(pred)->children)
        self(self, child.get(), level + 1);
  };
  for (const auto &predicate : m_inputs.predicates) visit(visit, predicate.get(), 1);
  constexpr size_t scan_rows{kBatchRows};
  m_storage_scratch_bytes =
      2 * (fields.size() * (sizeof(VisibleCell) + 3 * sizeof(void *)) + projected_width + 4 * max_width +
           scan_rows * sizeof(const uchar *) + (depth + 3) * (sizeof(bit_array_t) + (scan_rows + 7) / 8) +
           m_inputs.schema_name.size() + m_inputs.table_name.size() + 256);
  DBUG_EXECUTE_IF("rapid_parallel_scan_budget", { m_test_budget_refusal = true; });
}

// The PMR buffers are allocated separately from the reservation for storage
// scratch. Include both when deciding how many workers fit in the grant.
static size_t ScanChunkBytes(const std::pmr::vector<Field *> &fields) {
  constexpr size_t rows{ParallelSource::kBatchRows};
  size_t bytes = rows * sizeof(uint64_t);
  for (const auto *field : fields)
    bytes += sizeof(ColumnChunk) + sizeof(bit_array_t) + (rows + 7) / 8 + rows * Utils::Util::normalized_length(field);
  return bytes;
}

size_t TableScanSource::LocalStateBytes() const { return m_storage_scratch_bytes + ScanChunkBytes(m_fields); }

size_t IndexScanSource::LocalStateBytes() const { return m_storage_scratch_bytes + ScanChunkBytes(m_fields); }

class TableScanSource::LocalState final : public LocalSourceState {
 public:
  LocalState(TableScanSource *source, ExecutionContext &context)
      : m_source(source), m_scratch(context.memory, source->m_storage_scratch_bytes) {
    m_context.m_thd = context.worker;
    m_context.m_trx = source->m_inputs.trx;
    m_context.m_extra_info.m_trxid = source->m_inputs.trxid;
    m_context.m_extra_info.m_scn = source->m_inputs.scn;
    m_context.m_schema_name = source->m_inputs.schema_name;
    m_context.m_table_name = source->m_inputs.table_name;
    m_context.limit = 0;
  }

  ParallelResultType GetData(ExecutionContext &context, DataChunk &chunk) override {
    if (context.Cancelled()) return ParallelResultType::kFinished;

    if (!chunk.Prepare(m_source->m_fields, ParallelSource::kBatchRows)) {
      context.Fail();
      return ParallelResultType::kFinished;
    }

    constexpr size_t capacity{ParallelSource::kBatchRows};
    chunk.ordinals.reserve(capacity);
    for (;;) {
      if (context.Cancelled()) return ParallelResultType::kFinished;

      if (!m_has_range) {
        if (!m_source->m_queue.NextTask(&m_range)) return ParallelResultType::kFinished;

        m_offset = 0;
        m_has_range = true;
        m_context.rows_returned = 0;
        auto &imcu = m_source->m_inputs.imcus[m_range.partition];
        if (m_source->m_storage_index && !m_source->m_inputs.predicates.empty() &&
            imcu->can_skip_imcu(m_source->m_inputs.predicates)) {
          RAPID_COUNT(query_storage_index_skipped_imcus_total, 1);
          m_has_range = false;
          continue;
        }
      }

      if (m_offset >= m_range.count) {
        m_has_range = false;
        continue;
      }

      auto &imcu = m_source->m_inputs.imcus[m_range.partition];
      bool failed{false};
      const size_t count = std::min(capacity, m_range.count - m_offset);
      const size_t slice_offset = m_offset;
      std::string varlen_scratch;
      // scan() takes a physical range length, so selective filters cannot run
      // into a neighbouring claim. Its mutation lock encloses all slot copies.
      imcu->scan(
          &m_context, m_range.begin + slice_offset, count, m_source->m_inputs.predicates, m_source->m_projection,
          [&](row_id_t id, const std::vector<const uchar *> &values) {
            if (failed) return;

            for (size_t col = 0; col < chunk.columns.size(); ++col) {
              const uchar *value = values[col];
              if (!chunk.columns[col].varlen_capable()) {
                if (!chunk.columns[col].add(value, value ? chunk.columns[col].width() : 0, value == nullptr)) {
                  failed = true;
                  return;
                }

                continue;
              }

              if (value == nullptr) {
                if (!chunk.columns[col].add_varlen(nullptr, 0, true)) {
                  failed = true;
                  return;
                }

                continue;
              }

              Imcs::CU *cu = imcu->get_cu(m_source->m_fields[col]->field_index());
              const uchar *payload{nullptr};
              size_t payload_len{0};
              if (cu == nullptr || !cu->copy_varlen_cell(value, varlen_scratch, &payload, &payload_len) ||
                  !chunk.columns[col].add_varlen(payload, payload_len, false)) {
                failed = true;
                return;
              }
            }

            chunk.ordinals.push_back(m_source->m_ordinal_bases[m_range.partition] + id - imcu->get_start_row());
          },
          SIZE_MAX,
          [&](size_t start, const uint16_t *offsets, size_t rows) {
            if (failed || !Imcs::AppendScanColumns(m_context, start, offsets, rows, chunk.columns, nullptr))
              return false;

            const uint64_t base = m_source->m_ordinal_bases[m_range.partition] + start;
            for (size_t i = 0; i < rows; ++i) chunk.ordinals.push_back(base + (offsets ? offsets[i] : i));
            return true;
          });
      // scan() has returned: the shared mutation lock is no longer held.
      // Hashing, joins, expression evaluation and spill I/O run only here.
      if (failed) {
        context.Fail();
        return ParallelResultType::kFinished;
      }

      m_offset += count;
      if (chunk.ordinals.empty()) continue;

      chunk.rows = chunk.ordinals.size();
      return ParallelResultType::kHaveMoreOutput;
    }
  }

 private:
  TableScanSource *m_source;
  ResMgmt::BoundedMemoryResource::Reservation m_scratch;
  Rapid_scan_context m_context;
  MorselRange m_range;
  size_t m_offset{0};
  bool m_has_range{false};
};

std::unique_ptr<LocalSourceState> TableScanSource::CreateLocalState(ExecutionContext &context) {
  return std::make_unique<LocalState>(this, context);
}

IndexScanSource::IndexScanSource(ResMgmt::BoundedMemoryResource *memory, const Rapid_scan_context *snapshot,
                                 const std::vector<std::shared_ptr<Imcs::Imcu>> &imcus,
                                 const std::vector<std::unique_ptr<Imcs::Predicate>> &predicates,
                                 const std::pmr::vector<Field *> &fields, Imcs::Index::ART *index)
    : m_inputs(MakeScanInputs(snapshot, imcus, predicates)),
      m_fields(fields, memory),
      m_projection_charge(memory, fields.size() * sizeof(uint32_t)),
      m_offsets(memory),
      m_runs(memory) {
  m_projection.reserve(fields.size());
  for (auto *field : fields) m_projection.push_back(field->field_index());

  // Same storage scratch shape as TableScanSource: predicates and the row gather
  // are the only allocations a worker makes on top of the pipeline buffers.
  size_t projected_width{0}, max_width{0}, depth{0};
  for (auto *field : fields) projected_width += Utils::Util::normalized_length(field);

  for (const auto &imcu : m_inputs.imcus) {
    if (!imcu) continue;

    for (size_t col = 0; col < imcu->get_column_count(); ++col) {
      const auto *cu = imcu->get_cu(col);
      if (cu && cu->field()) max_width = std::max<size_t>(max_width, cu->field()->pack_length());
    }

    break;  // Every IMCU shares the table schema.
  }

  const auto visit = [&](const auto &self, const Imcs::Predicate *pred, size_t level) -> void {
    depth = std::max(depth, level);
    if (pred && pred->is_compound())
      for (const auto &child : static_cast<const Imcs::Compound_Predicate *>(pred)->children)
        self(self, child.get(), level + 1);
  };
  for (const auto &predicate : m_inputs.predicates) visit(visit, predicate.get(), 1);
  constexpr size_t scan_rows{ParallelSource::kBatchRows};
  m_storage_scratch_bytes =
      2 * (fields.size() * (sizeof(VisibleCell) + 3 * sizeof(void *)) + projected_width + 4 * max_width +
           scan_rows * sizeof(const uchar *) + (depth + 3) * (sizeof(bit_array_t) + (scan_rows + 7) / 8) +
           m_inputs.schema_name.size() + m_inputs.table_name.size() + 256);

  // scan_rows_vectorized requires a std::vector for the gather offsets.
  m_storage_scratch_bytes += scan_rows * sizeof(uint32_t);

  // Allocation failures are reported as an empty source: callers abandon the
  // parallel phase for the serial scan, which owns its own error path.
  try {
    Collect(index);
  } catch (const std::bad_alloc &) {
    m_offsets.clear();
    m_runs.clear();
    m_overflow = false;
    m_collect_failed = true;
  }
}

void IndexScanSource::Collect(Imcs::Index::ART *index) {
  // Each run covers at most one claim of consecutive candidates from a
  // single IMCU in index order.
  std::pmr::vector<Run> runs(m_runs.get_allocator().resource());
  std::pmr::vector<uint32_t> offsets(m_offsets.get_allocator().resource());
  std::pmr::vector<ImcuRange> ranges(m_offsets.get_allocator().resource());
  if (!ShannonBase::Utils::Reserve(ranges, m_inputs.imcus.size())) {
    m_collect_failed = true;
    return;
  }

  for (size_t idx = 0; idx < m_inputs.imcus.size(); ++idx) {
    const auto &imcu = m_inputs.imcus[idx];
    if (!imcu) continue;

    const row_id_t start = imcu->get_start_row();
    ranges.push_back({start, start + imcu->get_row_count(), idx});
  }

  std::sort(ranges.begin(), ranges.end(), [](const ImcuRange &a, const ImcuRange &b) { return a.start < b.start; });

  Imcs::Index::Art_Iterator walk(index);
  walk.init_scan(nullptr, 0, true, nullptr, 0, false);
  row_id_t ids[128];
  size_t next{0}, available{0};
  size_t current_imcu = std::numeric_limits<size_t>::max();
  uint64_t ordinal{0};
  const ImcuRange *range{nullptr};
  for (;;) {
    if (next == available) {
      available = walk.read_rowids(ids, std::size(ids), false);
      if (!available) break;
      next = 0;
    }
    const row_id_t rowid = ids[next++];
    if (rowid == INVALID_ROW_ID) continue;
    // A killed coordinator abandons the walk without paying for the rest of the
    // index; the caller then falls through to the serial path.
    if (m_inputs.owner_thd && m_inputs.owner_thd->killed) return;

    if (range == nullptr || rowid < range->start || rowid >= range->end) {
      const auto it = std::upper_bound(ranges.begin(), ranges.end(), rowid,
                                       [](row_id_t id, const ImcuRange &candidate) { return id < candidate.start; });
      if (it == ranges.begin()) continue;

      const ImcuRange *previous = &*(it - 1);
      if (rowid < previous->start || rowid >= previous->end) continue;

      range = previous;
    }
    // A clustered walk can stay inside one IMCU for tens of thousands of
    // rows. Split the run without changing its position in index order.
    if (runs.empty() || range->index != current_imcu || runs.back().count == ParallelScanState::kClaimRows) {
      current_imcu = range->index;
      runs.push_back({current_imcu, ordinal, offsets.size(), 0});
    }

    Run &run = runs.back();
    const auto offset = static_cast<uint32_t>(rowid - range->start);
    if (run.count && run.contiguous && offset != offsets[run.begin] + run.count) {
      // A gap or duplicate invalidates just this run, including its prefix.
      run.contiguous = false;
      for (size_t i = 1; i < run.count; ++i) offsets.push_back(offsets[run.begin] + i);
    }
    if (!run.count || !run.contiguous) offsets.push_back(offset);
    ++run.count;
    ++ordinal;
    if (offsets.size() > kMaxCandidates) {
      m_collect_failed = true;
      return;
    }
    if (ordinal > kMaxPrimaryCandidates) {
      // An empty run list would look exactly like an empty index: every worker
      // would report success and the rows would be lost.
      m_overflow = true;
      return;
    }
  }

  m_offsets = std::move(offsets);
  m_runs = std::move(runs);
  m_max_ordinal = ordinal ? ordinal - 1 : 0;
}

void IndexScanSource::CommitStats() {
  THD *thd = m_inputs.owner_thd;
  if (!thd || !thd->opt_trace.is_started()) return;

  Opt_trace_object wrapper(&thd->opt_trace);
  Opt_trace_object trace(&thd->opt_trace, "rapid_parallel_index_scan");
  trace.add("candidates", static_cast<ulonglong>(m_max_ordinal + 1)).add("runs", static_cast<ulonglong>(m_runs.size()));
}

class IndexScanSource::LocalState final : public LocalSourceState {
 public:
  LocalState(IndexScanSource *source, ExecutionContext &context)
      : m_source(source), m_scratch(context.memory, source->m_storage_scratch_bytes) {
    m_context.m_thd = context.worker;
    m_context.m_trx = source->m_inputs.trx;
    m_context.m_extra_info.m_trxid = source->m_inputs.trxid;
    m_context.m_extra_info.m_scn = source->m_inputs.scn;
    m_context.m_schema_name = source->m_inputs.schema_name;
    m_context.m_table_name = source->m_inputs.table_name;
    m_context.limit = 0;
    m_gather.reserve(ParallelSource::kBatchRows);
  }

  ParallelResultType GetData(ExecutionContext &context, DataChunk &chunk) override {
    if (context.Cancelled()) return ParallelResultType::kFinished;

    if (!m_checked_flags) {
      m_checked_flags = true;
      if (m_source->m_collect_failed) {
        context.RequestSerialRetry();
        return ParallelResultType::kFinished;
      }

      if (m_source->m_overflow) {
        context.Fail();
        return ParallelResultType::kFinished;
      }

      if (m_source->m_runs.empty()) return ParallelResultType::kFinished;
    }

    if (!chunk.Prepare(m_source->m_fields, ParallelSource::kBatchRows)) {
      context.Fail();
      return ParallelResultType::kFinished;
    }

    constexpr size_t capacity{ParallelSource::kBatchRows};
    chunk.ordinals.reserve(capacity);
    for (;;) {
      if (context.Cancelled()) return ParallelResultType::kFinished;

      if (!m_has_run) {
        const size_t run_index = m_source->m_next_run.fetch_add(1, std::memory_order_relaxed);
        if (run_index >= m_source->m_runs.size()) return ParallelResultType::kFinished;

        const Run &run = m_source->m_runs[run_index];
        if (run.imcu >= m_source->m_inputs.imcus.size()) {
          context.Fail();
          return ParallelResultType::kFinished;
        }

        if (!m_source->m_inputs.imcus[run.imcu]) continue;

        m_run_index = run_index;
        m_offset = 0;
        m_has_run = true;
        m_context.rows_returned = 0;
      }

      const Run &run = m_source->m_runs[m_run_index];
      if (m_offset >= run.count) {
        m_has_run = false;
        continue;
      }

      const auto &imcu = m_source->m_inputs.imcus[run.imcu];
      const size_t slice_offset = m_offset;
      const size_t count = std::min(capacity, run.count - slice_offset);
      // scan_rows_vectorized() reports rows in the order their offsets were
      // given, so a single cursor over the run maps every callback back to the
      // ordinal that candidate had in index order.
      const uint32_t *base = m_source->m_offsets.data() + run.begin;
      if (run.contiguous) {
        m_gather.resize(count);
        std::iota(m_gather.begin(), m_gather.end(), *base + slice_offset);
      } else {
        m_gather.assign(base + slice_offset, base + slice_offset + count);
      }
      const uint32_t *offsets = m_gather.data();
      size_t next_candidate{0};
      bool failed{false};
      std::string varlen_scratch;
      const auto collect = [&](row_id_t id, const std::vector<const uchar *> &values) {
        if (failed) return;

        const row_id_t start = imcu->get_start_row();
        if (id < start) {
          failed = true;
          return;
        }

        const uint32_t offset_in_imcu = static_cast<uint32_t>(id - start);
        while (next_candidate < count && offsets[next_candidate] != offset_in_imcu) ++next_candidate;
        if (next_candidate == count) {
          failed = true;
          return;
        }

        for (size_t col = 0; col < chunk.columns.size(); ++col) {
          const uchar *value = values[col];
          if (!chunk.columns[col].varlen_capable()) {
            if (!chunk.columns[col].add(value, value ? chunk.columns[col].width() : 0, value == nullptr)) {
              failed = true;
              return;
            }

            continue;
          }

          if (value == nullptr) {
            if (!chunk.columns[col].add_varlen(nullptr, 0, true)) {
              failed = true;
              return;
            }

            continue;
          }

          Imcs::CU *cu = imcu->get_cu(m_source->m_fields[col]->field_index());
          const uchar *payload{nullptr};
          size_t payload_len{0};
          if (cu == nullptr || !cu->copy_varlen_cell(value, varlen_scratch, &payload, &payload_len) ||
              !chunk.columns[col].add_varlen(payload, payload_len, false)) {
            failed = true;
            return;
          }
        }

        chunk.ordinals.push_back(run.ordinal + slice_offset + next_candidate);
        ++next_candidate;
      };
      if (run.contiguous) {
        imcu->scan(&m_context, *offsets, count, m_source->m_inputs.predicates, m_source->m_projection, collect,
                   SIZE_MAX, [&](size_t start, const uint16_t *selected, size_t rows) {
                     if (failed || !Imcs::AppendScanColumns(m_context, start, selected, rows, chunk.columns, nullptr))
                       return false;
                     for (size_t i = 0; i < rows; ++i) {
                       next_candidate = start - *offsets + (selected ? selected[i] : i) + 1;
                       chunk.ordinals.push_back(run.ordinal + slice_offset + next_candidate - 1);
                     }
                     return true;
                   });
      } else {
        imcu->scan_rows_vectorized(&m_context, m_gather, m_source->m_inputs.predicates, m_source->m_projection,
                                   collect);
      }
      if (failed) {
        context.Fail();
        return ParallelResultType::kFinished;
      }

      m_offset += count;
      if (chunk.ordinals.empty()) continue;

      chunk.rows = chunk.ordinals.size();
      return ParallelResultType::kHaveMoreOutput;
    }
  }

 private:
  IndexScanSource *m_source;
  ResMgmt::BoundedMemoryResource::Reservation m_scratch;
  Rapid_scan_context m_context;
  std::vector<uint32_t> m_gather;
  size_t m_run_index{0};
  size_t m_offset{0};
  bool m_has_run{false};
  bool m_checked_flags{false};
};

std::unique_ptr<LocalSourceState> IndexScanSource::CreateLocalState(ExecutionContext &context) {
  return std::make_unique<LocalState>(this, context);
}
}  // namespace Parallel
}  // namespace Executor
}  // namespace ShannonBase
