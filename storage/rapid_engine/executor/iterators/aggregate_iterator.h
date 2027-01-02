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
/** The basic iterator class for IMCS. Original from AggregateIterator in SQL Layer.
 */
#ifndef __SHANNONBASE_TABLE_AGGREGATE_ITERATOR_H__
#define __SHANNONBASE_TABLE_AGGREGATE_ITERATOR_H__

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <list>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <boost/unordered/unordered_flat_set.hpp>

#include "sql/filesort.h"
#include "sql/item_sum.h"
#include "sql/iterators/basic_row_iterators.h"
#include "sql/iterators/row_iterator.h"
#include "sql/iterators/timing_iterator.h"
#include "sql/mem_root_array.h"
#include "sql/pack_rows.h"
#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/executor/iterators/runtime_join_key_set.h"
#include "storage/rapid_engine/imcs/cu.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/imcs/table0view.h"
#include "storage/rapid_engine/include/rapid_arch_inf.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/resource_management/io_scheduler.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"
#include "storage/rapid_engine/utils/decimal_native.h"

// Callers drive this like any other RowIterator: Init(), then Read() until
// HA_ERR_END_OF_FILE. BatchRead is used when the source is a BatchReadable.
class TABLE;

namespace ShannonBase {
enum class AggregateStrategy : uint8_t;

namespace Executor {
namespace detail {
/**
  Canonical byte encoding of a hash-aggregate GROUP BY row.

  The row and batch input paths both serialize keys through this codec, and
  spilled groups retain those bytes for rebuilding. Keeping the layout in one
  class makes the byte-for-byte contract explicit.
 */
class HashGroupKeyCodec final {
 public:
  // Types whose packed image already is a canonical equality key.
  static bool IsRawBytesType(enum_field_types type);
  // Types the batch path can encode straight from its column chunk.
  static bool IsBatchFieldType(enum_field_types type);
  // Types that need Field::make_sort_key() to become collation-comparable bytes.
  static bool NeedsSortKey(enum_field_types type);
  // Upper bound on the bytes Field::make_sort_key() writes for `field`.
  static size_t SortKeyLength(const Field *field);

  static void AppendNullMarker(std::pmr::string *key, bool is_null);
  // Encodes one non-NULL field value in the canonical layout.
  static bool AppendValue(std::pmr::string *key, Field *field);
  // Batch fast paths: encode a value already extracted from its column chunk.
  static void AppendIntValue(std::pmr::string *key, enum_field_types type, longlong value);
  static void AppendRawBytesValue(std::pmr::string *key, enum_field_types type, const uchar *data, size_t width);

 private:
  static void AppendTypeTag(std::pmr::string *key, enum_field_types type);
  static void AppendInt(std::pmr::string *key, longlong value);
  static void AppendDouble(std::pmr::string *key, double value);
  static bool AppendSortKey(std::pmr::string *key, Field *field);
};
}  // namespace detail

/**
  The argument of `item` when it is an aggregate whose value the vectorized
  aggregate can evaluate into a synthetic field -- SUM/AVG/COUNT over an
  arithmetic tree of columns and constants whose exact result scale equals the
  scale it will be stored at. nullptr for anything else.

  MIN/MAX are deliberately excluded: their reduced path stores the extremum
  into the field and then calls Item_sum::aggregator_add(), which re-reads
  args[0] and would recompute the expression from whichever row's columns
  happen to be loaded.

  Declared here because the optimizer needs the same answer: CanUseHashAggregate()
  must admit exactly the shapes this iterator can execute. Restating the rule
  there would let the two drift, and a plan the executor rejects at run time
  aborts the query rather than falling back.
 */
Item *VectorizableAggregateValueExpr(Item_sum *item);
// Shared planning/execution gate for bare string MIN/MAX arguments.
bool VectorizableStringExtremum(Item_sum *item);

/**
 * Vectorized counterpart of AggregateIterator. It keeps the SQL layer's
 * grouping semantics -- the same state machine, the same rollup handling and the
 * same pack_rows save/restore -- and adds two execution strategies plus a batch
 * ingestion mode on top of them.
 *
 * Streaming (input already grouped)
 *   The classic problem is unchanged: the end of a group is only known once the
 *   first row of the _next_ group arrives, so that row has to be packed away and
 *   the previous one restored before the group can be emitted.
 *
 *     t1.a  t1.b                                       SUM(b)
 *      1     1     <-- first row, save it                1
 *      1     2                                           3
 *      2     1     <-- group changed, save row
 *     [1     1]    <-- restore first row, output         6
 *                      reset aggregate              -->  0
 *     [2     1]    <-- restore new row, process it       1
 *
 *   m_first_row_this_grp / m_first_row_next_grp hold those two images. Rows
 *   arrive either one at a time or as a batch (`m_batch_source`), which is what
 *   lets a group span batches: the unused tail of a batch is retained in
 *   m_streaming_group_chunks instead of being handed back to the child, because
 *   a small group would otherwise force the same bytes to be read and copied
 *   again for every group.
 *
 * Hash (unordered GROUP BY)
 *   The group key is serialised once per row into m_hash_key_scratch (int32,
 *   int64, raw bytes, dictionary code or a generic Field image, decided ahead of
 *   time in m_group_key_fields), and every group's aggregates live in a
 *   HashArena: a hash index over the 64-bit hash plus the canonical key stored
 *   once in GroupState. The arena is allocated through HashMemoryResource, so
 *   the operator's memory budget is a hard boundary rather than a target: an
 *   allocation that would cross it throws std::bad_alloc before the upstream
 *   allocator runs, which the caller turns into either eviction or a spill,
 *   never into an OOM.
 *
 *   When the budget cannot be reclaimed, groups are spilled to
 *   m_hash_spill_partitions (kHashSpillFanout partitions, kHashSpillDepth deep)
 *   and re-aggregated one partition at a time. ORDER BY is preserved by carrying
 *   HashGroupOrderValue with each group and merge-sorting the runs on the way
 *   back in, so a spilled hash aggregate still emits rows in the order the plan
 *   asked for.
 *
 * Vectorization
 *   Only aggregates whose exact result scale equals the scale they are stored at
 *   take the vectorized route (IsSimpleAggregate(); the gate is shared with the
 *   optimizer through VectorizableAggregateValueExpr()). Those update the
 *   Item_sum directly instead of re-driving aggregator_add(), which would
 *   re-read args[0] from whichever row happens to be current. Everything else
 *   falls through to the row path, group by group, so a plan can never be
 *   rejected at run time for a shape the optimizer accepted.
 *
 * Scalar keys (expression GROUP BY)
 *   Plain Field keys are serialised directly (see Hash above). When the ORDER
 *   tuple in m_hash_output_order contains anything else -- an expression, a
 *   function call, or a value whose comparison needs MySQL's collation/weight
 *   rules -- m_scalar_keys adopts the Filesort descriptor the planner already
 *   built for that tuple. make_sortkey() then produces the key bytes, and the
 *   same descriptor supplies Field::cmp()/cmp_varlen_keys() for comparison, so
 *   grouping equality and ORDER BY direction match the server's sort exactly
 *   instead of being reimplemented here. This path is serial and restores the
 *   referenced fields from each row, because make_sortkey() evaluates Items
 *   against TABLE buffers; parallel group builds and the batch fast paths are
 *   bypassed. The sort key also carries the output order, so the separate
 *   HashGroupOrderValue sidecar is not written for these groups.
 *
 * Members, by role:
 *   memory         m_memory_reservation (outlives every retained buffer, hence
 *                  declared first), m_aux_memory, m_hash_arena / m_hash_memory_
 *                  limit, HashMemoryResource, HashSpillFile (each spill file
 *                  carries its own Reservation)
 *   input          m_source, m_batch_source, m_source_supports_batch,
 *                  m_hash_input_mode (ROW or BATCH for the same algorithm)
 *   grouping       m_group_key_fields, m_group_key_fields_resolved,
 *                  m_hash_key_scratch, m_dictionary_decode_scratch,
 *                  m_scalar_keys (Filesort descriptor for expression keys)
 *   batches        m_batch_col_chunks, m_expression_chunk_scratch,
 *                  m_hash_batch_selection, m_streaming_group_chunks
 *   spill          m_hash_spilled, m_hash_spill_partitions, m_hash_spill_output,
 *                  m_initial_spill_fanout
 *   output         m_hash_output_order, HashGroupOrderValue,
 *                  m_hash_group_output_idx, m_parallel_output
 *   telemetry      m_stats (VectorizationStats) via GetStats()
 *
 * Lifecycle: Init() -> InitImpl() -> Read() -> ReadImpl(). InitImpl() decides the
 * strategy and sizes the first arenas; ReadImpl() dispatches to
 * ReadHashAggregate() or to the streaming state machine. Error codes are
 * kFatalError and kHashNeedSpill, the latter meaning "no group was modified, so
 * the current input row can be replayed from spill".
 */
class VectorizedAggregateIterator final : public RowIterator, public ResMgmt::Evictable {
  // Declared first so the reservation outlives all retained buffers.
  ResMgmt::MemoryBudget::Reservation m_memory_reservation;
  ResMgmt::BoundedMemoryResource m_aux_memory;

