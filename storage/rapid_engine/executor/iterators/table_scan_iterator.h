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
#ifndef __SHANNONBASE_TABLE_SCAN_ITERATOR_H__
#define __SHANNONBASE_TABLE_SCAN_ITERATOR_H__

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "sql/iterators/basic_row_iterators.h"
#include "sql/iterators/row_iterator.h"
#include "sql/mem_root_array.h"
#include "storage/rapid_engine/executor/iterators/expression_iterator.h"
#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/imcs/cu.h"
#include "storage/rapid_engine/imcs/index/iterator.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/imcs/table0view.h"
#include "storage/rapid_engine/include/rapid_arch_inf.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/utils/decimal_native.h"

namespace ShannonBase {
namespace Imcs {
namespace Index {
class ART;
}
}  // namespace Imcs
}  // namespace ShannonBase

namespace ShannonBase {
namespace Executor {
class RuntimeJoinKeySet;
namespace Parallel {

// Owned copy of what a parallel scan needs from the cursor: the IMCUs stay
// alive through shared_ptr, predicates are cloned, and the snapshot metadata
// is copied. Only the foreground THD pointer remains borrowed for its
// statement-scoped lifetime (used to observe KILL during index collection).
struct ScanInputs {
  static ScanInputs Capture(const Rapid_scan_context *snapshot, const std::vector<std::shared_ptr<Imcs::Imcu>> &imcus,
                            const std::vector<std::unique_ptr<Imcs::Predicate>> &predicates);

  Transaction *trx{nullptr};
  Transaction::ID trxid{0};
  Transaction::ID scn{0};
  std::string schema_name, table_name;
  std::vector<std::shared_ptr<Imcs::Imcu>> imcus;
  std::vector<std::unique_ptr<Imcs::Predicate>> predicates;
  THD *owner_thd{nullptr};
};

class TableScanSource final : public ParallelSource {
 public:
  TableScanSource(ResMgmt::BoundedMemoryResource *memory, const Rapid_scan_context *snapshot,
                  const std::vector<std::shared_ptr<Imcs::Imcu>> &imcus,
                  const std::vector<std::unique_ptr<Imcs::Predicate>> &predicates,
                  const std::pmr::vector<Field *> &fields, bool storage_index)
      : TableScanSource(memory, ScanInputs::Capture(snapshot, imcus, predicates), fields, storage_index) {}

  TableScanSource(ResMgmt::BoundedMemoryResource *memory, ScanInputs inputs, const std::pmr::vector<Field *> &fields,
                  bool storage_index);

  size_t MaxThreads() const override { return m_queue.size(); }

  uint64_t MaxOrdinal() const override { return m_max_ordinal; }

  // Every scanned row is a distinct table row, visited once.
  bool ProducesUniqueRows() const override { return true; }

  bool SetJoinKeys(Field *key, const RuntimeJoinKeySet &keys, VectorizedExpression::DateRange range);

  size_t LocalStateBytes() const override;

  std::unique_ptr<LocalSourceState> CreateLocalState(ExecutionContext &context) override;

 private:
  class LocalState;

  const RuntimeJoinKeySet *m_join_keys{nullptr};
  size_t m_key_column{0}, m_date_column{0};
  VectorizedExpression::DateRange m_range{};
  ScanInputs m_inputs;
  std::pmr::vector<Field *> m_fields;
  std::pmr::vector<uint64_t> m_ordinal_bases;
  ResMgmt::BoundedMemoryResource::Reservation m_projection_charge;
  std::vector<uint32_t> m_projection;
  ParallelScanState m_queue;
  bool m_storage_index;
  uint64_t m_max_ordinal{0};
  size_t m_storage_scratch_bytes{0};
};

// Workers take ordered windows from one cursor, then materialize independently.
class IndexScanSource final : public ParallelSource {
 public:
  IndexScanSource(ResMgmt::BoundedMemoryResource *memory, const Rapid_scan_context *snapshot,
                  const std::vector<std::shared_ptr<Imcs::Imcu>> &imcus,
                  const std::vector<std::unique_ptr<Imcs::Predicate>> &predicates,
                  const std::pmr::vector<Field *> &fields, Imcs::Index::Index<uchar, row_id_t> *index, size_t rows);

