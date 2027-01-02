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
#ifndef __SHANNONBASE_FILTER_ITERATOR_H__
#define __SHANNONBASE_FILTER_ITERATOR_H__

#include "storage/rapid_engine/executor/iterators/iterator.h"

namespace ShannonBase {
namespace Executor {
class RuntimeJoinKeySet;
// Batch-preserving FILTER adapter: the fast path keeps a physical selection, and
// ReadBatch() is the explicit dense boundary. Unsupported layouts fall back to the
// ordinary row path but still return a batch.
class VectorizedFilterIterator final : public RowIterator, public BatchReadable {
 public:
  // Batch transport vocabulary shared with the executor namespace.
  using SelectionVector = ::ShannonBase::Executor::SelectionVector;

  VectorizedFilterIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source, Item *condition,
                           double estimated_rows = -1.0)
      : RowIterator(thd),
        m_reservation(ResMgmt::reserve_query_memory(
            thd, ResMgmt::QueryMemoryOperator::kBatchTransport,
            std::min<size_t>(Optimizer::Utils::hash_join_memory_budget(thd), 256 * SHANNON_KB))),
        m_memory(m_reservation.bytes()),
        m_source(std::move(source)),
        m_condition(condition),
        m_condition_fields(&m_memory),
        m_condition_chunk_map(&m_memory),
        m_condition_decode(&m_memory),
        m_selection(&m_memory),
        m_input_selection(&m_memory),
        m_null_tables(&m_memory),
        m_batch_nulls(&m_memory),
        m_lookahead_nulls(&m_memory),
        m_simd_selection(&m_memory),
        m_lookahead_chunks(&m_memory),
        m_cardinality(estimated_rows) {}

  bool Init() override;
  int Read() override;

  void SetNullRowFlag(bool is_null_row) override;
  void StartPSIBatchMode() override;
  void EndPSIBatchModeIfStarted() override;
  void UnlockRow() override;

  int ReadBatch(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity, size_t &rows_read) override;

  int ReadSelectedBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows_read,
                        std::pmr::vector<uint32_t> &selection) override;

  std::shared_ptr<Compress::Dictionary> Dictionary(const Field *field) const override {
    return m_batch_source ? m_batch_source->Dictionary(field) : nullptr;
  }