 public:
  static constexpr int kFatalError{1};
  static constexpr int kHashNeedSpill{2};

  static constexpr size_t kInvalidGroupIndex = static_cast<size_t>(-1);

  static constexpr size_t kHashSpillFanout{16};
  static constexpr size_t kHashMaxSpillDepth{8};

  static constexpr size_t kDefaultHashMemoryLimit = 64ULL * SHANNON_MB;

  // The remaining quarter funds auxiliary buffers outside the hash arena.
  static constexpr size_t HashArenaBudget(size_t grant) { return grant - grant / 4; }

  // Worker maps are still live at handoff. Only the increase in the
  // reservation can be split again between hash and auxiliary buffers.
  static constexpr size_t MergeArenaBudget(size_t arena, size_t before, size_t after) {
    return arena + HashArenaBudget(after - before);
  }

  VectorizedAggregateIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source, JOIN *join,
                              pack_rows::TableCollection tables, bool rollup, AggregateStrategy strategy,
                              ORDER *hash_output_order = nullptr, double expected_rows = 0.0,
                              size_t hash_memory_limit = kDefaultHashMemoryLimit, RuntimeJoinKeySet *key_set = nullptr,
                              Field *key_set_field = nullptr, Item *having = nullptr, size_t scalar_cache_rows = 0,
                              RowIterator *distinct_input = nullptr);

  ~VectorizedAggregateIterator() override;

  bool Init() override { return InitImpl(); }
  int Read() override;
  void SetNullRowFlag(bool is_null_row) override;
  void StartPSIBatchMode() override;
  void EndPSIBatchModeIfStarted() override;
  void UnlockRow() override;

  // Performance monitoring
  struct VectorizationStats {
    size_t rows_in{0};
    size_t rows_out{0};
    size_t total_batches_processed{0};
    size_t total_rows_vectorized{0};
    size_t traditional_fallbacks{0};
    double avg_batch_processing_time_ms{0.0};
    double total_vectorized_time_ms{0.0};
    size_t cache_hits{0};
    size_t cache_misses{0};
    size_t dict_code_cache_hits{0};
    size_t dict_code_cache_misses{0};
    size_t hash_memory_limit_bytes{0};
    size_t hash_memory_peak_bytes{0};
    size_t hash_memory_limit_hits{0};
    size_t hash_batch_input_rows{0};
    size_t hash_row_input_rows{0};
    size_t hash_batch_direct_rows{0};
    size_t hash_scaled_values{0};
    size_t hash_scalar_decimal_values{0};
    size_t hash_row_materializations{0};
    size_t hash_new_group_materializations{0};
    size_t row_materializations{0};
    size_t bytes_copied{0};
    size_t simd_rows{0};
    size_t scalar_fallback_rows{0};
    size_t expression_batch_rows{0};
    size_t expression_scalar_rows{0};
    size_t hash_probes{0};
    size_t hash_collisions{0};
    size_t hash_spill_rows{0};
    size_t hash_spill_groups{0};
    size_t hash_spill_partitions{0};
    size_t hash_spill_repartitions{0};
    size_t hash_spill_bytes_written{0};

    double avg_batch_rows() const {
      return total_batches_processed == 0 ? 0.0
                                          : static_cast<double>(rows_in) / static_cast<double>(total_batches_processed);
    }
  };

  const VectorizationStats &GetStats() const { return m_stats; }

  // Fixed per-group storage for costing; key and representative bytes are
  // added from the query projection. Runtime accounting remains authoritative.
  static size_t HashGroupFixedBytes(size_t aggregate_count);

  // True when the vectorized hash aggregate can build a group key from a field
  // of this type. The executor owns the list because it owns the encoding
  // (BuildHashGroupKey()); the optimizer asks rather than keeping a second copy
  // that can drift out of step with it.
  static bool IsHashGroupKeyFieldType(enum_field_types type);

 private:
  // True when every expression aggregate's base columns arrive in the batch, so the
  // argument chunk can be built here instead of materialising whole record images.
  bool CanEvaluateExpressionsFromBatch() const;
  // Fills the argument chunk of each expression aggregate for one batch.
  bool BuildExpressionChunksFromBatch(size_t rows);
  int ReadSourceBatch(size_t &rows, bool selected);
  int ReadChildBatch(size_t &rows, bool selected);
  int BufferHashInput(size_t row_bytes);

 private:
  // Core members (identical to original AggregateIterator)
  unique_ptr_destroy_only<RowIterator> m_source;
  JOIN *m_join{nullptr};

  const bool m_rollup{false};
  pack_rows::TableCollection m_tables;
  AggregateStrategy m_strategy;
  ORDER *m_hash_output_order{nullptr};
  size_t m_scalar_cache_rows{0};
  RowIterator *m_distinct_input{nullptr};  // Owned by the replay sort.
  bool m_try_distinct{false};
  // Non-null when the ordered tuple contains a non-Field key (expression,
  // function, collated value). Adopts the removed Filesort's descriptor:
  // make_sortkey() builds the hash key and the descriptor's comparators decide
  // equality/order. Created in InitHashStrategy(), placed on the THD mem_root.
  unique_ptr_destroy_only<Filesort> m_scalar_keys;

  BatchReadable *m_batch_source{nullptr};
  bool m_source_supports_batch{false};

  /*
   * AccessPath::vectorized chooses this Rapid iterator implementation; it
   * does not promise that the child edge is batch-readable. HASH aggregation
   * therefore has two ingestion modes while keeping the same HASH algorithm.
   */
  enum class HashInputMode : uint8_t { ROW = 0, BATCH };
  HashInputMode m_hash_input_mode{HashInputMode::ROW};

  // Keep original state machine
  enum State {
    READING_FIRST_ROW,
    PROCESSING_CURRENT_GROUP,
    LAST_ROW_STARTED_NEW_GROUP,
    OUTPUTTING_ROLLUP_ROWS,
    DONE_OUTPUTTING_ROWS
  } m_state;

  bool m_seen_eof{false};
  // Tables whose fields the last output row cleared; restore_fields() consumes
  // it and resets it to 0, so 0 doubles as "nothing to restore".
  table_map m_save_nullinfo{0};