  // Transfer the pinned snapshot only to a consumer that restores key
  // order before publishing any output.
  std::unique_ptr<TableScanSource> TakeTableScan(ResMgmt::BoundedMemoryResource *memory) && {
    return std::make_unique<TableScanSource>(memory, std::move(m_inputs), m_fields, false);
  }

  size_t MaxThreads() const override { return 1 + m_max_ordinal / ParallelScanState::kClaimRows; }

  void CommitStats() override;

  uint64_t MaxOrdinal() const override { return m_max_ordinal; }

  size_t LocalStateBytes() const override;

  std::unique_ptr<LocalSourceState> CreateLocalState(ExecutionContext &context) override;

 private:
  class LocalState;

  struct ImcuRange {
    row_id_t start;
    row_id_t end;
    size_t index;
  };

  ScanInputs m_inputs;
  std::pmr::vector<Field *> m_fields;
  ResMgmt::BoundedMemoryResource::Reservation m_projection_charge;
  std::vector<uint32_t> m_projection;
  std::pmr::vector<ImcuRange> m_ranges;
  Imcs::Index::Index<uchar, row_id_t> *m_index;
  Imcs::Index::Art_Iterator m_walk;
  std::mutex m_cursor_mutex;
  uint64_t m_next_ordinal{0};
  const uint64_t m_max_ordinal;
  std::atomic<size_t> m_runs{0};
  size_t m_storage_scratch_bytes{0};
};
}  // namespace Parallel
}  // namespace Executor
}  // namespace ShannonBase

class TABLE;
struct RapidShare;

namespace ShannonBase {
namespace Executor {
// Batch-oriented table scan over columnar IMCU storage, with optional SIMD paths.
class VectorizedTableScanIterator final : public TableRowIterator, public BatchReadable {
 public:
  bool PreservesBatchNullRows() const override { return true; }

  // The random-access scan hands a batch straight from the IMCUs, so a packed
  // column can be reduced in storage. An ART walk re-orders rows and re-checks
  // keys per candidate, so it keeps materialising values.
  bool SupportsPackedReduction() const override { return m_index_no < 0 && m_filter == nullptr; }

  VectorizedTableScanIterator(THD *thd, TABLE *mtable, double expected_rows, ha_rows *examined_rows,
                              std::unique_ptr<Imcs::Predicate> predicate = nullptr,
                              const std::vector<uint32_t> &projection = {}, ha_rows limit = HA_POS_ERROR,
                              ha_rows offset = 0, bool use_storage_index = false, int index_no = -1,
                              bool reverse = false);

  ~VectorizedTableScanIterator() override;
  bool Init() override;
  int Read() override;

  // Fills up to `capacity` rows straight from ha_rapid, bypassing the row format.
  // One slot per TABLE field in field-index order; unprojected slots are invalid.
  int ReadBatch(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity, size_t &rows_read) override;
  bool SupportsLateMaterialization() const;
  int ReadPredicateBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows,
                         const std::pmr::vector<Field *> &fields);
  int CompleteProjection(std::pmr::vector<ColumnChunk> &chunks, const std::pmr::vector<uint32_t> &selection);

  // Synchronous consumer: the callback and its owner never escape this call.
  // 1 keeps the row, 0 rejects it, and -1 reports an execution error.
  // Batch row filter: fills `selection` with the kept row indexes of the
  // batch; returns 0 on success and a negative value on failure.
  using RuntimeFilter = int (*)(void *, const std::pmr::vector<ColumnChunk> &, size_t, std::pmr::vector<uint32_t> &);

  bool SupportsRuntimeFilter() const { return m_limit == HA_POS_ERROR && m_offset == 0 && !m_filter; }

  int ReadFilteredBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows_read,
                        std::pmr::vector<uint32_t> &selection, void *owner, RuntimeFilter filter,
                        const std::vector<std::unique_ptr<Imcs::Predicate>> *join_range);

  bool ParallelSource() const override { return true; }