  bool PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row, size_t total_rows) override;

  bool BatchNullRow(TABLE *table, size_t row) const override;

  bool PreservesBatchNullRows() const override {
    auto *source = dynamic_cast<BatchReadable *>(m_source->real_iterator());
    return source && source->PreservesBatchNullRows();
  }

  bool ParallelSource() const override { return true; }

  static bool PushJoinKeysToScan(Parallel::ParallelSource *source, Field *key, const RuntimeJoinKeySet &keys);

  // Builds a FilterSource over a child parallel source. Refuses once execution
  // has started, while pushed-back rows remain, or when the condition reads a
  // column outside `fields`.
  std::unique_ptr<Parallel::ParallelSource> CreateParallelSource(ResMgmt::BoundedMemoryResource *memory,
                                                                 const std::pmr::vector<Field *> &fields) override;

  // Local dictionary and date filters preserve physical row positions in
  // ReadSelectedBatch. Correlated/residual filters must rebind each probe.
  BatchReadable *LocalLookupInput(TABLE *table) const;

  // Batch lookup joins compile the condition on the coordinator instead of
  // re-binding TABLE buffers per probe.
  Item *condition() const { return m_condition; }
  BatchReadable *batch_input() const { return m_batch_source; }

  // Cumulative counters for the current execution; Init() resets them.
  const VectorizedOperatorStats &stats() const { return m_stats; }

  // Rows decoded into MySQL Fields on the scalar fallback path.
  size_t row_materializations() const { return m_stats.row_materializations; }

  // Rows evaluated by the SIMD or scalar predicate kernels.
  size_t vectorized_predicate_rows() const { return m_stats.simd_rows + m_stats.scalar_fallback_rows; }

 private:
  // Rows to observe before deciding whether two-phase deferred projection pays off.
  static constexpr size_t kLateDecisionRows{8192};
  static bool SelectDictionaryPrefixes(Item *condition, BatchReadable *source,
                                       const std::pmr::vector<ColumnChunk> &chunks, size_t rows,
                                       const std::pmr::vector<uint32_t> &input, std::pmr::vector<uint32_t> &output);

  // Single-column fast path: signed LONG/LONGLONG against an integer constant,
  // or NEWDATE BETWEEN two DATE constants. Anything else stays on the
  // expression engine.
  enum class SimplePredicateOp : uint8_t { NONE = 0, EQ, NE, LT, LE, GT, GE, DATE_BETWEEN };

  // Bound per-batch fast-path plan for one column, distinct from the
  // SQL-level Imcs::Simple_Predicate tree node. CompileSimplePredicate fills
  // it only when the condition matches the two shapes above; otherwise it
  // stays invalid and m_expression handles the condition.
  // EvaluateSimplePredicateBatch() resolves field to chunk_idx for the current
  // batch and runs the SIMD kernel directly on the ColumnChunk, honouring its
  // null bitmap and selection.
  struct SimplePredicate {
    SimplePredicateOp op{SimplePredicateOp::NONE};
    // Inclusive upper packed NEWDATE bound for DATE_BETWEEN; lower is integer_constant.
    uint32_t upper_date{0};
    // Column the condition compares; also validated against chunk.source_field().
    Field *field{nullptr};
    // Bound constant, or the inclusive lower packed date for DATE_BETWEEN.
    longlong integer_constant{0};
    // Index of the resolved chunk in the current batch; out of range when unresolved.
    size_t chunk_idx{static_cast<size_t>(-1)};
    // False when the condition is not eligible for this fast path.
    bool valid{false};
  };

  // Collects the distinct fields referenced by the condition for projection
  // checks; returns true on allocation failure.
  bool CollectConditionFields();
  // Builds SimplePredicate from the top-level condition, or leaves it invalid.
  void CompileSimplePredicate();
  // Derives a dictionary-code mask predicate when the condition is a safe
  // string comparison/LIKE on a dictionary-encoded column.
  void CompileDictionaryPredicate(Item *condition, bool like_only);
  bool EvaluateDictionaryPredicateBatch(const std::pmr::vector<ColumnChunk> &chunks, size_t rows);
  bool EvaluateSimplePredicateBatch(const std::pmr::vector<ColumnChunk> &chunks, size_t rows);
  // Resolves each condition field to its column index and dictionary for the
  // current batch; false when the layout cannot serve the filter.
  bool BuildConditionChunkMap(const std::pmr::vector<ColumnChunk> &chunks);
  bool MaterializeConditionRow(const std::pmr::vector<ColumnChunk> &chunks, size_t row);
  // Materializes one chunk value into its Field: dictionary code or packed image.
  bool StoreChunkValue(Field *field, const ColumnChunk &chunk, size_t row, bool pack_image,
                       Compress::Dictionary *dictionary);
  // True when at least one projected column can be deferred; width only enters the
  // break-even that ReadSelectedBatchImpl() measures.
  bool HasDeferredColumn(const std::pmr::vector<ColumnChunk> &chunks) const;
  // Bytes per row the first pass actually skips (a dictionary column counts its code).
  size_t DeferredBytesPerRow(const std::pmr::vector<ColumnChunk> &chunks);
  int ReadSelectedBatchImpl(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows_read,
                            std::pmr::vector<uint32_t> &selection);
  int ReadBatchViaRows(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity, size_t &rows_read);
  bool DrainLookahead(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity, size_t *rows_read);

  // Parallel source adapter that re-evaluates this filter's predicates per worker.
  class FilterSource final : public Parallel::ParallelSource {
   public:
    explicit FilterSource(ResMgmt::BoundedMemoryResource *memory) : programs(memory), fields(memory) {}

    // Compiles the condition into one program per AND conjunct.
    bool Compile(Item *condition);

    size_t MaxThreads() const override;
    void CommitStats() override;

    uint64_t MaxOrdinal() const override { return child->MaxOrdinal(); }

    bool ProducesUniqueRows() const override { return child && child->ProducesUniqueRows(); }

    size_t LocalStateBytes() const override;
    std::unique_ptr<Parallel::LocalSourceState> CreateLocalState(Parallel::ExecutionContext &context) override;

    // Child transport source feeding rows to each worker.
    std::unique_ptr<Parallel::ParallelSource> child;
    // Immutable predicate program, one per AND conjunct, copied into every
    // worker's LocalState.
    std::pmr::vector<VectorizedExpression> programs;
    // Projected fields this source was created for.
    std::pmr::vector<Field *> fields;

   private:
    class LocalState;
  };

  ResMgmt::MemoryBudget::Reservation m_reservation;
  ResMgmt::BoundedMemoryResource m_memory;

  unique_ptr_destroy_only<RowIterator> m_source{nullptr};
  Item *m_condition{nullptr};
  BatchReadable *m_batch_source{nullptr};

  std::pmr::vector<Field *> m_condition_fields;
  struct ConditionChunk {
    size_t index;
    std::shared_ptr<Compress::Dictionary> dictionary;
  };
  std::pmr::vector<ConditionChunk> m_condition_chunk_map;
  std::pmr::vector<char> m_condition_decode;

  // Selected logical rows for the current batch.
  SelectionVector m_selection;

  // Scratch for child read selections, table-level NULL-complement flags (one
  // bit per table in m_null_tables), and SIMD predicate matches.
  std::pmr::vector<uint32_t> m_input_selection;
  std::pmr::vector<TABLE *> m_null_tables;
  std::pmr::vector<uint64_t> m_batch_nulls, m_lookahead_nulls;
  std::pmr::vector<size_t> m_simd_selection;

  // Compiled fast-path predicate and the condition/source identity it was
  // compiled for. Reused across Init()s only for deterministic conditions.
  SimplePredicate m_simple_predicate;
  bool m_condition_compiled{false};
  Item *m_compiled_condition{nullptr};
  BatchReadable *m_compiled_source{nullptr};

  // Dictionary predicate and cached per-code mask. The mask is rebuilt when
  // the dictionary object or its generation changes. m_filter_invocations is
  // capped at 2 and lets a re-probed filter spend a larger mask budget.
  std::unique_ptr<Imcs::Predicate> m_dictionary_predicate{nullptr};
  Field *m_dictionary_field{nullptr};
  std::shared_ptr<Compress::Dictionary> m_dictionary_cache;
  std::shared_ptr<const std::vector<uint8_t>> m_dictionary_mask;
  std::shared_ptr<Compress::Dictionary> m_dictionary_mask_source;
  uint64_t m_dictionary_mask_generation{0};
  uint8_t m_filter_invocations{0};
  bool m_dictionary_residual{false};
  // Compiled residual expression program for non-fast-path conditions.
  VectorizedExpression m_expression{&m_memory};

  // Rows pushed back by the consumer, drained before the next child read.
  std::pmr::vector<ColumnChunk> m_lookahead_chunks;

  size_t m_lookahead_start{0};
  size_t m_lookahead_count{0}, m_batch_capacity{0};
  bool m_replayed_row{false};

  // Two-phase read bookkeeping: measured on the first full batch, then held.
  size_t m_late_input_rows{0};
  size_t m_late_kept_rows{0};

  // Bytes per row the first pass skips; break-even is width / (width + cost).
  size_t m_late_width{0};
  size_t m_late_dictionary_columns{0};
  bool m_late_decided{false};
  bool m_late_disabled{false};

  VectorizedOperatorStats m_stats;
  CardinalityObservation m_cardinality;
};
}  // namespace Executor
}  // namespace ShannonBase
#endif  //__SHANNONBASE_FILTER_ITERATOR_H__