  // Rollup bookkeeping. -1 means "not outputting rollup rows": that is the
  // level OUTPUTTING_ROLLUP_ROWS counts down from, see SetRollupLevel(). 0 for
  // the index means "the first group item changed", the rollup restart point.
  int m_last_unchanged_grp_item_idx{0};
  int m_current_rollup_pos{-1};

  std::pmr::vector<char> m_first_row_this_storage{&m_aux_memory};
  std::pmr::vector<char> m_first_row_next_storage{&m_aux_memory};

  String m_first_row_this_grp;
  String m_first_row_next_grp;
  int m_output_slice{-1};

  // Unresolved entry of VectorizedGroupProcessor::AggregateInfo::batch_chunk_idx.
  static constexpr size_t kInvalidChunkIndex{static_cast<size_t>(-1)};

  // Vectorization infrastructure
  struct VectorizedGroupProcessor {
    explicit VectorizedGroupProcessor(std::pmr::memory_resource *memory)
        : current_batch(memory), aggregate_infos(memory) {}

    // Batch storage for current group
    struct RowBatch {
      explicit RowBatch(std::pmr::memory_resource *memory) : column_chunks(memory) {}

      std::pmr::vector<ColumnChunk> column_chunks;
      size_t row_count{0};
      size_t capacity{0};
      bool initialized{false};

      void clear() {
        for (auto &chunk : column_chunks) {
          chunk.clear();
        }
        row_count = 0;
      }

      bool full() const { return row_count >= capacity; }
    };

    RowBatch current_batch;

    // Aggregate function analysis
    struct AggregateInfo {
      explicit AggregateInfo(std::pmr::memory_resource *memory) : expression(memory), expression_fields(memory) {}

      VectorizedExpression expression;
      std::pmr::vector<Field *> expression_fields;
      Item_sum *item;
      Item_sum::Sumfunctype type;
      Field *source_field;  // Primary field for this aggregate. For an
                            // expression aggregate (value_expr != nullptr) this
                            // is the synthetic field holding the evaluated
                            // expression rather than a base table column.
      // Non-NULL when the aggregate's argument is an expression rather than a
      // bare column -- e.g. SUM(l_extendedprice * (1 - l_discount)). The value
      // is evaluated directly into a synthetic column by VectorizedExpression.
      // Row input and unsupported values use EvaluateExpressionFields().
      // Paths that instead re-drive the aggregate through
      // Item_sum::aggregator_add() must NOT be used for these, because that
      // re-evaluates args[0] from the base columns of whatever row happens to
      // be current; IsSimpleAggregate() admits only the aggregate kinds whose
      // vectorized route feeds Item_sum::add_value() directly.
      Item *value_expr{nullptr};
      std::shared_ptr<const Compress::Dictionary::OrderRanks> dictionary_order;
      // Native scaled-decimal slot width (2/4/8); 0 when not an int64-scale fast path.
      uint8_t decimal_width{0};
      const int128_t *expression_values{nullptr};
      const uint8_t *expression_nulls{nullptr};
      unsigned expression_scale{0};
      bool expression_batch_ready{false};
      bool vectorizable;
      uint16_t source_field_table_index;           // Retained: for row-by-row path reference only,
                                                   // no longer used in batch path addressing.
      size_t field_index;                          // Index in column chunks / aggregate_infos
      size_t batch_chunk_idx{kInvalidChunkIndex};  // Resolved index into m_batch_col_chunks
                                                   // by SetupBatchChunks().
    };

    std::pmr::vector<AggregateInfo> aggregate_infos;
    bool can_vectorize_curr_grp{false};
    bool analysis_complete{false};

    // Performance state
    size_t opt_batch_size{1024};
    double recent_processing_times[10]{0.0};
    size_t time_index{0};

    bool batch_use_ready{false};
    bool batch_use{false};

    void reset() {
      current_batch.clear();
      can_vectorize_curr_grp = false;
      batch_use_ready = false;
      batch_use = false;
    }

    template <typename T>
    inline bool Sum(Item_sum_sum *sum_item, Field *source_field, T value) {
      source_field->set_notnull();
      Item *arg = sum_item->get_arg(0);
      if (arg != nullptr) arg->null_value = false;
      return sum_item->add_value(value);
    }
  };

  VectorizedGroupProcessor m_vectorizer{&m_aux_memory};
  // Per-execution counters; reset in InitImpl(). Read them through GetStats().
  VectorizationStats m_stats;

  /*
   * All retained HASH aggregate state is allocated through this resource.
   *
   * The previous implementation used ordinary std::unordered_map/std::vector
   * containers, so memory usage grew with group cardinality until process OOM.
   * This resource turns the configured per-operator budget into a hard
   * allocation boundary: an allocation that would cross the boundary throws
   * std::bad_alloc before the upstream allocator is called.
   */
  class HashMemoryResource final : public std::pmr::memory_resource {
   public:
    explicit HashMemoryResource(size_t limit_bytes) : m_limit_bytes(limit_bytes), m_upstream(&m_pool_memory) {}

    // Raised after the operator's reservation grew; never below what the arena
    // already holds.
    void set_limit_bytes(size_t limit_bytes) { m_limit_bytes = std::max(limit_bytes, m_used_bytes); }

    size_t limit_bytes() const { return m_limit_bytes; }

    size_t used_bytes() const { return m_used_bytes; }

    size_t peak_bytes() const { return m_peak_bytes; }

    ResMgmt::AllocationFailure last_failure() const { return m_last_failure; }

    size_t failed_allocation_bytes() const { return m_failed_allocation_bytes; }

   private:
    void *do_allocate(size_t bytes, size_t alignment) override {
      m_last_failure = ResMgmt::AllocationFailure::kNone;
      if (bytes > m_limit_bytes || m_used_bytes > m_limit_bytes - bytes) {
        m_failed_allocation_bytes = bytes;
        m_last_failure = ResMgmt::AllocationFailure::kBudgetExhausted;
        throw std::bad_alloc();  // std::pmr adapter; converted at Allocation.
      }

      void *ptr = m_pool_memory.try_allocate(bytes, alignment);
      if (!ptr) {
        m_failed_allocation_bytes = bytes;
        m_last_failure = ResMgmt::AllocationFailure::kPoolExhausted;
        throw std::bad_alloc();
      }

      m_used_bytes += bytes;
      m_peak_bytes = std::max(m_peak_bytes, m_used_bytes);
      return ptr;
    }

    void do_deallocate(void *ptr, size_t bytes, size_t alignment) override {
      m_upstream->deallocate(ptr, bytes, alignment);
      ut_a(bytes <= m_used_bytes);
      // Clamp in release too: an accounting drift must not wrap m_used_bytes to
      // ~SIZE_MAX, which would make every later do_allocate() reject and turn a
      // bookkeeping slip into a permanent spill.
      m_used_bytes -= std::min(bytes, m_used_bytes);
    }

    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }

    size_t m_limit_bytes{0};
    size_t m_used_bytes{0};
    size_t m_peak_bytes{0};
    size_t m_failed_allocation_bytes{0};

    ResMgmt::AllocationFailure m_last_failure{ResMgmt::AllocationFailure::kNone};
    ResMgmt::PoolMemoryResource m_pool_memory;
    std::pmr::memory_resource *m_upstream{nullptr};
  };

 public:
  // Exposed for unit tests of the native scaled-decimal accumulator.
  struct HashAggregateState {
    static constexpr unsigned kUnsetDecimalScale{DECIMAL_MAX_SCALE + 1};