  std::shared_ptr<Compress::Dictionary> Dictionary(const Field *field) const override;
  std::unique_ptr<Parallel::ParallelSource> CreateParallelSource(ResMgmt::BoundedMemoryResource *memory,
                                                                 const std::pmr::vector<Field *> &fields) override;

  // Buffers rows [from_row, total_rows) so the next ReadBatch() re-delivers them
  // first; called when a GROUP BY boundary falls inside a batch.
  bool PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row, size_t total_rows) override;

  void set_filter(filter_func_t filter) { m_filter = filter; }

  size_t GetCurrentBatchSize() const { return m_batch_size; }

  const VectorizedOperatorStats &GetOperatorStats() const { return m_operator_stats; }

 private:
  // Latency band of the batch-size controller: growing below kFastBatchMs keeps
  // the doubled batch under kSlowBatchMs, so the controller cannot oscillate.
  static constexpr double kSlowBatchMs{50.0};
  static constexpr double kFastBatchMs{10.0};
  static constexpr size_t kAdaptEvery{8};  // batches per decision
  static constexpr double kEwmaAlpha{0.3};
  static constexpr double kRowsCap{10000.0};
  // A batch of whole kernel blocks leaves no ragged tail block per fetch.
  static size_t AlignBatchRows(size_t rows);

  int ReadScanBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows,
                    const std::vector<std::unique_ptr<Imcs::Predicate>> *join_range);
  size_t EstimateRowSize() const;

  // True when this field is part of the scan projection.
  bool FieldRequired(uint field_idx) const;

  // Optimal batch size from the cache line, row size and expected row count.
  size_t CalculateOptimalBatchSize(double expected_rows);

  void CacheActiveFields();

  /// Resolve the IMCU owning `global_row_id`, refreshing the cached snapshot
  /// once if the current one does not contain it. Returns nullptr if unknown.
  Imcs::Imcu *LocateImcuForRow(row_id_t global_row_id);

  // Columnar storage buffers for batch processing.
  bool PreallocateColumnChunks();

  int ReadNextBatch();

  inline void ClearBatchData() {
    for (auto &chunk : m_col_chunks) chunk.clear();
  }

  /// Folds one batch into the metrics and returns its latency in ms.
  double UpdatePerformanceMetrics(std::chrono::high_resolution_clock::time_point start_time);

  /// Feedback controller for the output batch size; see the .cpp for the policy.
  void AdaptBatchSize(double batch_ms);

  /// Restart the slow-start ramp (Init / rescan).
  void ResetBatchRamp();

  // Fills table->field from the current batch row; returns 0 or an error code.
  int PopulateCurrentRow();

  // Dispatches one chunk value to the string or fixed-width handler.
  /** @return false when the value could not be produced; the scan must fail. */
  inline bool ProcessFieldData(Field *field, const ShannonBase::Executor::ColumnChunk &col_chunk, size_t rowid) {
    if (Utils::Util::is_string(field->type()) || Utils::Util::is_off_page(field)) {
      return ProcessStringField(field, col_chunk, rowid);
    }
    ProcessNumericField(field, col_chunk, rowid);
    return true;
  }

  // Strings, ENUM/SET and off-page values; dictionary codes are decoded here.
  bool ProcessStringField(Field *field, const ShannonBase::Executor::ColumnChunk &col_chunk, size_t rowid);

  // Fixed-width values go through the MySQL Field adapter.
  inline void ProcessNumericField(Field *field, const ShannonBase::Executor::ColumnChunk &col_chunk, size_t rowid) {
    if (col_chunk.holds_native_slots() && Utils::Decimal::WidthForField(field) != 0) {
      if (!Utils::Decimal::StoreSlotToField(field, col_chunk.data_fast(rowid), col_chunk.width()))
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid could not decode a DECIMAL value");
      return;
    }

    ut_a(col_chunk.width() == field->pack_length());
    field->pack(field->field_ptr(), col_chunk.data_fast(rowid), col_chunk.width());
  }

 private:
  std::shared_ptr<RapidShare> m_share;
  Imcs::RpdTable *m_rpd_table{nullptr};

  //  these fields came from optimized plan.
  std::unique_ptr<Imcs::Predicate> m_pushed_predicate{nullptr};
  std::vector<uint32_t> m_projected_columns;
  ha_rows m_limit{HA_POS_ERROR};
  ha_rows m_offset{0};
  bool m_use_storage_index{false};

  // >= 0 when the plan asked for an ordered index scan: the batch is then read
  // in key order off the ART index rather than in rowid order.
  int m_index_no{-1};
  bool m_reverse{false};

  /// Caller-owned Rows_examined counter (slow log / EXPLAIN ANALYZE); may be null.
  ha_rows *m_examined_rows{nullptr};

  // Cached IMCU snapshot for out-of-line varlen lookups: get_imcus() copies the
  // whole vector under a lock, so refresh lazily on a lookup miss only.
  std::vector<std::shared_ptr<Imcs::Imcu>> m_imcu_snapshot;
  bool m_imcu_snapshot_valid{false};

  std::pmr::vector<ShannonBase::Executor::ColumnChunk> m_col_chunks;  ///< Column chunks for batch processing
  std::vector<row_id_t> m_batch_row_ids;  ///< Real physical row id per position in m_col_chunks' current batch;

  filter_func_t m_filter;  ///< Optional filter function for row-level filtering

  size_t m_batch_size;            ///< Current batch size being used
  size_t m_opt_batch_size;        ///< Calculated optimal batch size
  size_t m_min_batch_size{0};     ///< Floor: one IMCU kernel block
  size_t m_max_batch_size{0};     ///< Ceiling: the allocated chunk capacity
  size_t m_chunk_capacity{0};     ///< Rows each output ColumnChunk was allocated for
  bool m_in_ramp{true};           ///< Slow start still running
  double m_batch_ms_ewma{0.0};    ///< Windowed batch latency, reset on every resize
  size_t m_adapt_samples{0};      ///< Batches folded into the EWMA since the last decision
  size_t m_curr_batch_size{0};    ///< Size of the current batch being processed
  size_t m_curr_row_in_batch{0};  ///< Current row index within the batch
  bool m_batch_exhausted{true};   ///< Flag indicating if current batch is fully processed
  bool m_eof_reached{false};      ///< Flag indicating end of data has been reached

  std::vector<Field *> m_active_fields;  ///< Cached pointers to active fields for faster access
  std::vector<uint> m_field_indices;     ///< Field indices for column mapping
  bool m_fields_cached{false};           ///< Flag indicating if field caching is complete
  std::string m_str_buf;

  // Timing, throughput and error counters for adaptive tuning.
  struct PerformanceMetrics {
    std::chrono::high_resolution_clock::time_point start_time;       ///< Start time of current operation
    std::chrono::high_resolution_clock::time_point last_batch_time;  ///< Time when last batch completed
    size_t total_rows{0};                                            ///< Total rows processed so far
    size_t total_batches{0};                                         ///< Total batches processed so far
    size_t error_count{0};                                           ///< Count of errors encountered
    double avg_batch_time{0.0};                                      ///< Average time per batch in milliseconds
    double total_read_time{0.0};                                     ///< Total time spent reading data

    // Called at the start of a new scan.
    void reset() {
      start_time = std::chrono::high_resolution_clock::now();
      last_batch_time = start_time;
      total_rows = 0;
      total_batches = 0;
      error_count = 0;
      avg_batch_time = 0.0;
      total_read_time = 0.0;
    }
  };

  mutable PerformanceMetrics m_metrics;  ///< Instance of performance metrics for this iterator
  VectorizedOperatorStats m_operator_stats;
  CardinalityObservation m_cardinality;

  // When VectorizedAggregateIterator detects a GROUP BY boundary mid-batch,
  // it pushes the tail rows back here.  The next ReadBatch() drains this
  // buffer before issuing a new rnd_next() to the handler.
  std::pmr::vector<ColumnChunk> m_lookahead_chunks;  ///< Copy of pushed-back chunk tails
  size_t m_lookahead_start{0};                       ///< First unconsumed row in lookahead
  size_t m_lookahead_count{0};                       ///< Number of rows remaining in lookahead
};
}  // namespace Executor
}  // namespace ShannonBase
#endif  // __SHANNONBASE_TABLE_SCAN_ITERATOR_H__