    explicit HashAggregateState(std::pmr::memory_resource *resource) : extremum(resource) {}
    HashAggregateState(HashAggregateState &&) noexcept = default;
    HashAggregateState &operator=(HashAggregateState &&) noexcept = default;

    uint64_t count{0};
    bool has_value{false};
    bool decimal_value{false};
    double real_sum{0.0};

    // Native scaled-integer accumulator: value = scaled_sum / 10^decimal_scale.
    // Promotes to my_decimal only when a scale mismatch or int128 overflow
    // requires it; the wide value is then authoritative.
    int128_t decimal_scaled_sum{0};
    unsigned decimal_scale{kUnsetDecimalScale};
    std::unique_ptr<my_decimal> decimal_wide_sum{};

    void ClearDecimal() {
      decimal_scaled_sum = 0;
      decimal_scale = kUnsetDecimalScale;
      decimal_wide_sum.reset();
    }

    bool AddDecimalScaled(int128_t value, unsigned scale) {
      if (scale > DECIMAL_MAX_SCALE) return true;
      if (decimal_scale == kUnsetDecimalScale) decimal_scale = scale;
      int128_t result{0};
      if (!decimal_wide_sum && decimal_scale == scale && !SHANNON_ADD_OVERFLOW(decimal_scaled_sum, value, &result)) {
        decimal_scaled_sum = result;
        return false;
      }

      my_decimal decimal;
      if (!Utils::Decimal::ScaledToMyDecimal(value, scale, &decimal)) return true;
      return AddDecimalValue(decimal);
    }

    bool AddDecimalValue(const my_decimal &value) {
      if (!decimal_wide_sum && decimal_scale == kUnsetDecimalScale) return SetDecimalValue(value);
      if (!decimal_wide_sum) {
        my_decimal initial;
        if (GetDecimalValue(&initial)) return true;
        decimal_wide_sum = std::make_unique<my_decimal>(initial);
      }

      my_decimal result;
      if (my_decimal_add(E_DEC_FATAL_ERROR, &result, decimal_wide_sum.get(), &value) > 1) return true;
      *decimal_wide_sum = result;
      return false;
    }

    bool SetDecimalValue(const my_decimal &value) {
      if (decimal_wide_sum)
        *decimal_wide_sum = value;
      else
        decimal_wide_sum = std::make_unique<my_decimal>(value);
      return false;
    }

    bool GetDecimalValue(my_decimal *result) const {
      if (decimal_wide_sum) {
        *result = *decimal_wide_sum;
        return false;
      }

      return !Utils::Decimal::ScaledToMyDecimal(decimal_scaled_sum,
                                                decimal_scale == kUnsetDecimalScale ? 0 : decimal_scale, result);
    }

    std::pmr::vector<uchar> extremum;
    int64_t extremum_scaled{0};
    // Optional acceleration only. The canonical row image remains authoritative
    // across row input, spill serialization and replay.
    uint32_t extremum_code{UINT32_MAX};
    bool extremum_scaled_valid{false};
  };

 private:
  // Canonical fixed-width keys (including NULL tags) live in the group slot.
  // Larger collation keys refer to stable storage owned by the arena.
  struct GroupKey {
    union {
      char bytes[32]{};
      const char *external;
    };

    size_t length{0};

    const char *data() const { return length <= sizeof(bytes) ? bytes : external; }

    size_t size() const { return length; }
  };

  // The packed projection commonly consists of a group key and one numeric
  // argument. Keep it inline in the slot; larger images live in the arena's
  // RowImageBlock storage.
  struct RowImage {
    static constexpr uint8_t kExternal{255};

    union {
      uchar bytes[48]{};
      const uchar *external;
    };

    uint8_t length{0};
    uint32_t external_length{0};

    size_t size() const { return length == kExternal ? external_length : length; }

    const uchar *data() const { return length == kExternal ? external : bytes; }

    bool empty() const { return size() == 0; }
  };

  struct GroupState {
    explicit GroupState(std::pmr::memory_resource * = nullptr) {}

    uint64_t first_ordinal{UINT64_MAX};
    GroupKey key;
    RowImage representative_row;
    std::span<HashAggregateState> aggregates;
    size_t order_offset{SIZE_MAX};
    uint32_t order_count{0};
  };

  struct HashArena {
    struct AggregateStateBlock {
      explicit AggregateStateBlock(std::pmr::memory_resource *resource)
          : states(std::pmr::polymorphic_allocator<HashAggregateState>{resource}) {}
      std::pmr::vector<HashAggregateState> states;
    };

    struct RowImageBlock {
      explicit RowImageBlock(std::pmr::memory_resource *resource)
          : data(std::pmr::polymorphic_allocator<uchar>{resource}) {}
      std::pmr::vector<uchar> data;
    };

    explicit HashArena(size_t limit_bytes, ResMgmt::BoundedMemoryResource::Reservation storage)
        : storage(std::move(storage)),
          memory(limit_bytes),
          index(&memory),
          aggregate_blocks(&memory),
          order_data(&memory),
          code_index(&memory),
          row_image_blocks(&memory),
          groups(&memory) {}

    ResMgmt::BoundedMemoryResource::Reservation storage;
    HashMemoryResource memory;

    // Linear probing with a 32-bit hash fingerprint and a one-based group
    // index. Zero is an empty slot. The canonical key resolves collisions.
    std::pmr::vector<uint64_t> index;
    bool Publish(uint64_t hash, size_t group);
    bool Append(std::string_view key, size_t aggregate_count);
    void PopLast();
    bool StoreRowImage(RowImage &record, std::span<const uchar> projection);
    HashAggregateState *AggregateStates(size_t group) {
      return groups[group].aggregates.empty() ? nullptr : groups[group].aggregates.data();
    }
    // Aggregate states live in fixed-size blocks: doubling one flat vector at
    // a power-of-two group count briefly held both the old and the new image
    // in a grant sized for a single copy, which forced otherwise resident
    // aggregates (TPC-H Q13 at SF1) to spill.
    HashAggregateState *AppendAggregates(size_t count);
    void PopAggregates(size_t count);
    // Fixed-size blocks of per-group aggregate states.
    std::pmr::vector<AggregateStateBlock> aggregate_blocks;
    // Order-by values are stored per group as inline bytes in one flat buffer.
    std::pmr::vector<uchar> order_data;
    std::pmr::list<std::pmr::string> long_keys{&memory};
    // Valid only while this arena's group indices remain valid.
    std::pmr::unordered_map<uint64_t, size_t> code_index;
    // Representative rows that do not fit inline in RowImage are appended to
    // flat blocks instead of allocating a list node and a separate vector per group.
    std::pmr::vector<RowImageBlock> row_image_blocks;
    size_t row_image_used{0};
    // Deque avoids rewriting every group record when the group count doubles.
    std::pmr::deque<GroupState> groups;
    // The serial batch builder can share one physical state for identical
    // SELECT and HAVING sums. Spill records always contain both logical slots.
    bool shared_sum{false};
  };

  struct HashStatsReportGuard {
    HashStatsReportGuard(VectorizationStats *stats, std::unique_ptr<HashArena> *arena) : stats(stats), arena(arena) {}

    ~HashStatsReportGuard();

    VectorizationStats *stats;
    std::unique_ptr<HashArena> *arena;
  };

  enum class HashSpillRecordType : uint8_t { ROW = 1, STATE = 2 };

  struct SpillAggregateState {
    explicit SpillAggregateState(std::pmr::memory_resource *memory = std::pmr::get_default_resource())
        : extremum(memory) {}

    uint64_t count{0};
    bool has_value{false};
    bool decimal_value{false};
    double real_sum{0.0};
    my_decimal decimal_sum{};
    std::pmr::vector<uchar> extremum;
  };

  struct SpillOrderValue {
    explicit SpillOrderValue(std::pmr::memory_resource *memory = std::pmr::get_default_resource()) : data(memory) {}

    bool is_null{true};
    std::pmr::vector<uchar> data;
  };

  struct SpillGroupState {
    explicit SpillGroupState(std::pmr::memory_resource *resource)
        : memory(resource), key(resource), representative_row(resource), aggregates(resource), order_values(resource) {}

    std::pmr::memory_resource *memory;
    uint64_t first_ordinal{UINT64_MAX};
    std::pmr::string key;
    std::pmr::vector<uchar> representative_row;
    std::pmr::vector<SpillAggregateState> aggregates;
    std::pmr::vector<SpillOrderValue> order_values;

    void clear() {
      first_ordinal = UINT64_MAX;
      key.clear();
      representative_row.clear();
      aggregates.clear();
      order_values.clear();
    }
  };

  struct HashSpillFile {
    HashSpillFile(const void *query, ResMgmt::BoundedMemoryResource::Reservation charge, size_t buffer_bytes)
        : storage(std::move(charge)), file("rpdagg", query, buffer_bytes) {}
    ResMgmt::BoundedMemoryResource::Reservation storage;

    HashSpillFile(const HashSpillFile &) = delete;
    HashSpillFile &operator=(const HashSpillFile &) = delete;

    bool valid() const { return file.valid(); }

    bool RewindForRead();

    ResMgmt::TempFile file;
    uint64_t records{0};
    size_t bytes_written{0};
  };

  // Hash groups are built once, then served in order; nothing may add to the
  // arena after m_hash_groups_built is set, because the output index and the
  // sort order both assume the group list is final.
  bool m_hash_groups_built{false};
  size_t m_hash_group_output_idx{0};
  size_t m_hash_memory_limit{kDefaultHashMemoryLimit};
  // Null until InitImpl() sizes it; replaced when the grant grows or shrinks.
  std::unique_ptr<HashArena> m_hash_arena;
  bool m_dict_code_cache_disabled{false};
  std::optional<HashStatsReportGuard> m_hash_stats_guard;

  bool m_hash_spilled{false};
  bool m_scaled_aggregate{true};
  bool m_has_extremum{false};
  double m_expected_hash_groups{0};
  size_t m_initial_spill_fanout{kHashSpillFanout};
  uint64_t m_hash_spill_output_read{0};

  std::array<std::unique_ptr<HashSpillFile>, kHashSpillFanout> m_hash_spill_partitions;
  std::unique_ptr<HashSpillFile> m_hash_spill_output;

  // The serial child may have advanced before worker admission or a retry.
  // Keep its prefix independently of the hash arena, which spills can reset.
  std::shared_ptr<std::pmr::vector<ColumnChunk>> m_buffered_input;
  size_t m_buffered_rows{0}, m_buffered_pos{0};
  bool m_buffered_eof{false};
  std::pmr::vector<ColumnChunk> m_batch_col_chunks{&m_aux_memory};
  std::pmr::vector<uint32_t> m_hash_batch_selection{&m_aux_memory};
  std::pmr::vector<uint32_t> m_join_key_set_selection{&m_aux_memory};

  RuntimeJoinKeySet *m_join_key_set{nullptr};
  Field *m_join_key_set_field{nullptr};
  bool m_join_key_set_discarded_batch{false};
  bool m_join_key_set_traced{false};
  // Synthetic expression columns belong to this operator, not its child.
  size_t m_source_batch_columns{0};
  std::pmr::vector<ColumnChunk> m_expression_chunk_scratch{&m_aux_memory};
  bool m_batch_chunks_initialized{false};
  // Retain a streaming batch across group boundaries. Returning its entire
  // unused tail to the child for every small group repeatedly copies it.
  // Retained tail of the last streaming batch: the rows after the group that
  // just ended. They belong to the next group, so returning them to the child
  // would mean reading and copying the same bytes once per group.
  size_t m_streaming_batch_pos{0};
  size_t m_streaming_batch_rows{0};
  bool m_streaming_batch_eof{false};
  std::pmr::vector<ColumnChunk> m_streaming_group_chunks{&m_aux_memory};

  std::pmr::unordered_map<Field *, size_t> m_field_to_batch_chunk_idx{&m_aux_memory};
  std::pmr::unordered_map<Field *, std::shared_ptr<Compress::Dictionary>> m_batch_dictionaries{&m_aux_memory};

  // Everything BuildHashGroupKeyFromBatch() needs about one grouping field that does not vary with the row: the chunk
  // it reads from, the type byte it serializes, and which encoding branch applies. Resolved once per batch layout in
  // SetupBatchChunks() so the per-row loop neither probes m_field_to_batch_chunk_idx nor makes virtual Field calls.
  struct GroupKeyField {
    enum class Encoding : uint8_t { kInt32, kInt64, kRawBytes, kDictionary, kGeneric };
    Field *field{nullptr};
    size_t chunk_idx{0};
    // Packed width, for kRawBytes.
    size_t width{0};
    enum_field_types type{MYSQL_TYPE_NULL};
    Encoding encoding{Encoding::kGeneric};
    bool year_only{false};
  };

  std::pmr::vector<GroupKeyField> m_group_key_fields{&m_aux_memory};
  std::pmr::vector<uint32_t> m_dense_row_groups{&m_aux_memory};
  // False when a grouping field could not be resolved to a batch chunk, which is what the old per-row lookup reported
  // by failing on every row.
  bool m_group_key_fields_resolved{false};
  bool m_cache_dictionary_group_codes{false};

  struct HashOutputOrderField {
    Field *field{nullptr};
    size_t bytes{0};
    bool desc{false};
  };

  std::pmr::vector<HashOutputOrderField> m_hash_output_fields{&m_aux_memory};
  std::pmr::string m_hash_key_scratch{&m_aux_memory};
  std::pmr::string m_dictionary_decode_scratch{&m_aux_memory};
  std::pmr::vector<char> m_hash_representative_storage{&m_aux_memory};
  String m_hash_representative_scratch;

  // Configuration
  size_t m_max_batch_size{4096};
  size_t m_min_batch_size{64};
  double m_target_batch_time_ms{10.0};
  bool m_vectorization_enabled{true};

  std::unique_ptr<HashArena> CreateHashArena();
  bool InitImpl();
  // Clears every per-execution state so that Init() can run again.
  void ResetExecutionState();
  // Probes the child for batch capability; row-only children keep HASH semantics.
  void DetectBatchSource();
  // Prepares the HASH strategy: input mode, aggregate analysis, arena, batch layout.
  bool InitHashStrategy();
  int ReadImpl();
  bool SaveNextGroupRow();
  // Core processing methods
  void SetRollupLevel(int level);

  int ProcessCurrentGroupTraditional();
  int ProcessGroupVectorized(bool include_first = false);
  // Fills the next chunk of input rows for the current group.
  int ReadGroupChunk(bool use_batch, bool do_group_by, size_t *rows_read, bool *is_eof, bool *next_group_row);
  // Number of rows of the chunk that belong to the current group.
  int FindGroupBoundary(bool use_batch, bool do_group_by, size_t rows_read, size_t *boundary);
  // Feeds one group's rows to the vectorized accumulators.
  int ProcessGroupRows(bool use_batch, size_t boundary);
  // Publishes the final group and moves to DONE_OUTPUTTING_ROWS.
  int FinishGroupInput();
  int ProcessGroupScalar();
  bool ValidateHashAggregatePlan() const;
  int ReadHashAggregate();
  // Builds the groups once per execution and finalizes the output order.
  int EnsureHashGroupsBuilt();
  // Emits the next group of a spilled build.
  int EmitSpilledGroup();
  /*
   * Return-value convention for the hash build helpers below:
   *
   *   0                 SHANNON_SUCCESS; the input row was consumed.
   *   1 / kFatalError    the statement must fail. The message is already raised
   *                     (my_error via AllocationError, or ReportHashSpillError).
   *   2 / kHashNeedSpill the arena could not grow, but no group was left
   *                     partially updated, so the current input row can be
   *                     replayed from spill. This is a resource signal, not an
   *                     error: HashMemoryLimitExceeded() returns it for a budget
   *                     boundary and only raises an error for a real pool
   *                     exhaustion.
   *
   * Only ConsumeHashRow(), ConsumeHashBatchRow() and HashMemoryLimitExceeded()
   * hand kHashNeedSpill to their caller (UpdateHashGroup() propagates it). The
   * BuildHashGroups*() pair absorbs it by starting a spill and carrying on, so
   * they return just 0 or kFatalError, and BeginHashSpill() reports through
   * ReportHashSpillError() and never returns kHashNeedSpill either.
   */
  int BuildHashGroups();

  // -1: ineligible/replay serial; 0: built; 1: statement error.
  int BuildParallelGroups();
  // A parallel group build is attempted at most once per execution; failure
  // leaves m_parallel_output false and the build restarts serially, so the
  // attempt never has to be unrolled.
  struct PartialValue {
    uint64_t count{0};
    unsigned scale{0};
    int128_t total{0};

    // The expression program has a fixed scale. An overflow replays the
    // untouched snapshot through the full-precision serial aggregate.
    inline bool Add(int128_t value, unsigned value_scale) {
      if (count > 1 && scale != value_scale) return true;

      scale = value_scale;
      return SHANNON_ADD_OVERFLOW(total, value, &total);
    }

    inline bool Get(my_decimal *value) const { return !Utils::Decimal::ScaledToMyDecimal(total, scale, value); }
  };

  struct PartialGroup {
    explicit PartialGroup(std::pmr::memory_resource *memory) : row(memory), values(memory) {}

    uint64_t ordinal{UINT64_MAX};
    std::pmr::vector<uchar> row;
    std::pmr::vector<PartialValue> values;
  };

  using PartialMap = std::pmr::unordered_map<std::pmr::string, PartialGroup>;

  struct ParallelOutput {
    struct SharedGrowthMemory {
      explicit SharedGrowthMemory(size_t limit) : budget(limit) {}

      void *try_allocate(size_t bytes, size_t alignment, ResMgmt::AllocationFailure *failure) noexcept;
      void deallocate(void *pointer, size_t bytes, size_t alignment) noexcept;

      std::mutex mutex;
      ResMgmt::BoundedMemoryResource budget;
    };

    class WorkerMemory final : public std::pmr::memory_resource {
     public:
      explicit WorkerMemory(std::shared_ptr<SharedGrowthMemory> shared) : m_shared(std::move(shared)) {}

      size_t used() const noexcept { return m_used; }
      ResMgmt::AllocationFailure last_failure() const noexcept { return m_last_failure; }

     private:
      void *do_allocate(size_t bytes, size_t alignment) override;
      void do_deallocate(void *pointer, size_t bytes, size_t alignment) override;
      bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override;

      std::shared_ptr<SharedGrowthMemory> m_shared;
      size_t m_used{0};
      ResMgmt::AllocationFailure m_last_failure{ResMgmt::AllocationFailure::kNone};
    };

    struct WorkerGroups {
      explicit WorkerGroups(std::shared_ptr<SharedGrowthMemory> shared)
          : memory(std::move(shared)),
            // Bound growth to one batch per size class. A geometric chunk
            // request can otherwise force a spill in a nearly full partition.
            group_pool(std::pmr::pool_options{Parallel::ParallelSource::kBatchRows, 0}, &memory),
            groups(std::in_place, &group_pool),
            unique(&group_pool) {}

      WorkerMemory memory;
      // One writer per map during the scan. The coordinator takes ownership
      // only after all workers have joined.
      std::pmr::unsynchronized_pool_resource group_pool;
      std::optional<PartialMap> groups;
      // Map nodes have stable addresses until the entire partition is discarded.
      struct DistinctValue {
        PartialMap::value_type *entry;
        uint64_t value;
        // Rehash and cross-worker probes reuse the same canonical hash.
        size_t hash{std::hash<std::string_view>{}(entry->first) ^ std::rotl(std::hash<uint64_t>{}(value), 13)};
        // Local node pointers differ across workers. Compare canonical
        // group bytes only when the value and pointer fast paths require it.
        bool operator==(const DistinctValue &other) const {
          return value == other.value && (entry == other.entry || entry->first == other.entry->first);
        }
      };
      struct DistinctHash {
        size_t operator()(const DistinctValue &key) const noexcept { return key.hash; }
      };
      // Only group addresses escape the map. Distinct pairs can move freely
      // during rehash and their storage is released before output.
      using DistinctSet = boost::unordered_flat_set<DistinctValue, DistinctHash, std::equal_to<DistinctValue>,
                                                    std::pmr::polymorphic_allocator<DistinctValue>>;
      std::optional<DistinctSet> distinct;
      // One partial per input row when the grouping key is unique; written by
      // one worker and referenced by the resident output after workers join.
      std::pmr::vector<PartialGroup> unique;
      // Node addresses survive unordered_map rehash, but not a partition flush.
      std::pmr::vector<PartialMap::value_type *> slots{&memory};
      ResMgmt::BoundedMemoryResource::Reservation file_charge, retained_charge;
      std::unique_ptr<HashSpillFile> file;
    };

    explicit ParallelOutput(ResMgmt::BoundedMemoryResource *memory)
        : partitions(memory), order(memory), fields(memory), widths(memory) {}

    std::pmr::list<WorkerGroups> partitions;
    std::pmr::vector<PartialGroup *> order;
    std::pmr::vector<Field *> fields;
    std::pmr::vector<size_t> widths;
  };
  std::unique_ptr<ParallelOutput> m_resident_partitions;
  int ReadPartitionGroup();
  bool m_parallel_output{false};
  // Keep a partial per contiguous group in each input batch. Index scans
  // merge by ordinal, while independent physical ranges merge by key.
  // The first value is the representative row for the SQL output slice.
  struct OrderedGroups {
    struct Partial {
      int128_t total;
      int32_t key;
      uchar first[8];
    };
    // Keep separate blocks at batch boundaries unless the input is a
    // clustered physical scan whose worker ranges are disjoint and ordered.
    // Allocate several together to amortize the budget lock.
    static constexpr size_t kGroupsPerBlock{128};
    struct Block {
      uint64_t ordinal{0};
      size_t size{0}, offset{0};
      Partial groups[kGroupsPerBlock];

      const Partial &current() const { return groups[offset]; }
    };
    struct BlockPage {
      static constexpr size_t kBlocks = 8;
      Block blocks[kBlocks];
      size_t used{0};
    };
    struct Stream {
      explicit Stream(std::shared_ptr<ParallelOutput::SharedGrowthMemory> budget)
          : memory(std::move(budget)), pages(&memory) {}

      Block *AppendBlock(uint64_t ordinal) {
        if (pages.empty() || pages.back().used == BlockPage::kBlocks) pages.emplace_back();
        auto &page = pages.back();
        auto *block = &page.blocks[page.used++];
        block->ordinal = ordinal;
        return block;
      }

      ParallelOutput::WorkerMemory memory;
      std::pmr::list<BlockPage> pages;
      size_t rows{0};
    };
    explicit OrderedGroups(std::pmr::memory_resource *memory) : streams(memory), order(memory) {}

    std::pmr::list<Stream> streams;
    std::pmr::vector<Block *> order;
    bool merge{false};

    static bool Later(const Block *a, const Block *b) { return a->current().key > b->current().key; }
    void Advance();
    std::optional<int128_t> exclusive_lower_bound;
  };
  Item *const m_having;
  std::unique_ptr<OrderedGroups> m_ordered_groups;
  int TryOrderedGroups();
  int ReadOrderedGroup();
  bool m_parallel_attempted{false};
  int BuildHashGroupsBatch();
  int BuildHashGroupsRow();
  // 0: consumed, kFatalError: fail, kHashNeedSpill: replay this row after spill.
  // input_ordinal is the row's scan position; the group keeps the earliest one
  // as its representative, so a collation-equal group returns the same value no
  // matter which order the rows reach the hash table in.
  int ConsumeHashRow(size_t packed_row_capacity, uint64_t input_ordinal = UINT64_MAX);
  int ConsumeHashBatchRow(size_t row_idx, size_t packed_row_capacity, uint64_t input_ordinal, uint32_t *cache_entry);
  // 0 with *group_index set, or kInvalidGroupIndex when the key has no group.
  int FindHashGroup(uint64_t hash, std::string_view key, size_t *group_index);
  // Inserts a group for `key`; the table buffers must already hold its row.
  // Returns 0, kHashNeedSpill or kFatalError and never leaves a half-built group.
  int InsertHashGroup(std::string_view key, uint64_t hash, size_t packed_row_capacity, uint64_t input_ordinal,
                      size_t *group_index);
  // Undoes InsertHashGroup() once the first update of the new group failed.
  void RemoveHashGroup(uint64_t hash, size_t group_index);
  // Stores the current table row as the group's representative image.
  int CaptureRepresentativeRow(GroupState *group, size_t packed_row_capacity);
  // Gives an existing group the representative row of an earlier input row.
  int AdoptEarlierRepresentative(GroupState *group, uint64_t input_ordinal);
  // Classifies a failed arena allocation: pool exhaustion is fatal, a budget
  // boundary is kHashNeedSpill.
  int HashMemoryLimitExceeded();
  // 0 or kFatalError only; already-spilled calls forward to SpillCurrentInputRow().
  int BeginHashSpill(size_t packed_row_capacity, bool spill_current_row = true, uint64_t current_ordinal = UINT64_MAX);
  // Grow the grant (doubling) between input rows before reaching the arena
  // boundary, so growth never has to unwind a partially applied update.
  bool GrowHashBudget(bool force = false);
  size_t Evict(size_t target) override;
  bool m_in_hash_update{false};
  bool m_evict_requested{false};
  size_t m_evict_target{0};
  bool m_hash_growth_exhausted{false};
  // Scan position of the next serial input row. A single consumer takes rows
  // from the morsel queue in ascending order, so this counter is the row's
  // ordinal and the smallest one owns the group's representative row.
  uint64_t m_hash_next_ordinal{0};
  void ReclaimHashBudget();
  int HandleHashMemoryPressure(size_t packed_row_capacity);
  int SpillCurrentInputRow(size_t packed_row_capacity, uint64_t input_ordinal = UINT64_MAX);
  int FinalizeHashSpill();
  int ProcessHashSpillPartition(std::unique_ptr<HashSpillFile> partition, size_t depth, HashSpillFile *unordered_output,
                                std::unique_ptr<HashSpillFile> *ordered_output);
  int RepartitionHashSpillFile(HashSpillFile *source, size_t depth,
                               std::array<std::unique_ptr<HashSpillFile>, kHashSpillFanout> *children);
  int LoadHashSpillState(const SpillGroupState &state);
  // Merges a replayed spill state into the group that already owns its key.
  int MergeSpillStateInto(GroupState *group, const SpillGroupState &state);
  // Inserts a group for a replayed spill state, or reports a budget refusal.
  int InsertSpillState(const SpillGroupState &state, uint64_t hash);
  int AccumulateOrderedSpillRun(std::unique_ptr<HashSpillFile> run, std::unique_ptr<HashSpillFile> *ordered_output);
  int MergeSortedSpillRuns(std::unique_ptr<HashSpillFile> left, std::unique_ptr<HashSpillFile> right,
                           std::unique_ptr<HashSpillFile> *merged);
  bool WriteHashSpillRow(HashSpillFile *file, std::string_view key, const uchar *row, size_t row_length,
                         uint64_t ordinal);
  bool WriteHashSpillState(HashSpillFile *file, const GroupState &group);
  bool WriteHashSpillState(HashSpillFile *file, const SpillGroupState &group);
  bool ReadHashSpillRecord(HashSpillFile *file, HashSpillRecordType *type, SpillGroupState *state,
                           std::pmr::vector<uchar> *row);
  bool WriteHashSpillRaw(HashSpillFile *file, const void *data, size_t length);
  bool ReadHashSpillRaw(HashSpillFile *file, void *data, size_t length) const;
  bool WriteHashSpillBlob(HashSpillFile *file, const uchar *data, size_t length);
  bool ReadHashSpillBlob(HashSpillFile *file, std::pmr::vector<uchar> *data) const;
  // my_decimal carries an internal buffer that its `buf` member points into, so it is not safe to (de)serialize by raw
  // bytes -- doing so leaves `buf` dangling and trips my_decimal::sanity_check(). These write/read only the value
  // (intg/frac/sign + digit words) and keep the destination's own buffer.
  bool WriteHashSpillDecimal(HashSpillFile *file, const my_decimal &value);
  bool ReadHashSpillDecimal(HashSpillFile *file, my_decimal *value) const;
  bool ReadHashSpillString(HashSpillFile *file, std::pmr::string *data) const;
  size_t HashSpillPartitionForKey(std::string_view key, size_t depth) const;
  bool GroupKeyLess(std::string_view left, std::string_view right) const;
  bool SpillGroupLess(const SpillGroupState &left, const SpillGroupState &right) const;
  int MaterializeSpillGroup(const SpillGroupState &group);

  // One aggregate's accumulated state, in the form both materializers emit it.
  struct AccumulatedAggregate {
    uint64_t count{0};
    bool has_value{false};
    bool decimal_value{false};
    double real_sum{0.0};
    const my_decimal *decimal_total{nullptr};
    const uchar *extremum{nullptr};
    size_t extremum_size{0};
  };

  // Writes one accumulated aggregate state back into its Item_sum.
  int EmitAggregateState(const VectorizedGroupProcessor::AggregateInfo &info, const AccumulatedAggregate &state);
  int ReportHashSpillError(const char *reason);
  std::unique_ptr<HashSpillFile> CreateHashSpillFile(size_t shares = 4);
  // Returns the spill partition at `partition_idx`, creating the file on first use.
  HashSpillFile *EnsureSpillPartition(std::array<std::unique_ptr<HashSpillFile>, kHashSpillFanout> *partitions,
                                      size_t partition_idx);

  bool RestoreHashBatchRow(size_t row_idx, Field *already_restored = nullptr);
  bool RestoreBatchField(Field *field, size_t row_idx);
  // Same, for a caller that already holds the chunk.
  bool RestoreFieldFromSlot(Field *field, const uchar *data, size_t width, bool null);
  bool RestoreFieldFromChunk(Field *field, const ColumnChunk &chunk, size_t row_idx);
  bool CanMaterializeBatchRows() const;
  bool CanBuildHashGroupKeyFromBatch() const;
  void FilterBatchByJoinKeySet(size_t &rows);
  bool CanUseBatchGrouping() const;
  bool ReserveHashGroupKey(std::pmr::string *key) const;
  bool BuildHashGroupKey(std::pmr::string *key) const;
  bool BuildHashGroupKeyFromBatch(size_t row_idx, std::pmr::string *key);
  // Maps ORDER BY output fields to table Fields for the order sidecar. Not
  // used with m_scalar_keys: those groups' order is encoded in the sort key.
  void ResolveHashOutputOrderFields();
  bool CaptureHashGroupOrderValues(GroupState *group);
  bool AppendGroupOrderValues(GroupState *group, const std::pmr::vector<SpillOrderValue> &values);
  void SortHashGroupsForOutput();
  // 0: updated, 1: fatal error, kHashNeedSpill: allocation failed before changing the group, so the input row can
  // safely be replayed from spill.
  int UpdateHashGroup(GroupState *group);
  bool ValidateBatchAggregateAccess(size_t rows, size_t max_row) const;
  int UpdateHashGroupFromBatch(HashAggregateState *aggregates, size_t row_idx, size_t group_index = SIZE_MAX,
                               const uint64_t *code = nullptr);
  int MaterializeHashGroup(const GroupState &group);

  // Helper: copy one row from m_batch_col_chunks[boundary] into table->field.
  bool RestoreBoundaryRowToTableFields(size_t boundary);

  // Vectorization setup and analysis
  void InitializeVectorization();
  bool AnalyzeAggregatesForVectorization();
  // Evaluates an expression argument into a synthetic field; false when the
  // aggregate has no expression argument or the allocation failed.
  bool TryCreateExpressionField(Item_sum *item, VectorizedGroupProcessor::AggregateInfo *info);
  bool SetupColumnChunks();
  bool EnsureBatchCapacity(size_t capacity);
  void UpdateBatchSizeFromPerformance(double processing_time_ms);

  bool SetupBatchChunks();
  // Fields the batch layout must expose: projection, GROUP BY keys, arguments.
  bool CollectBatchFields(std::pmr::vector<Field *> *required_fields);
  // One ColumnChunk per batch column, aligned with the source schema.
  bool BuildBatchChunks(const std::pmr::vector<Field *> &required_fields, const char **error);
  void ResolveGroupKeyFields();

  // Ask the batch source to reduce a bit-packed column instead of materialising
  // it, for the columns whose only consumers are COUNT/SUM/MIN/MAX.
  void RequestPackedReductions();

  /** Fold one batch that arrived as a reduction rather than as values. */
  int AddReducedBatch(const PackedReduction &reduction, const VectorizedGroupProcessor::AggregateInfo &info);
  bool RestoreGroupKeyField(size_t row_idx);

  // Batch processing
  int ProcessVectorizedAggregates();
  int ProcessVectorizedAggregates(const std::pmr::vector<ColumnChunk> &col_chunks, size_t row_count);
  int ReduceSingleAggregateRange(const std::pmr::vector<ColumnChunk> &col_chunks, size_t start, size_t row_count);
  void RestoreRowFromBatch(size_t row_idx, size_t agg_idx);

  // Aggregate type handlers
  int ProcessCountAggregates(const std::pmr::vector<size_t> &count_indices);
  int ProcessSumAggregates(const std::pmr::vector<size_t> &sum_indices);
  int ProcessMinMaxAggregates(const std::pmr::vector<size_t> &minmax_indices);
  int ProcessAvgAggregates(const std::pmr::vector<size_t> &avg_indices);

  // Utility methods
  // Exact decimal scale of an arithmetic tree, or -1 when unknown. The free
  // VectorizableAggregateValueExpr() gate shares this rule with the executor.
  friend Item *VectorizableAggregateValueExpr(Item_sum *item);
  static int ExactDecimalScale(const Item *item, int depth = 0);
  static bool IsStorableArithmeticTree(const Item *item, int depth = 0);
  template <class Transfer>
  static bool TransferDecimal(my_decimal *value, bool write, Transfer &&transfer);

  bool IsSimpleAggregate(Item_sum *item) const;
  Field *GetPrimaryFieldForAggregate(Item_sum *item) const;

  // Argument of `item` when it is an expression this iterator can aggregate
  // over (see AggregateInfo::value_expr); nullptr otherwise.
  Item *GetAggregateValueExpr(Item_sum *item) const;

  // Build a Field that describes the result of `expr`, with its own storage,
  // so an evaluated expression can be stored and read back like a column.
  Field *CreateExpressionField(Item *expr) const;

  // Evaluate every expression aggregate's argument for the row currently in
  // the table buffers and store it into that aggregate's synthetic field.
  // True when any aggregate takes an expression argument (see
  // AggregateInfo::value_expr).
  bool HasExpressionAggregate() const;

  bool EvaluateExpressionFields();

  bool AppendCurrentRowToChunks();
};

/**
 * The legacy optimizer plans an unsorted GROUP BY as
 *   Table scan on <temporary>  <-  Aggregate using temporary table  <-  scan
 * and rebinds the SELECT list to the temp table's Fields.  Core MySQL fills
 * that temp table with a per-row hash-probe + ha_update_row loop, which the
 * profiler showed dominating grouped analytical queries.
 *
 * This iterator keeps the exact same plan shape (so no Item/Field rebinding is
 * needed and it works identically under the legacy and hypergraph optimizers),
 * but produces the group rows with Rapid's vectorized hash/stream aggregate and
 * writes each FINISHED group into the temp table exactly once -- mirroring the
 * "insert new row" branch of TemptableAggregateIterator, with no update branch.
 * Read() then just scans the materialized temp table.
 */
class VectorizedTemptableAggregateIterator final : public TableRowIterator {
 public:
  VectorizedTemptableAggregateIterator(THD *thd, unique_ptr_destroy_only<RowIterator> subquery_iterator,
                                       Temp_table_param *temp_table_param, TABLE *table,
                                       unique_ptr_destroy_only<RowIterator> table_iterator, JOIN *join, int ref_slice,
                                       pack_rows::TableCollection tables, bool rollup, AggregateStrategy strategy,
                                       ORDER *hash_output_order, double expected_rows, size_t hash_memory_limit)
      : TableRowIterator(thd, table),
        m_agg_iterator(NewIterator<VectorizedAggregateIterator>(thd, thd->mem_root, std::move(subquery_iterator), join,
                                                                std::move(tables), rollup, strategy, hash_output_order,
                                                                expected_rows, hash_memory_limit)),
        m_table_iterator(std::move(table_iterator)),
        m_temp_table_param(temp_table_param),
        m_join(join),
        m_ref_slice(ref_slice) {}

  bool Init() override;
  int Read() override;

  void SetNullRowFlag(bool is_null_row) override { m_table_iterator->SetNullRowFlag(is_null_row); }

  void EndPSIBatchModeIfStarted() override { m_table_iterator->EndPSIBatchModeIfStarted(); }

  void UnlockRow() override {}

 private:
  // Write the group currently held by m_agg_iterator (keys in the base-table
  // Fields, aggregates in the JOIN's Item_sum objects) into the temp table.
  bool WriteCurrentGroup();

  unique_ptr_destroy_only<RowIterator> m_agg_iterator;    // VectorizedAggregateIterator over the subquery
  unique_ptr_destroy_only<RowIterator> m_table_iterator;  // scan of the filled temp table

  Temp_table_param *m_temp_table_param{nullptr};
  JOIN *const m_join{nullptr};

  const int m_ref_slice;
  bool m_materialized{false};

  bool using_hash_key() const { return table()->hash_field != nullptr; }
};
}  // namespace Executor
}  // namespace ShannonBase
#endif  // __SHANNONBASE_TABLE_AGGREGATE_ITERATOR_H__
