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

   The fundmental code for imcs. It's based on mysql executor iterators.
*/

#include "storage/rapid_engine/executor/iterators/hash_join_iterator.h"

#define XXH_INLINE_ALL
#include <xxhash.h>
#undef XXH_INLINE_ALL
#include <array>
#include <atomic>
#include <bit>
#include <climits>
#include <cstdio>
#include <cstring>
#include <list>
#include <memory_resource>
#include <mutex>
#include <new>
#include <optional>
#include <type_traits>

#include "scope_guard.h"
#include "sql/current_thd.h"
#include "sql/debug_sync.h"
#include "sql/item_cmpfunc.h"  //Item_eq_base
#include "sql/opt_trace.h"
#include "sql/sql_lex.h"
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/cost/planning_statistics.h"
#include "storage/rapid_engine/executor/iterators/table_scan_iterator.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/resource_management/io_scheduler.h"
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
namespace {
// Policy choices; stored-data sizes are derived from their types.
constexpr size_t kCapacityGrowthFactor{2};
constexpr size_t kAntiProbeLimit{256};
constexpr size_t kInitialAppendCapacity{64};  // initial vector element count, not bytes
constexpr size_t kAuxiliaryGrantDivisor{8};
constexpr size_t kSmallGrantAuxiliaryDivisor{4};
constexpr size_t kSpillGrantDivisor{8};
// A partition pair and its output runs open one spill file each; a refused
// file turns a spill into an error, so the workspace keeps a floor.
constexpr size_t kMinimumSpillWorkspace = 256 * SHANNON_KB;
constexpr size_t kInputWorkspaceDivisor{8};
constexpr size_t kGrowthHeadroomDivisor{4};
// One batch must be able to reach the grant it needs; a single doubling leaves
// a large build spilling while the pool still has room.
constexpr size_t kMaxGrowthSteps{4};
constexpr size_t kMinimumJoinGrant = 4 * SHANNON_MB;
constexpr size_t kBucketBudgetDivisor{4};
constexpr size_t kFinalizeCacheDivisor{4};  // leave L2 for source tuples and other operators
constexpr size_t kMinimumParallelWorkers{2};
constexpr size_t kBloomMinimumBuildRows{128};
constexpr double kBloomMinimumProbeRatio{2.0};
constexpr size_t kBloomFirstSampleRows = 4 * SHANNON_KB;
constexpr size_t kBloomResampleRows = 64 * SHANNON_KB;
constexpr size_t kAllocatorOverheadAllowance{CACHE_LINE_SIZE};
// The decimal text bound also bounds its binary encoding. Include the
// multi-column length/type byte and the NULL-safe-equality byte.
constexpr size_t kScalarJoinKeyBufferBytes = DECIMAL_MAX_STR_LENGTH + 2 * sizeof(uint8_t);
constexpr size_t kStringJoinKeyTagsBytes = sizeof(uint32_t) + sizeof(uint8_t);

size_t AntiBitmapBytes(size_t available) { return std::min<size_t>(available / 32, 128 * SHANNON_KB); }

size_t CeilDivide(size_t value, size_t divisor) { return value / divisor + (value % divisor != 0); }

size_t SaturatingMultiply(size_t left, size_t right) {
  return right && left > SIZE_MAX / right ? SIZE_MAX : left * right;
}

size_t InitialJoinBatchRows(const pack_rows::TableCollection &build, const pack_rows::TableCollection &probe,
                            size_t grant, size_t lanes, bool batch_probes) {
  size_t row_bytes{0};
  for (const auto *tables : {&build, &probe}) {
    for (const auto &table : tables->tables()) {
      for (const auto &column : table.columns) {
        row_bytes += std::max<size_t>(column.field->pack_length(), Utils::Util::normalized_length(column.field)) +
                     sizeof(uint8_t);
      }
    }
  }

  const size_t workspace = grant / kInputWorkspaceDivisor;
  // A chained probe fills its input from several child batches. Allow
  // one L2 per lane for this dispatch, bounded by the shared workspace.
  const size_t cache_rows = SelectBatchRows(row_bytes, workspace);
  const bool chained = batch_probes && lanes > 1;
  const size_t per_lane = chained ? 4 * cache_rows : std::min(Parallel::ParallelSource::kBatchRows, cache_rows);
  const size_t max_rows = chained ? 16384 : 8192;
  // Size for the aggregate cache of the admitted lanes. The exact layouts
  // (including column headers and null masks) are checked again at Init.
  return std::max<size_t>(1, std::min({max_rows, per_lane * lanes, workspace / std::max<size_t>(1, row_bytes)}));
}

// Keep allocation refusal local: iterator callers use status returns, and a
// budget refusal must not escape into the SQL executor as a C++ exception.
template <class Allocate>
bool AllocateJoinAux(Allocate allocate) {
  bool injected_failure{false};

  DBUG_EXECUTE_IF("rapid_join_aux_bad_alloc", { injected_failure = true; });

  if (!injected_failure && ShannonBase::Utils::Allocation(allocate)) return false;

  my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join auxiliary memory exhausted");
  return true;
}

// The build keeps three quarters of the grant at scale: an eighth for
// auxiliary buffers and an eighth for spill workspace, the latter never below
// its floor. Whatever the caller does not ask for stays in the workspace.
struct JoinGrantSplit {
  size_t build{0};
  size_t auxiliary{0};
  size_t spill{0};
};

inline JoinGrantSplit SplitJoinGrant(size_t requested, size_t grant) {
  JoinGrantSplit split;
  // Auxiliary chunks (probe rows, batch transport) need a quarter of a small
  // grant. Above the spill floor threshold an eighth suffices, so a large
  // build gets three quarters of the grant.
  split.auxiliary =
      grant >= 4 * kMinimumSpillWorkspace ? grant / kAuxiliaryGrantDivisor : grant / kSmallGrantAuxiliaryDivisor;
  const size_t spill_floor = std::min(kMinimumSpillWorkspace, grant / 4);
  split.spill = std::max(grant / kSpillGrantDivisor, spill_floor);
  const size_t reserved = split.auxiliary + split.spill;
  const size_t ceiling = grant > reserved ? grant - reserved : 0;
  split.build = std::min(requested == 0 ? grant : requested, ceiling);
  split.spill += ceiling - split.build;
  return split;
}

inline size_t RetainedBuildLimit(size_t requested, size_t grant) {
  // A caller's old unlimited sentinel must not bypass the operator grant.
  return SplitJoinGrant(requested, grant).build;
}

inline size_t AuxiliaryGrantFor(size_t grant) { return SplitJoinGrant(0, grant).auxiliary; }

inline size_t SpillGrantFor(size_t requested, size_t grant) { return SplitJoinGrant(requested, grant).spill; }

size_t ColumnChunkStorageBytes(const ColumnChunk &chunk, size_t capacity) {
  return chunk.valid() ? chunk.storage_bytes_for(capacity) : 0;
}

size_t GrowthCapacity(size_t current, size_t required) {
  size_t capacity = current == 0 ? kInitialAppendCapacity : current;
  while (capacity < required) {
    if (capacity > std::numeric_limits<size_t>::max() / kCapacityGrowthFactor) return required;
    capacity *= kCapacityGrowthFactor;
  }
  return capacity;
}

// Dynamic claims can give one worker most of the input. Share the budget
// across batches, keeping the row loop and the worker scratch independent.
struct BatchMemory final : std::pmr::memory_resource {
  explicit BatchMemory(size_t limit) : budget(limit) {}

  void *do_allocate(size_t bytes, size_t alignment) override {
    const std::lock_guard guard(m_lock);
    return budget.allocate(bytes, alignment);
  }

  void do_deallocate(void *ptr, size_t bytes, size_t alignment) override {
    const std::lock_guard guard(m_lock);
    budget.deallocate(ptr, bytes, alignment);
  }

  bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }

  ResMgmt::BoundedMemoryResource budget;

 private:
  std::mutex m_lock;
};

struct LocalRow {
  uint64_t ordinal, hash;
  size_t offset;
  size_t key_offset;
};

struct LocalBatch {
  LocalBatch(BatchMemory *memory, size_t column_bytes)
      : rows(memory),
        key_lengths(memory),
        bytes(memory),
        arena(column_bytes, memory),
        storage(memory->budget.limit(), &arena),
        columns(&storage) {}

  std::pmr::vector<LocalRow> rows;
  std::pmr::vector<uint32_t> key_lengths;  // non-direct keys only
  std::pmr::vector<uchar> bytes;
  // Reserve the column descriptors and buffers together. The list keeps
  // the arena and all allocator pointers stable through publication.
  std::pmr::monotonic_buffer_resource arena;
  ResMgmt::BoundedMemoryResource storage;
  std::pmr::vector<ColumnChunk> columns;
  uint32_t index{0};
};
}  // namespace

// Buckets stay partitioned. Fixed-width direct builds retain the original
// column batches, so only row locations need to follow the hash permutation.
struct VectorizedHashJoinIterator::ParallelBuildState {
  struct Partition {
    explicit Partition(ResMgmt::BoundedMemoryResource *memory) : columns(memory) {}

    size_t begin{0}, count{0};
    std::pmr::vector<ColumnChunk> columns;
  };

  // Unique fixed-width batches retain their original layout. Store the location
  // directly in HashSlot::build_row_idx, leaving slot order independent.
  static constexpr size_t kBatchRows = Parallel::ParallelSource::kBatchRows;
  struct Location {
    uint32_t batch, row;
  };

  static uint32_t PackedLocation(uint32_t batch, size_t row) {
    assert(row < kBatchRows);
    return static_cast<uint32_t>(batch * kBatchRows + row);
  }

  ParallelBuildState(ResMgmt::BoundedMemoryResource *memory, size_t limit)
      : charge(memory, sizeof(ParallelBuildState)),
        partitions(memory),
        batches_memory(limit),
        retained(&batches_memory),
        blocks(memory),
        locations(memory) {}

  ResMgmt::BoundedMemoryResource::Reservation charge;
  std::pmr::vector<Partition> partitions;
  // Resources outlive every list node and its column buffers.
  ResMgmt::BoundedMemoryResource::Reservation payload_charge;
  BatchMemory batches_memory;
  std::pmr::list<LocalBatch> retained;
  std::pmr::vector<const LocalBatch *> blocks;
  std::pmr::vector<Location> locations;
  unsigned bucket_shift{0};

  size_t PartitionFor(uint64_t hash) const { return (hash >> bucket_shift) & (partitions.size() - 1); }
};

const std::pmr::vector<ColumnChunk> &VectorizedHashJoinIterator::BuildColumns(size_t *row) const {
  if (!m_parallel_build) return m_build_columns;

  if (!m_parallel_build->locations.empty()) {
    const auto &location = m_parallel_build->locations[*row];
    *row = location.row;
    return m_parallel_build->blocks[location.batch]->columns;
  }
  if (!m_parallel_build->blocks.empty()) {
    const size_t batch = *row / ParallelBuildState::kBatchRows;
    *row %= ParallelBuildState::kBatchRows;
    return m_parallel_build->blocks[batch]->columns;
  }
  const auto &parts = m_parallel_build->partitions;
  // Finalize assigns slot i to build row i, using the same bucket range as scatter.
  ut_a(*row < m_hash_slots.size() && m_hash_slots[*row].build_row_idx == *row);

  const auto &part = parts[m_parallel_build->PartitionFor(m_hash_slots[*row].hash)];
  ut_a(*row >= part.begin && *row - part.begin < part.count);
  *row -= part.begin;
  return part.columns;
}

VectorizedHashJoinIterator::VectorizedHashJoinIterator(
    THD *thd, unique_ptr_destroy_only<RowIterator> build_input, const Prealloced_array<TABLE *, 4> &build_input_tables,
    double estimated_build_rows, unique_ptr_destroy_only<RowIterator> probe_input,
    const Prealloced_array<TABLE *, 4> &probe_input_tables, bool store_rowids, table_map tables_to_get_rowid_for,
    size_t max_memory_available, const std::vector<HashJoinCondition> &join_conditions, bool allow_spill_to_disk,
    JoinType join_type, const Mem_root_array<Item *> &extra_conditions, HashJoinInput first_input,
    bool probe_input_batch_mode, uint64_t *hash_table_generation, double estimated_probe_rows,
    double estimated_output_rows, bool preserve_probe_order, RuntimeJoinKeySet *key_set, Field *key_set_capture_field)
    : RowIterator(thd),
      // Recursive 16-way partitions need workspace independently of the build
      // buffer. This is a request; global/query/operator caps still take precedence.
      m_memory_reservation(ResMgmt::reserve_query_memory(thd, ResMgmt::QueryMemoryOperator::kHashJoin,
                                                         std::max<size_t>(max_memory_available, kMinimumJoinGrant))),
      m_spill_memory(SpillGrantFor(max_memory_available, m_memory_reservation.bytes()), m_memory_reservation.bytes()),
      m_aux_memory(AuxiliaryGrantFor(m_memory_reservation.bytes())),
      m_build_memory(RetainedBuildLimit(max_memory_available, m_memory_reservation.bytes())),
      m_cardinality(estimated_output_rows),
      m_build_input(std::move(build_input)),
      m_probe_input(std::move(probe_input)),
      m_build_input_tables(build_input_tables, store_rowids, store_rowids ? tables_to_get_rowid_for : 0, 0),
      m_probe_input_tables(probe_input_tables, store_rowids, store_rowids ? tables_to_get_rowid_for : 0, 0),
      m_join_type(join_type),
      m_max_memory_available(RetainedBuildLimit(max_memory_available, m_memory_reservation.bytes())),
      m_batch_size(InitialJoinBatchRows(
          m_build_input_tables, m_probe_input_tables, m_memory_reservation.bytes(),
          estimated_probe_rows >= Parallel::ParallelScanState::kClaimRows ? Parallel::MaxThreads(thd) : 1,
          join_type == JoinType::INNER && probe_input_tables.size() > 1 && extra_conditions.size() == 0)),
      m_allow_spill_to_disk(allow_spill_to_disk),
      m_preserve_probe_order(preserve_probe_order),
      m_probe_input_batch_mode(probe_input_batch_mode),
      m_tables_to_get_rowid_for(store_rowids ? tables_to_get_rowid_for : 0),
      m_first_input(first_input),
      m_state(State::BUILDING_HASH_TABLE),
      m_curr_build_size(0),
      m_curr_probe_size(0),
      m_extra_condition(nullptr),
      m_hash_table_gen(hash_table_generation),
      m_last_hash_table_gen(0),
      m_estimated_build_rows(estimated_build_rows),
      m_estimated_probe_rows(estimated_probe_rows) {
  m_join_key_set = key_set;
  m_join_key_set_capture_field = key_set_capture_field;
  if (AllocateJoinAux([&] {
        m_join_conditions.reserve(join_conditions.size());
        for (const auto &condition : join_conditions) m_join_conditions.emplace_back(condition);
      })) {
    m_aux_initialization_failed = true;
    return;
  }

  // Handle extra conditions similar to original implementation
  if (extra_conditions.size() == 1) {
    m_extra_condition = extra_conditions[0];
  } else if (extra_conditions.size() > 1) {
    List<Item> items;
    for (Item *cond : extra_conditions) {
      items.push_back(cond);
    }
    m_extra_condition = new (thd->mem_root) Item_cond_and(items);
    m_extra_condition->quick_fix_field();
    m_extra_condition->update_used_tables();
    m_extra_condition->apply_is_true();
  }
  // Eviction is cooperative: another operator of this query may ask this join
  // to free bytes, and the build loop then spills at its next capacity check.
  ResMgmt::register_evictable(thd, ResMgmt::QueryMemoryOperator::kHashJoin, this);
}

VectorizedHashJoinIterator::~VectorizedHashJoinIterator() {
  // Release a probe PSI batch left active by an aborted query.
  if (m_probe_input) m_probe_input->EndPSIBatchModeIfStarted();

  ResMgmt::unregister_evictable(this);
  PublishBloomStats();
}

size_t VectorizedHashJoinIterator::Evict(size_t target) {
  size_t freed{0};
  // A completed in-memory build no longer needs growth headroom. Return
  // unused bytes before dropping a live filter or spilling a sibling join.
  if (!m_spilled && m_state == State::PROBING_HASH_TABLE) {
    const size_t keep = std::max(m_build_memory.used(), kMinimumJoinGrant);
    if (m_build_memory.limit() > keep) {
      freed = std::min(target, m_build_memory.limit() - keep);
      m_max_memory_available = m_build_memory.limit() - freed;
      m_build_memory.set_limit(m_max_memory_available);
      m_memory_reservation.release_bytes(freed);
      m_stats.build_memory_limit_bytes = m_max_memory_available;
      if (freed == target) return freed;
    }
  }

  // The runtime bloom filter is optional: dropping it cannot change a result row.
  if (m_bloom_active && m_bloom.bytes() != 0) {
    const size_t bytes = m_bloom.bytes();
    freed += bytes;
    m_bloom.reset();
    m_bloom_active = false;
    m_bloom_pushdown_disabled = true;  // do not rebuild it under pressure
    m_memory_reservation.release_bytes(bytes);
    const size_t limit = m_build_memory.limit();
    m_build_memory.set_limit(limit > bytes ? limit - bytes : m_build_memory.used());
    m_max_memory_available = m_build_memory.limit();
    m_stats.build_memory_limit_bytes = m_max_memory_available;
  }

  if (freed >= target) return freed;

  // Retained build chunks back rows being probed; report the pressure instead.
  if (!m_spilled && m_in_build_loop) m_evict_requested = true;
  return freed;
}

void VectorizedHashJoinIterator::TrimBuildBudget() {
  if (m_spilled) return;
  const size_t current = m_memory_reservation.bytes();
  if (current == 0) return;

  const size_t build_keep = std::min(m_build_memory.limit(), std::max(m_build_memory.used(), kMinimumJoinGrant));
  const size_t aux_keep =
      std::min(m_aux_memory.limit(), std::max(m_aux_memory.used() + SHANNON_MB, m_aux_memory.used()));
  const size_t spill_reserved = m_spill_memory.reserved();
  const size_t spill_keep = std::min(spill_reserved, m_spill_memory.limit());
  if (spill_keep < spill_reserved) return;
  if (build_keep + aux_keep + spill_keep >= current) return;

  const size_t release = current - (build_keep + aux_keep + spill_keep);
  m_max_memory_available = build_keep;
  m_build_memory.set_limit(build_keep);
  m_aux_memory.set_limit(aux_keep);

  if (spill_keep == 0) m_spill_memory.set_limits(0, 0);
  m_memory_reservation.release_bytes(release);
  m_stats.build_memory_limit_bytes = build_keep;
}

bool VectorizedHashJoinIterator::GrowBuildBudget() {
  const size_t current = m_memory_reservation.bytes();
  if (current == 0) return false;

  const size_t want = current > SIZE_MAX / kCapacityGrowthFactor ? current : current * kCapacityGrowthFactor;
  size_t granted = current;
  // The governor may allocate STL metadata while collecting eviction victims.
  // Preserve any partial grant obtained before that metadata allocation failed.
  if (!ShannonBase::Utils::Allocation([&] {
        granted = ResMgmt::grow_query_memory(m_memory_reservation, ResMgmt::QueryMemoryOperator::kHashJoin, want, this);
      })) {
    granted = m_memory_reservation.bytes();
  }
  if (granted <= current) return false;

  // Grow every child budget, including spill file workspace, inside the
  // already-acquired parent grant. Existing spill-file leases remain valid.
  const auto split = SplitJoinGrant(granted, granted);
  const size_t build = split.build;
  // A prior Bloom eviction may have reduced the parent grant while leaving
  // live probe buffers intact. Charge those before assigning the remainder.
  const size_t auxiliary = std::max<size_t>(split.auxiliary, m_aux_memory.used());
  if (auxiliary > granted - build || !m_spill_memory.set_limits(granted - build - auxiliary, granted)) {
    // A build can only grow before spilling, so no live workspace can prevent
    // this increase. Keep the prior split if that invariant ever changes.
    m_memory_reservation.release_bytes(granted - current);
    return false;
  }

  m_max_memory_available = build;
  m_build_memory.set_limit(build);
  m_aux_memory.set_limit(auxiliary);
  return true;
}

void VectorizedHashJoinIterator::MaybeGrowBuildBudget() {
  if (m_spilled || m_build_growth_exhausted || m_max_memory_available == 0) return;
  // Another operator asked for bytes back: do not take more, let the next
  // capacity check spill instead.
  if (m_evict_requested) return;

  // Grow at three quarters so the next batch never has to unwind: a failed
  // batch read has already consumed rows from the child. Repeat while the new
  // limit is still that close, so a large build converges in one batch instead
  // of growing once per batch.
  for (size_t step = 0; step < kMaxGrowthSteps; ++step) {
    const size_t used = m_build_memory.used();
    if (used < m_max_memory_available - m_max_memory_available / kGrowthHeadroomDivisor) return;

    if (!GrowBuildBudget()) {
      m_build_growth_exhausted = true;
      return;
    }
  }
}

void VectorizedHashJoinIterator::PublishBloomStats() {
  RAPID_COUNT(query_hash_join_bloom_builds_total, m_stats.bloom_bytes != 0);
  RAPID_COUNT(query_hash_join_bloom_bytes_total, m_stats.bloom_bytes);
  RAPID_COUNT(query_hash_join_bloom_checks_total, m_stats.bloom_checks);
  RAPID_COUNT(query_hash_join_bloom_rejects_total, m_stats.bloom_rejects);
  RAPID_COUNT(query_hash_join_bloom_disabled_total, m_stats.bloom_adaptively_disabled);
  RAPID_COUNT(query_hash_join_bloom_scan_rejects_total, m_stats.bloom_scan_rejects);

  m_stats.bloom_scan_rejects = 0;
  m_stats.bloom_bytes = m_stats.bloom_checks = m_stats.bloom_rejects = 0;
  m_stats.bloom_adaptively_disabled = false;
}

bool VectorizedHashJoinIterator::Init() {
  m_probe_fanout = false;
  m_evict_requested = false;
  m_build_growth_exhausted = false;
  m_cardinality.Reset();
  PublishBloomStats();

  // Clear a stale probe PSI batch from a previous execution.
  m_probe_input->EndPSIBatchModeIfStarted();

  if (m_aux_initialization_failed) return true;

  if (!m_memory_reservation) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid query memory reservation exhausted");
    return true;
  }

  DBUG_EXECUTE_IF("rapid_iterator_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid iterator allocation failure");
    return true;
  });

  m_restore_field = nullptr;
  m_restore_dictionary.reset();

  // Batch lookahead belongs to one execution. A re-execution (correlated
  // subquery/PS reuse) must never replay rows pushed back by the prior run.
  m_lookahead_count = 0;
  m_lookahead_start = 0;
  m_probe_resume_row = kInvalidHashSlot;

  decltype(m_lookahead_chunks)(&m_aux_memory).swap(m_lookahead_chunks);
  decltype(m_chunk_map)(&m_aux_memory).swap(m_chunk_map);
  ClearExtraConditionExpression();
  ClearBufferedKey();

  m_bloom.reset();
  m_bloom_active = false;
  m_bloom_sample_checks = m_bloom_sample_rejects = 0;
  m_bloom_pushdown_disabled = false;
  m_pushdown_checks = m_pushdown_rejects = 0;
  m_stats = PerformanceStats{};
  m_stats.build_memory_limit_bytes = m_max_memory_available;

  // Spill state is per-execution: a re-execution (correlated subquery / PS
  // reuse) must not inherit another run's partitions or merge cursors.
  m_spilled = false;
  m_spill_output_ready = false;
  m_unordered_spill = false;
  m_unordered_run_index = 0;
  m_unordered_run = nullptr;
  m_unordered_spill = false;
  m_unordered_run_index = 0;
  m_unordered_run = nullptr;
  m_probe_ordinal_counter = 0;

  for (auto &f : m_build_partitions) f.reset();
  for (auto &f : m_probe_partitions) f.reset();

  decltype(m_output_runs)(&m_aux_memory).swap(m_output_runs);

  m_unmatched_run.reset();

  decltype(m_merge_heads)(&m_aux_memory).swap(m_merge_heads);
  decltype(m_probe_ordinals)(&m_aux_memory).swap(m_probe_ordinals);
  decltype(m_spill_zero_build)(&m_aux_memory).swap(m_spill_zero_build);
  decltype(m_block_prev_flags)(&m_aux_memory).swap(m_block_prev_flags);
  decltype(m_block_matched)(&m_aux_memory).swap(m_block_matched);
  decltype(m_spill_row_buffer)(&m_aux_memory).swap(m_spill_row_buffer);

  m_build_capacity_exceeded = false;
  m_pending_build_rows = 0;
  m_spill_rows = 0;
  m_spill_bytes = 0;

  // Vectorized hash join spills through its ordered partition/merge protocol.

  // Similar to original HashJoinIterator::Init()
  m_build_input->SetNullRowFlag(false);
  const bool defer_probe_init = m_join_key_set != nullptr;
  // A parallel spill can bypass capture on a subsequent initialization.
  if (defer_probe_init) m_join_key_set->Reset();

  // Check for hash table reuse optimization
  if (!defer_probe_init && m_hash_table_gen != nullptr && *m_hash_table_gen == m_last_hash_table_gen &&
      !m_build_columns.empty()) {
    UpdateBuildMemoryPeak();

    if (BuildMemoryWouldExceed(0)) return ReportBuildMemoryLimit();

    BuildRuntimeFilter();
    CompileExtraConditionExpression();
    ResolveBufferedKey();

    m_state = State::PROBING_HASH_TABLE;
    m_curr_probe_size = 0;

    ResetProbeCursor();

    if (m_probe_input->Init()) return true;
    if (m_probe_input_batch_mode) m_probe_input->StartPSIBatchMode();
    return false;
  }

  if (m_build_input->Init() || (!defer_probe_init && m_probe_input->Init())) return true;
  m_parallel_build.reset();
  decltype(m_anti_summary)(&m_build_memory).swap(m_anti_summary);

  // Encoded payloads keep the input's dictionary for the whole execution.
  m_build_batch_input = ResolveBatchInput(m_build_input, m_build_input_tables);
  m_probe_batch_input = ResolveBatchInput(m_probe_input, m_probe_input_tables);

  // Empty join conditions mean a cartesian product: every row shares the empty key.
  // Start small and grow from actual input: a row-mode input retains full MySQL
  // record images, so its chunks are pack_length()-wide.
  const bool build_row_image = (m_build_batch_input == nullptr);
  const bool probe_row_image = (m_probe_batch_input == nullptr);
  m_columns_hold_row_images = build_row_image || probe_row_image;
  // The two sides can differ; spill replay must rebuild each with its own layout.
  m_build_row_image = build_row_image;
  m_probe_row_image = probe_row_image;

  if (PrepareInputWorkspace()) return true;

  const size_t build_capacity = m_batch_size;
  if (InitializeColumnChunks(m_build_input_tables, m_build_columns, build_capacity, false, build_row_image) ||
      InitializeColumnChunks(m_probe_input_tables, m_probe_columns, m_batch_size, false, probe_row_image) ||
      (m_build_batch_input != nullptr &&
       InitializeColumnChunks(m_build_input_tables, m_build_batch_columns, m_batch_size, true, false)) ||
      (m_probe_batch_input != nullptr &&
       InitializeColumnChunks(m_probe_input_tables, m_probe_batch_columns, m_batch_size, true, false))) {
    return true;
  }

  ResolveDirectKey();
  ResolveBufferedKey();
  CompileExtraConditionExpression();

  // Sizing policy reads this once; column widths are fixed for the execution.
  size_t footprint = sizeof(HashSlot) + sizeof(uint64_t);
  for (const ColumnChunk &chunk : m_build_columns) {
    if (chunk.valid()) footprint += chunk.width() + sizeof(uint8_t);
  }
  m_build_row_footprint = footprint;

  UpdateBuildMemoryPeak();
  if (BuildMemoryWouldExceed(0)) return ReportBuildMemoryLimit();

  size_t key_bytes{0};
  for (const auto &condition : m_join_conditions) {
    size_t part{kScalarJoinKeyBufferBytes};  // integer, double, decimal and direct-key tags
    auto *eq = condition.join_condition();
    if (eq->compare_type() == STRING_RESULT || eq->compare_type() == ROW_RESULT) {
      const auto *cs = eq->compare_collation();
      if (condition.max_character_length() > UINT32_MAX / cs->mbmaxlen) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join key exceeds its memory budget");
        return true;
      }
      part = std::max(part, size_t(cs->coll->strnxfrmlen(cs, condition.max_character_length() * cs->mbmaxlen)) +
                                kStringJoinKeyTagsBytes);
    }

    if (part > UINT32_MAX - key_bytes) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join key exceeds its memory budget");
      return true;
    }
    key_bytes += part;
  }

  if (!PrepareBudgetedString(&m_join_key_buffer, &m_join_key_storage, key_bytes)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join key exceeds its memory budget");
    return true;
  }

  m_state = State::BUILDING_HASH_TABLE;
  m_curr_probe_size = 0;
  ResetProbeCursor();

  if (defer_probe_init) {
    if (BuildHashTable()) return true;

    m_state = State::PROBING_HASH_TABLE;
    ResetProbeCursor();
    if (m_probe_input->Init()) return true;
    if (m_spilled && RunSpilledJoin() != 0) return true;
  }

  // Start only after fallible setup, so an Init failure cannot leak batching.
  if (m_probe_input_batch_mode) m_probe_input->StartPSIBatchMode();

  return false;
}

bool VectorizedHashJoinIterator::PrepareInputWorkspace() {
  // Probe and child batch chunks share half of this workspace; the rest is for
  // keys, merge state and lookahead.
  const size_t limit = m_memory_reservation.bytes() / kInputWorkspaceDivisor;
  const auto fits = [&](size_t capacity) {
    size_t used{0};
    size_t allowance{limit};
    const auto add = [&](size_t bytes) {
      if (bytes > allowance - used) return false;
      used += bytes;
      return true;
    };
    const auto layout = [&](const pack_rows::TableCollection &tables, bool input_layout, bool row_image) {
      const auto field_bytes = [&](Field *field, bool required) {
        if (!add(sizeof(ColumnChunk))) return false;
        if (!required) return true;

        const size_t width = row_image ? field->pack_length() : Utils::Util::normalized_length(field);
        if (width > (allowance - used) / capacity) return false;

        return add(width * capacity) && add(CeilDivide(capacity, CHAR_BIT)) && add(sizeof(bit_array_t));
      };
      if (input_layout && tables.tables().size() == 1) {
        const auto &packed = tables.tables()[0];
        TABLE *table = packed.table;
        for (uint i = 0; i < table->s->fields; ++i) {
          Field *field = table->field[i];
          bool required = bitmap_is_set(table->read_set, i);
          for (const auto &column : packed.columns) required = required || column.field == field;

          if (!field_bytes(field, required && !field->is_flag_set(NOT_SECONDARY_FLAG))) return false;
        }
      } else {
        for (const auto &table : tables.tables()) {
          for (const auto &column : table.columns) {
            if (!field_bytes(column.field, true)) return false;
          }
        }
      }
      return true;
    };

    if (!layout(m_probe_input_tables, false, m_probe_row_image) ||
        (m_build_batch_input && !layout(m_build_input_tables, true, false)) ||
        (m_probe_batch_input && !layout(m_probe_input_tables, true, false)))
      return false;

    used = 0;
    allowance = m_max_memory_available;
    return layout(m_build_input_tables, false, m_build_row_image);
  };

  while (!fits(m_batch_size)) {
    if (m_batch_size == 1) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join input row exceeds its workspace");
      return true;
    }
    m_batch_size = std::max<size_t>(1, m_batch_size / 2);
  }
  return false;
}

bool VectorizedHashJoinIterator::InitializeColumnChunks(const pack_rows::TableCollection &tables,
                                                        std::pmr::vector<ColumnChunk> &chunks, size_t capacity,
                                                        bool input_layout, bool row_image) {
  std::pmr::vector<ColumnChunk>(chunks.get_allocator()).swap(chunks);
  auto *memory = &chunks == &m_build_columns ? &m_build_memory : &m_aux_memory;
  const auto make_chunk = [row_image, capacity, memory](std::pmr::vector<ColumnChunk> &out, Field *field) {
    if (row_image)
      out.emplace_back(field, capacity, field->pack_length(), memory);
    else
      out.emplace_back(field, capacity, memory);
    // A refused buffer would silently drop the column from the batch layout.
    return !out.back().failed();
  };

  if (input_layout && tables.tables().size() == 1) {
    const pack_rows::Table &packed_table = tables.tables()[0];
    TABLE *table = packed_table.table;
    if (!ShannonBase::Utils::Reserve(chunks, table->s->fields))
      return AllocationError("Rapid hash join input descriptors allocation failed");

    for (uint field_idx = 0; field_idx < table->s->fields; ++field_idx) {
      Field *field = table->field[field_idx];
      bool required = bitmap_is_set(table->read_set, field_idx);
      for (const pack_rows::Column &column : packed_table.columns) required = required || column.field == field;

      if (required && !field->is_flag_set(NOT_SECONDARY_FLAG)) {
        if (!make_chunk(chunks, field)) {
          my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join auxiliary memory exhausted");
          return true;
        }
      } else
        chunks.emplace_back(nullptr, 0);
    }
    return false;
  }

  size_t column_count{0};
  for (const auto &table : tables.tables()) column_count += table.columns.size();

  if (!ShannonBase::Utils::Reserve(chunks, column_count))
    return AllocationError("Rapid hash join column descriptors allocation failed");

  for (const pack_rows::Table &table : tables.tables()) {
    for (const pack_rows::Column &column : table.columns) {
      if (!make_chunk(chunks, column.field)) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join auxiliary memory exhausted");
        return true;
      }
    }
  }

  return false;
}

bool VectorizedHashJoinIterator::CopyBatchColumns(std::pmr::vector<ColumnChunk> &source, size_t rows,
                                                  std::pmr::vector<ColumnChunk> &destination,
                                                  const std::pmr::vector<uint32_t> &selection) {
  for (ColumnChunk &target : destination) {
    ColumnChunk *input{nullptr};
    for (ColumnChunk &candidate : source) {
      if (candidate.valid() && candidate.table() == target.table() && candidate.field_index() == target.field_index()) {
        input = &candidate;
        break;
      }
    }
    if (input == nullptr || input->size() < rows) return true;

    if (selection.empty()) {
      // Both probe layouts own one batch in m_aux_memory. Keep descriptor
      // addresses stable for direct keys and hand the child an empty buffer.
      // Build columns accumulate across batches and cannot be exchanged.
      if (&destination == &m_probe_columns && target.size() == 0 && input->size() == rows &&
          input->capacity() == target.capacity() && input->source_field() == target.source_field()) {
        std::swap(target, *input);
        continue;
      }
      if (!target.append_rows_from(*input, nullptr, rows)) return true;

      m_stats.bytes_copied += input->count_non_null(0, rows) * input->width();
      continue;
    }

    const size_t start = target.size();
    if (selection.size() < rows || !target.append_rows_from(*input, selection.data(), rows)) return true;
    m_stats.bytes_copied += target.count_non_null(start, rows) * input->width();
  }
  return false;
}

bool VectorizedHashJoinIterator::EnsureBuildCapacity(size_t required_rows) {
  // An eviction request means the pool wants these bytes back: spill at this
  // safe point rather than growing further.
  if (m_evict_requested && !m_spilled) return SignalBuildOverflow();
  size_t current_capacity = m_batch_size;
  for (const ColumnChunk &chunk : m_build_columns) {
    if (chunk.valid()) {
      current_capacity = chunk.capacity();
      break;
    }
  }

  if (required_rows <= current_capacity) return false;

  // grow() holds the old buffers while allocating the new ones, so simulate that
  // transient peak: join_buffer_size must stay a real allocation boundary.
  auto growth_fits = [&](size_t new_capacity) -> bool {
    if (m_max_memory_available == 0) return true;

    size_t simulated = CurrentBuildMemoryUsage();
    if (simulated > m_max_memory_available) return false;

    for (const ColumnChunk &chunk : m_build_columns) {
      if (!chunk.valid()) continue;

      const size_t old_bytes = ColumnChunkStorageBytes(chunk, chunk.capacity());
      const size_t new_bytes = ColumnChunkStorageBytes(chunk, new_capacity);
      if (old_bytes == std::numeric_limits<size_t>::max() || new_bytes == std::numeric_limits<size_t>::max() ||
          new_bytes < old_bytes || new_bytes > m_max_memory_available - simulated) {
        return false;
      }
      // Peak while this column reallocates is simulated + new_bytes. Once the
      // replacement is installed, the old bytes are released.
      simulated += new_bytes;
      simulated -= old_bytes;
    }
    return true;
  };

  size_t new_capacity = GrowthCapacity(current_capacity, required_rows);
  // Once slots have been reserved for the resident build, grow the columns
  // directly to that size while the old buffers are still batch-sized.
  if (m_direct_key && current_capacity == m_batch_size && m_hash_slots.capacity() >= required_rows &&
      growth_fits(m_hash_slots.capacity()))
    new_capacity = m_hash_slots.capacity();
  // Spare capacity is only a performance optimization. If doubling would cross
  // the boundary, retry with exactly the rows needed by this batch.
  if (!growth_fits(new_capacity) && new_capacity != required_rows) new_capacity = required_rows;
  if (!growth_fits(new_capacity) && GrowBuildBudget()) {
    // Ask the pool (and, if needed, the other operators of this query) for more
    // before giving up on the in-memory join.
    if (!growth_fits(new_capacity) && new_capacity != required_rows) new_capacity = required_rows;
  }
  // Out of budget is no longer fatal: report it upwards so BuildHashTable()
  // can switch to the partitioned external join instead of failing.
  if (!growth_fits(new_capacity)) return SignalBuildOverflow();

  // A refused column growth is an allocation failure, not a sizing limit: the
  // spill path cannot help because the retained columns are what must grow.
  for (ColumnChunk &chunk : m_build_columns) {
    if (chunk.valid() && !chunk.grow(new_capacity)) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join auxiliary memory exhausted");
      m_build_error = true;
      return true;
    }
  }

  UpdateBuildMemoryPeak();
  if (BuildMemoryWouldExceed(0)) return SignalBuildOverflow();
  return false;
}

size_t VectorizedHashJoinIterator::CurrentBuildMemoryUsage() const { return m_build_memory.used(); }

bool VectorizedHashJoinIterator::BuildMemoryWouldExceed(size_t additional_bytes) const {
  if (m_max_memory_available == 0) return false;  // Preserve the historical unlimited sentinel.

  const size_t used = CurrentBuildMemoryUsage();
  return used > m_max_memory_available || additional_bytes > m_max_memory_available - used;
}

// Ordered external spill
// One partition round keeps a build file, a probe file and one output run open
// per partition; a recursive round holds its own fanout on top of that. Split
// the workspace over those slots so a small grant opens every file instead of
// spending it on the first few buffers.
size_t VectorizedHashJoinIterator::SpillFileBufferBytes() const {
  // A partition round keeps a build file, a probe file and an output run per
  // partition, and a round that does not fit splits the same way again up to
  // kMaxSpillDepth. Split the workspace over that worst case so a small grant
  // opens every file instead of spending it on the first few buffers.
  const size_t slots = 3 * kSpillFanout * (kMaxSpillDepth + 1) + 2 * m_initial_spill_fanout + 1;
  const size_t overhead = sizeof(SpillFile) + kAllocatorOverheadAllowance;
  const size_t per_file = m_spill_memory.limit() / slots;
  const size_t share = per_file > overhead ? per_file - overhead : 0;
  return std::clamp(share, size_t{IO_SIZE}, ResMgmt::TempFile::kDefaultBufferBytes);
}

std::unique_ptr<VectorizedHashJoinIterator::SpillFile> VectorizedHashJoinIterator::CreateSpillFile() {
  // Charge the descriptor and the IO_CACHE buffer it owns before allocating, so
  // a rejected run can never push the operator past its workspace.
  const size_t buffer_bytes = SpillFileBufferBytes();
  if (buffer_bytes == 0) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join exhausted its spill workspace");
    return nullptr;
  }

  const size_t bytes = sizeof(SpillFile) + buffer_bytes + kAllocatorOverheadAllowance;
  ResMgmt::MemoryBudget::Reservation memory;
  if (!ShannonBase::Utils::Allocation([&] { memory = m_spill_memory.reserve(nullptr, bytes, bytes); })) {
    AllocationError("Rapid hash join spill reservation metadata allocation failed");
    return nullptr;
  }
  if (!memory) {
    // A missing run is the failure signal every caller checks for;
    // unwinding an exception out of here would abort the server instead.
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join exhausted its spill workspace");
    return nullptr;
  }

  auto file = std::unique_ptr<SpillFile>(new (std::nothrow) SpillFile(thd(), std::move(memory), buffer_bytes));
  if (!file) AllocationError("Rapid hash join spill descriptor allocation failed");
  return file;
}

VectorizedHashJoinIterator::SpillFile *VectorizedHashJoinIterator::EnsureSpillFile(std::unique_ptr<SpillFile> *slot) {
  if (*slot != nullptr) return slot->get();

  *slot = CreateSpillFile();
  if (!*slot || !(*slot)->valid()) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join could not create a spill file");
    return nullptr;
  }
  return slot->get();
}

bool VectorizedHashJoinIterator::SpillFile::RewindForRead() {
  // reinit_io_cache() is the required write-to-read synchronization point.
  return file.rewind();
}

size_t VectorizedHashJoinIterator::SerializedRowBytes(const std::pmr::vector<ColumnChunk> &chunks) {
  size_t bytes{sizeof(uint32_t)};
  for (const ColumnChunk &chunk : chunks) bytes += 1 + chunk.width();
  return bytes;
}

bool VectorizedHashJoinIterator::EnsureSpillBuffer(size_t needed) {
  if (m_spill_row_buffer.size() >= needed) return false;
  return AllocateJoinAux([&] { m_spill_row_buffer.resize(needed); });
}

bool VectorizedHashJoinIterator::AppendSerializedRow(const std::pmr::vector<ColumnChunk> &chunks, size_t row_idx,
                                                     size_t *offset, bool force_null) {
  const size_t start = *offset;
  const size_t cursor = start + sizeof(uint32_t);
  if (EnsureSpillBuffer(cursor + chunks.size())) return true;
  *offset = cursor;

  for (const ColumnChunk &chunk : chunks) {
    const bool is_null = force_null || chunk.nullable_fast(row_idx);
    if (EnsureSpillBuffer(*offset + 1 + sizeof(uint32_t))) return true;

    m_spill_row_buffer[(*offset)++] = is_null ? 1 : 0;

    if (chunk.varlen_capable()) {
      if (is_null) continue;
      const uchar *payload{nullptr};
      size_t length{0};
      if (!chunk.varlen_value(row_idx, &payload, &length)) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join could not serialize a varlen spill value");
        return true;
      }

      if (length > std::numeric_limits<uint32_t>::max()) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join varlen spill value is too large");
        return true;
      }

      if (EnsureSpillBuffer(*offset + sizeof(uint32_t) + length)) return true;

      const uint32_t len32 = static_cast<uint32_t>(length);
      std::memcpy(m_spill_row_buffer.data() + *offset, &len32, sizeof(len32));
      *offset += sizeof(len32);
      if (length != 0) {
        std::memcpy(m_spill_row_buffer.data() + *offset, payload, length);
        *offset += length;
      }
      continue;
    }

    if (chunk.width() > 0) {
      if (EnsureSpillBuffer(*offset + chunk.width())) return true;
      if (is_null)
        std::memset(m_spill_row_buffer.data() + *offset, 0, chunk.width());
      else
        std::memcpy(m_spill_row_buffer.data() + *offset, chunk.data(row_idx), chunk.width());
      *offset += chunk.width();
    }
  }

  const uint32_t row_bytes = static_cast<uint32_t>(*offset - cursor);
  std::memcpy(m_spill_row_buffer.data() + start, &row_bytes, sizeof(row_bytes));
  return false;
}

bool VectorizedHashJoinIterator::BuildSpillZeroBuildRow() {
  if (AllocateJoinAux([&] {
        m_spill_zero_build.clear();
        m_spill_row_buffer.clear();
      }))
    return true;

  size_t offset{0};
  if (AppendSerializedRow(m_build_columns, 0, &offset, true)) return true;

  if (AllocateJoinAux(
          [&] { m_spill_zero_build.assign(m_spill_row_buffer.begin(), m_spill_row_buffer.begin() + offset); }))
    return true;

  return false;
}

bool VectorizedHashJoinIterator::CheckCancelled() {
  if (!thd()->killed) return false;

  thd()->send_kill_message();
  return true;
}

bool VectorizedHashJoinIterator::WriteSpillRaw(SpillFile *file, const void *data, size_t length) {
  if (CheckCancelled()) return true;

  if (file == nullptr || !file->file.valid()) return true;

  if (length == 0) return false;

  // IO_CACHE buffers the write; it also writes large payloads directly.
  ResMgmt::SpillIoScope io(thd(), file->file.fd());
  if (!io) return true;

  if (!file->file.append(data, length)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join could not write its spill file");
    return true;
  }

  file->bytes_written += length;
  // Spill traffic is reported as spill_bytes, not as chunk-to-chunk bytes_copied.
  m_spill_bytes += length;
  return false;
}

bool VectorizedHashJoinIterator::WriteSpillRow(SpillFile *file, const std::pmr::vector<ColumnChunk> &chunks,
                                               size_t row_idx) {
  // Serialize the whole row into one buffer so the spill costs one stdio call
  // per row instead of one per column: a 13-column row used to take 26 calls.
  size_t offset{0};
  if (AppendSerializedRow(chunks, row_idx, &offset)) return true;

  if (WriteSpillRaw(file, m_spill_row_buffer.data(), offset)) return true;

  ++file->records;
  ++m_spill_rows;
  RapidMonitor::rapid_counter_vectorized_hash_join_spill_row();
  return false;
}

bool VectorizedHashJoinIterator::WriteSpillProbeRecord(SpillFile *file, uint64_t ordinal, bool null_complemented,
                                                       const std::pmr::vector<ColumnChunk> &chunks, size_t row_idx) {
  if (EnsureSpillBuffer(sizeof(ordinal) + 1)) return true;

  size_t offset{0};
  std::memcpy(m_spill_row_buffer.data(), &ordinal, sizeof(ordinal));
  offset += sizeof(ordinal);

  if (null_complemented) m_spill_row_buffer[offset++] = 1;

  if (AppendSerializedRow(chunks, row_idx, &offset)) return true;

  if (null_complemented) {
    const size_t suffix = m_spill_zero_build.size();
    if (EnsureSpillBuffer(offset + suffix)) return true;

    if (suffix != 0) {
      std::memcpy(m_spill_row_buffer.data() + offset, m_spill_zero_build.data(), suffix);
      offset += suffix;
    }
  }

  if (WriteSpillRaw(file, m_spill_row_buffer.data(), offset)) return true;

  ++file->records;
  ++m_spill_rows;
  RapidMonitor::rapid_counter_vectorized_hash_join_spill_row();
  return false;
}

bool VectorizedHashJoinIterator::ReadSpillRaw(SpillFile *file, void *data, size_t length, size_t *read) {
  if (CheckCancelled()) return true;

  ResMgmt::SpillIoScope io(thd(), file->file.fd());
  if (!io) return true;

  *read = file->file.read(data, length);
  return false;
}

bool VectorizedHashJoinIterator::ReadSpillRow(SpillFile *file, std::pmr::vector<ColumnChunk> &chunks, bool *eof) {
  ut_a(eof != nullptr);
  *eof = false;
  if (CheckCancelled()) return true;

  if (file == nullptr || !file->file.valid()) {
    *eof = true;
    return false;
  }

  uint32_t row_bytes{0};
  size_t read{0};
  if (ReadSpillRaw(file, &row_bytes, sizeof(row_bytes), &read)) return true;

  if (read == 0 && file->file.at_eof()) {
    *eof = true;
    return false;
  }

  if (read != sizeof(row_bytes)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
    return true;
  }

  if (AllocateJoinAux([&] { m_spill_row_buffer.resize(std::max<size_t>(m_spill_row_buffer.size(), row_bytes)); }))
    return true;

  if (row_bytes != 0) {
    if (ReadSpillRaw(file, m_spill_row_buffer.data(), row_bytes, &read)) return true;

    if (read != row_bytes) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
      return true;
    }
  }

  size_t offset{0};
  for (ColumnChunk &chunk : chunks) {
    if (offset >= row_bytes) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a malformed spill record");
      return true;
    }

    const bool is_null = m_spill_row_buffer[offset++] != 0;
    if (chunk.varlen_capable()) {
      if (is_null) {
        if (!chunk.add_varlen(nullptr, 0, true)) {
          my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join could not rebuild a spilled row");
          return true;
        }
        continue;
      }

      if (offset + sizeof(uint32_t) > row_bytes) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a malformed spill record");
        return true;
      }

      uint32_t length{0};
      std::memcpy(&length, m_spill_row_buffer.data() + offset, sizeof(length));
      offset += sizeof(length);
      if (offset + length > row_bytes) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a malformed spill record");
        return true;
      }

      if (!chunk.add_varlen(m_spill_row_buffer.data() + offset, length, false)) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join could not rebuild a spilled row");
        return true;
      }
      offset += length;
      continue;
    }

    if (offset + chunk.width() > row_bytes) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a malformed spill record");
      return true;
    }

    if (!chunk.add(m_spill_row_buffer.data() + offset, chunk.width(), is_null)) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join could not rebuild a spilled row");
      return true;
    }
    offset += chunk.width();
  }
  return false;
}

bool VectorizedHashJoinIterator::SignalBuildOverflow() {
  m_build_capacity_exceeded = true;
  return true;
}

bool VectorizedHashJoinIterator::ReportBuildMemoryLimit() {
  ++m_stats.build_memory_limit_hits;
  m_build_error = true;
  my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
           "Rapid hash join could not fit even its smallest hash table in the join buffer; "
           "raise join_buffer_size");
  return true;
}

void VectorizedHashJoinIterator::UpdateBuildMemoryPeak() {
  m_stats.build_memory_peak_bytes = std::max(m_stats.build_memory_peak_bytes, CurrentBuildMemoryUsage());
}

bool VectorizedHashJoinIterator::EnsureHashCapacity(size_t required_slots, size_t required_keys, bool *overflowed) {
  if (required_slots <= m_hash_slots.capacity() && required_keys <= m_hash_key_arena.capacity()) return false;

  // Grow to the largest capacity that fits, not the exact requirement: exact-fit
  // growth reallocated and copied the whole table per row (O(n^2)).
  const auto grow = [](size_t current, size_t required, size_t max_fit) {
    size_t capacity = GrowthCapacity(current, required);
    if (capacity > max_fit) capacity = max_fit;  // largest that fits, power of two or not
    return capacity;
  };

  size_t new_slots = m_hash_slots.capacity();
  size_t new_keys = m_hash_key_arena.capacity();
  for (size_t step = 0;; ++step) {
    const size_t limit = m_build_memory.limit();
    const size_t used = CurrentBuildMemoryUsage();
    const size_t slot_bytes = m_hash_slots.capacity() * sizeof(HashSlot);

    new_slots = m_hash_slots.capacity();
    new_keys = m_hash_key_arena.capacity();
    const bool grow_slots = required_slots > new_slots;
    const bool grow_keys = required_keys > new_keys;

    // A reserve() allocates the replacement while the old buffer is still
    // charged, so both count against the budget right now.
    if (grow_slots && limit > used && used >= slot_bytes) {
      // Leave room for the key of the same row, or even the first key can fail.
      const size_t key_growth = grow_keys ? required_keys : 0;
      const size_t after_releasing_slots = used - slot_bytes;
      const size_t max_slots = key_growth > limit - after_releasing_slots
                                   ? 0
                                   : std::min((limit - used) / sizeof(HashSlot),
                                              (limit - after_releasing_slots - key_growth) / sizeof(HashSlot));
      new_slots = grow(new_slots, required_slots, max_slots);
    }
    if (new_slots >= required_slots) {
      // The slot buffer is replaced by now, so only the old key buffer overlaps
      // the key growth. It stays charged until reserve() installs the new one.
      const size_t used_after_slots = used - slot_bytes + new_slots * sizeof(HashSlot);
      const size_t max_keys = used_after_slots < limit ? limit - used_after_slots : 0;
      if (grow_keys) new_keys = grow(new_keys, required_keys, max_keys);
    }
    if (new_slots >= required_slots && new_keys >= required_keys) break;

    // The table does not fit the current grant. Ask the pool (and, if needed,
    // the other operators of this query) before falling back to disk: re-reading
    // the probe side from partitions costs far more than the extra bytes.
    if (step == kMaxGrowthSteps || !GrowBuildBudget()) {
      if (overflowed != nullptr) {
        *overflowed = true;
        return false;  // Let the caller use the partitioned external join.
      }
      return ReportBuildMemoryLimit();
    }
  }

  // A refused reserve leaves the table valid, so spill instead of failing.
  if (!ShannonBase::Utils::Reserve(m_hash_slots, new_slots) ||
      !ShannonBase::Utils::Reserve(m_hash_key_arena, new_keys)) {
    if (m_build_memory.last_failure() == ResMgmt::AllocationFailure::kPoolExhausted) {
      m_build_error = true;
      return AllocationError("Rapid hash join memory pool exhausted");
    }

    if (overflowed != nullptr) {
      *overflowed = true;
      return false;
    }
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid vectorized hash join could not grow hash storage");
    m_build_error = true;
    return true;
  }
  m_stats.build_memory_peak_bytes = std::max(m_stats.build_memory_peak_bytes, m_build_memory.peak());
  return false;
}

bool VectorizedHashJoinIterator::SupportsDirectBatchInput(const pack_rows::TableCollection &tables,
                                                          BatchReadable *source) const {
  if (source == nullptr || !source->SupportsBatchRead()) return false;

  for (const pack_rows::Table &table : tables.tables()) {
    for (const pack_rows::Column &column : table.columns) {
      const Field *field = column.field;
      if (Utils::Util::is_off_page(field)) continue;
      if (Utils::Util::is_string(field->type()) && field->real_type() != MYSQL_TYPE_ENUM &&
          field->real_type() != MYSQL_TYPE_SET) {
        if (!source->Dictionary(field)) return false;
      } else if (Utils::Util::normalized_length(field) != field->pack_length() &&
                 Utils::Decimal::WidthForField(field) == 0)
        return false;
    }
  }
  return true;
}

BatchReadable *VectorizedHashJoinIterator::ResolveBatchInput(unique_ptr_destroy_only<RowIterator> &input,
                                                             const pack_rows::TableCollection &tables) const {
  auto *source = dynamic_cast<BatchReadable *>(input.get());
  if (source == nullptr) source = dynamic_cast<BatchReadable *>(input->real_iterator());

  // Direct batch input needs a child that can actually serve batches for this layout.
  if (!SupportsDirectBatchInput(tables, source)) return nullptr;
  return source;
}

std::shared_ptr<Compress::Dictionary> VectorizedHashJoinIterator::Dictionary(const Field *field) const {
  if (field == nullptr) return {};

  for (const auto &entry : m_build_input_tables.tables()) {
    if (entry.table == field->table) return m_build_batch_input ? m_build_batch_input->Dictionary(field) : nullptr;
  }

  for (const auto &entry : m_probe_input_tables.tables()) {
    if (entry.table == field->table) return m_probe_batch_input ? m_probe_batch_input->Dictionary(field) : nullptr;
  }
  return {};
}

bool VectorizedHashJoinIterator::RestoreColumn(const ColumnChunk &chunk, size_t row, bool row_image) {
  Field *field = chunk.source_field();
  if (chunk.varlen_capable() && chunk.has_varlen_payloads()) {
    const uchar *payload{nullptr};
    size_t length{0};
    if (!chunk.varlen_value(row, &payload, &length) || payload == nullptr) {
      return AllocationError("Rapid hash join could not restore a varlen value");
    }

    Utils::ColumnMapGuard write_guard(field->table, Utils::ColumnMapGuard::TYPE::WRITE);
    Utils::Util::store_blob_data(field, reinterpret_cast<const char *>(payload), length);
    m_stats.bytes_copied += length;
    return false;
  }

  // Only string chunks can hold dictionary codes. Avoid walking the join
  // tree for every fixed-width value restored by a row consumer.
  const bool encoded = !row_image && Utils::Util::is_string(field->type());
  if (encoded && field != m_restore_field) {
    m_restore_dictionary = Dictionary(field);
    m_restore_field = field;
  }
  if (encoded && m_restore_dictionary) {
    if (chunk.width() != sizeof(uint32_t))
      return AllocationError("Rapid hash join dictionary decode allocation failed");

    uint32_t code;
    std::memcpy(&code, chunk.data_fast(row), sizeof(code));
    const auto decoded = DecodeDictionaryValue(*m_restore_dictionary, code, m_dictionary_decode, field->pack_length());
    if (!decoded.data()) return AllocationError("Rapid hash join could not decode its input dictionary");
    Utils::ColumnMapGuard write_guard(field->table, Utils::ColumnMapGuard::TYPE::WRITE);
    if (field->store(decoded.data(), decoded.size(), field->charset()) != TYPE_OK)
      return AllocationError("Rapid hash join could not decode its input dictionary");

    m_stats.bytes_copied += decoded.size();
  } else if (row_image) {
    if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(field) != 0) {
      if (!Utils::Decimal::StoreSlotToField(field, chunk.data_fast(row), chunk.width()))
        return AllocationError("Rapid hash join could not decode a DECIMAL value");
    } else {
      std::memcpy(field->field_ptr(), chunk.data_fast(row), chunk.width());
    }
    m_stats.bytes_copied += chunk.width();
  } else if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(field) != 0) {
    if (!Utils::Decimal::StoreSlotToField(field, chunk.data_fast(row), chunk.width()))
      return AllocationError("Rapid hash join could not decode a DECIMAL value");
    m_stats.bytes_copied += chunk.width();
  } else {
    field->pack(field->field_ptr(), chunk.data_fast(row), chunk.width());
    m_stats.bytes_copied += chunk.width();
  }
  return false;
}

int VectorizedHashJoinIterator::Read() {
  const int result = ReadImpl();
  if (result != 0) EndPSIBatchModeIfStarted();

  return result;
}

int VectorizedHashJoinIterator::ReadImpl() {
  if (m_lookahead_count != 0) {
    // Batch consumers may return a group boundary before a row consumer takes
    // over. Replay the same retained output before advancing the join cursor.
    for (const auto &entry : m_build_input_tables.tables()) entry.table->reset_null_row();
    for (const auto &entry : m_probe_input_tables.tables()) entry.table->reset_null_row();

    for (const auto &chunk : m_lookahead_chunks) {
      if (!chunk.valid()) continue;

      if (m_lookahead_start >= chunk.size()) return 1;

      Field *field = chunk.source_field();
      if (chunk.nullable_fast(m_lookahead_start)) {
        if (field->is_nullable())
          field->set_null();
        else
          field->table->set_null_row();
      } else {
        field->set_notnull();
        if (RestoreColumn(chunk, m_lookahead_start, false)) return 1;
      }
    }
    ++m_lookahead_start;
    --m_lookahead_count;
    return 0;
  }

  while (true) {
    if (m_state == State::BUILDING_HASH_TABLE) {
      if (BuildHashTable()) return 1;

      if (m_spilled) {
        // The build side did not fit. Everything is on disk now: partition the probe side the same way, join partition
        // by partition, then merge the per-partition results back into probe order.
        if (RunSpilledJoin() != 0) return 1;
      }
      m_state = State::PROBING_HASH_TABLE;
      m_curr_probe_size = 0;
      ResetProbeCursor();
    }

    if (m_state == State::END_OF_ROWS) {
      m_cardinality.Finish(thd(), "hash_join", m_stats.output_rows);
      return -1;
    }

    if (m_spilled) {
      bool have_row{false};
      if (NextMergedOutput(&have_row) != 0) return 1;
      if (!have_row) {
        m_state = State::END_OF_ROWS;
        m_cardinality.Finish(thd(), "hash_join", m_stats.output_rows);
        return -1;
      }
      return 0;
    }

    if (m_probe_cursor_row >= m_curr_probe_size) {
      if (CheckCancelled()) return 1;
      const int result = ReadProbeBatch();
      if (result != 0) {
        if (result != -1) return result;
        m_state = State::END_OF_ROWS;
        continue;
      }
    }

    OutputRow output_row;
    const int result = NextProbeOutput(&output_row);
    if (result == -1) {
      m_curr_probe_size = 0;
      continue;
    }
    if (result != 0) return result;

    if (LoadRowFromColumnChunks(m_probe_columns, output_row.probe_row_idx, m_probe_input_tables)) return 1;
    ++m_stats.output_row_materializations;

    if (output_row.is_null_complemented) {
      m_build_input->SetNullRowFlag(true);
    } else {
      // Clear before loading: this row may itself be null-complemented (TPC-H Q22).
      m_build_input->SetNullRowFlag(false);
      size_t build_row = output_row.build_row_idx;
      const auto &columns = BuildColumns(&build_row);
      if (LoadRowFromColumnChunks(columns, build_row, m_build_input_tables)) return 1;
      ++m_stats.output_row_materializations;
    }
    return 0;
  }
}

// buckets follow the rows actually indexed, and the load
// factor is whatever the build grant can pay for rather than a fixed constant.
// A wider grant buys one row per bucket; a tight one degrades to denser
// buckets instead of spilling.
size_t VectorizedHashJoinIterator::PreferredBucketBytes(size_t rows) {
  if (!rows) return 0;
  size_t buckets = kMinHashBuckets;
  const size_t wanted = std::min(CeilDivide(rows, kPreferredLoadFactor), kMaxHashBuckets);
  while (buckets < wanted) buckets <<= 1;
  return buckets * sizeof(Bucket);
}

size_t VectorizedHashJoinIterator::BucketCountFor(size_t rows) const {
  if (rows == 0) return kMinHashBuckets;

  const size_t bucket_bytes = sizeof(Bucket);
  size_t load{kPreferredLoadFactor};

  // A zero grant means unlimited: keep the cheapest table and let the caller's
  // own memory checks decide whether the build can continue.
  if (m_max_memory_available != 0) {
    const size_t fixed = SaturatingMultiply(rows, m_build_row_footprint);
    const size_t budget = fixed < m_max_memory_available ? (m_max_memory_available - fixed) / kBucketBudgetDivisor : 0;
    while (load < kMaxLoadFactor && SaturatingMultiply(CeilDivide(rows, load), bucket_bytes) > budget) load *= 2;
  }

  const size_t desired = std::min<size_t>(CeilDivide(rows, load), kMaxHashBuckets);
  size_t buckets{kMinHashBuckets};
  while (buckets < desired && buckets < kMaxHashBuckets) buckets <<= 1;
  return buckets;
}

void VectorizedHashJoinIterator::LinkSlot(Bucket *buckets, HashSlot *slots, size_t bucket_idx, size_t slot_idx,
                                          uint64_t hash, bool unique) {
  Bucket &bucket = buckets[bucket_idx];
  const uint16_t tag = BucketTag(hash);
  constexpr uint16_t kFullMask = static_cast<uint16_t>((1u << kBucketSlots) - 1);
  const uint16_t free_slots = static_cast<uint16_t>(~bucket.used_mask & kFullMask);
  if (free_slots != 0) {
    const size_t i = std::countr_zero(static_cast<unsigned>(free_slots));
    bucket.used_mask |= static_cast<uint16_t>(1u << i);
    bucket.tag[i] = tag;
    bucket.slot[i] = static_cast<uint32_t>(slot_idx + 1);
    return;
  }

  if (unique) {
    bucket.split = true;
    uint32_t &head = (hash >> 63) ? bucket.overflow_tail : bucket.overflow;
    slots[slot_idx].next = head ? head - 1 : UINT32_MAX;
    head = static_cast<uint32_t>(slot_idx + 1);
    return;
  }

  // Overflow keeps insertion order, which is the order the probe side expects.
  if (bucket.overflow == 0) {
    bucket.overflow = static_cast<uint32_t>(slot_idx + 1);
  } else {
    slots[bucket.overflow_tail - 1].next = static_cast<uint32_t>(slot_idx);
  }
  bucket.overflow_tail = static_cast<uint32_t>(slot_idx + 1);
  slots[slot_idx].next = UINT32_MAX;
}

bool VectorizedHashJoinIterator::ResetHashTable(double expected_rows) {
  decltype(m_hash_buckets)(&m_build_memory).swap(m_hash_buckets);
  decltype(m_hash_slots)(&m_build_memory).swap(m_hash_slots);
  decltype(m_hash_key_arena)(&m_build_memory).swap(m_hash_key_arena);

  const size_t rows = expected_rows > 0.0 ? static_cast<size_t>(expected_rows) : 0;
  m_hash_table_size = BucketCountFor(rows);

  // The estimate is not the only claim on the grant: buffers retained before
  // this reset still have to fit beside the buckets.
  if (m_max_memory_available != 0) {
    const size_t used = CurrentBuildMemoryUsage();
    if (used >= m_max_memory_available) return true;

    const size_t max_buckets = ((m_max_memory_available - used) / kBucketBudgetDivisor) / sizeof(Bucket);
    if (max_buckets == 0) return true;
    // A tight grant shrinks the table below the policy minimum: the overflow
    // chain keeps every row reachable, so the bucket count is not a
    // correctness limit.
    while (m_hash_table_size > max_buckets) m_hash_table_size >>= 1;
  }

  if (m_hash_table_size > std::numeric_limits<size_t>::max() / sizeof(Bucket)) return true;
  // Reserve first: a refused reserve leaves the table untouched.
  if (!ShannonBase::Utils::Reserve(m_hash_buckets, m_hash_table_size)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid vectorized hash join could not allocate hash buckets");
    return true;
  }
  m_hash_buckets.assign(m_hash_table_size, Bucket{});
  return false;
}

void VectorizedHashJoinIterator::GrowHashTableIfNeeded() {
  if (m_hash_table_size == 0 || m_hash_table_size >= kMaxHashBuckets) return;

  // Relink on measured load, never on a wider grant: rehashing whenever the
  // budget grew would pay for the same rows again and again.
  const size_t rows = m_hash_slots.size();
  if (rows <= m_hash_table_size * kMaxLoadFactor) return;

  const size_t used = CurrentBuildMemoryUsage();
  const size_t remaining = m_max_memory_available > used ? m_max_memory_available - used : 0;
  const size_t affordable = (remaining / kBucketBudgetDivisor) / sizeof(Bucket);
  size_t new_size = m_hash_table_size;
  while (new_size < rows / kPreferredLoadFactor && new_size < affordable && new_size < kMaxHashBuckets) new_size <<= 1;

  if (new_size == m_hash_table_size) return;

  // Both tables are live during the rebuild, so charge the new table, not the delta.
  const size_t extra = new_size * sizeof(Bucket);
  if (BuildMemoryWouldExceed(extra)) return;

  // Build beside the live table and commit with swap(), so a failure cannot
  // publish an empty table over reachable build rows.
  std::pmr::vector<Bucket> new_buckets(&m_build_memory);
  if (!ShannonBase::Utils::Reserve(new_buckets, new_size)) return;
  new_buckets.assign(new_size, Bucket{});
  m_hash_buckets.swap(new_buckets);
  m_hash_table_size = new_size;

  // HashSlot carries its hash, so re-linking never re-reads the key arena.
  // Slot order keeps every bucket in insertion order, as the probe side expects.
  for (size_t i = 0; i < m_hash_slots.size(); ++i) {
    m_hash_slots[i].next = UINT32_MAX;
    LinkSlot(m_hash_buckets.data(), m_hash_slots.data(), m_hash_slots[i].hash & (m_hash_table_size - 1), i,
             m_hash_slots[i].hash);
  }
  UpdateBuildMemoryPeak();
}

bool VectorizedHashJoinIterator::ResolveDirectKey() {
  m_direct_key = false;
  m_direct_key_parts_count = 0;

  if (m_join_conditions.empty()) return false;

  const auto find_chunk = [](const std::pmr::vector<ColumnChunk> &columns, Field *field) -> const ColumnChunk * {
    for (const ColumnChunk &chunk : columns) {
      if (chunk.valid() && chunk.table() == field->table && chunk.field_index() == field->field_index()) return &chunk;
    }
    return nullptr;
  };

  uint8_t total_bits{0};
  for (const HashJoinCondition &condition : m_join_conditions) {
    if (m_direct_key_parts_count >= kMaxDirectJoinKeyParts) return false;

    Item_eq_base *eq = condition.join_condition();
    if (eq == nullptr || eq->functype() != Item_func::EQ_FUNC || eq->argument_count() != 2) return false;

    Item *left = eq->arguments()[0]->real_item();
    Item *right = eq->arguments()[1]->real_item();
    if (left == nullptr || right == nullptr || left->type() != Item::FIELD_ITEM || right->type() != Item::FIELD_ITEM)
      return false;

    Field *left_field = down_cast<Item_field *>(left)->field;
    Field *right_field = down_cast<Item_field *>(right)->field;
    if (!DirectJoinKeyFieldsCompatible(left_field, right_field)) return false;

    DirectJoinKeyPart part;
    if (!BuildDirectJoinKeyPart(left_field, &part)) return false;

    const ColumnChunk *left_build = find_chunk(m_build_columns, left_field);
    const ColumnChunk *left_probe = find_chunk(m_probe_columns, left_field);
    const ColumnChunk *right_build = find_chunk(m_build_columns, right_field);
    const ColumnChunk *right_probe = find_chunk(m_probe_columns, right_field);

    if (left_build != nullptr && right_probe != nullptr && left_probe == nullptr && right_build == nullptr) {
      part.build_chunk = left_build;
      part.probe_chunk = right_probe;
    } else if (right_build != nullptr && left_probe != nullptr && right_probe == nullptr && left_build == nullptr) {
      part.build_chunk = right_build;
      part.probe_chunk = left_probe;
    } else {
      return false;
    }

    if (!DirectJoinKeyChunkCompatible(*part.build_chunk, part) ||
        !DirectJoinKeyChunkCompatible(*part.probe_chunk, part))
      return false;
    if (total_bits + part.width * 8 > 64) return false;

    total_bits += static_cast<uint8_t>(part.width * 8);
    m_direct_key_parts[m_direct_key_parts_count++] = part;
  }

  m_direct_key = m_direct_key_parts_count > 0;
  return m_direct_key;
}

// Same value as HashCanonicalDirectJoinKey() on one encoded part, without
// materializing the canonical bytes. Build, probe, Bloom filters and spill
// partitions all use this hash.
static uint64_t HashSingleDirectKey(const DirectJoinKeyPart &part, uint64_t value) {
  return MixDirectJoinKeyPart(kDirectJoinHashSeed, part.type, value);
}

// Keep the common INT path inline without pulling the decimal decoder
// into each probe loop. The caller has checked the chunk layout and row.
static inline DirectJoinKeyStatus DecodeJoinSlot(const ColumnChunk &chunk, size_t row, const DirectJoinKeyPart &part,
                                                 uint64_t *value) {
  if (part.field_type != MYSQL_TYPE_LONG) return DecodeDirectJoinKeyValueUnchecked(chunk, row, part, value);
  if (chunk.nullable_fast(row)) return DirectJoinKeyStatus::NULL_KEY;
  int32_t raw;
  std::memcpy(&raw, chunk.data_fast(row), sizeof(raw));
  *value = static_cast<uint64_t>(raw);
  return DirectJoinKeyStatus::OK;
}

uint64_t VectorizedHashJoinIterator::HashJoinKeyBuffer() const {
  const auto *data = reinterpret_cast<const uint8_t *>(m_join_key_buffer.ptr());
  const size_t length = m_join_key_buffer.length();
  return m_direct_key ? HashCanonicalDirectJoinKey(data, length) : XXH64(data, length, 0);
}

VectorizedHashJoinIterator::DirectKeyResult VectorizedHashJoinIterator::ReadDirectKey(bool build, size_t row,
                                                                                      uint64_t *key,
                                                                                      uint64_t *hash) const {
  if (m_direct_key_parts_count == 1) {
    const DirectKeyPart &part = m_direct_key_parts[0];
    const ColumnChunk *chunk = build ? part.build_chunk : part.probe_chunk;
    if (chunk == nullptr || row >= chunk->size() || !DirectJoinKeyChunkCompatible(*chunk, part))
      return DirectKeyResult::ERROR;
    uint64_t value{0};
    const DirectJoinKeyStatus status = DecodeJoinSlot(*chunk, row, part, &value);
    if (status == DirectJoinKeyStatus::ERROR) return DirectKeyResult::ERROR;
    if (status == DirectJoinKeyStatus::NULL_KEY) return DirectKeyResult::NULL_KEY;
    *key = DirectJoinKeyBits(part, value);
    *hash = HashSingleDirectKey(part, value);
    return DirectKeyResult::OK;
  }

  uint64_t mixed = kDirectJoinHashSeed;
  uint64_t packed{0};
  for (size_t i = 0; i < m_direct_key_parts_count; ++i) {
    const DirectKeyPart &part = m_direct_key_parts[i];
    uint64_t value{0};
    const DirectJoinKeyStatus status =
        DecodeDirectJoinKeyValue(build ? *part.build_chunk : *part.probe_chunk, row, part, &value);
    if (status == DirectJoinKeyStatus::ERROR) return DirectKeyResult::ERROR;
    if (status == DirectJoinKeyStatus::NULL_KEY) return DirectKeyResult::NULL_KEY;

    mixed = MixDirectJoinKeyPart(mixed, part.type, value);
    const uint64_t bits = DirectJoinKeyBits(part, value);
    packed = i == 0 ? bits : ((packed << (part.width * 8)) | bits);
  }
  *key = packed;
  *hash = mixed;
  return DirectKeyResult::OK;
}

bool DictionaryJoinKeyCache::Resolve(uint32_t code, const Compress::Dictionary &dictionary,
                                     const CHARSET_INFO *collation, size_t max_character_length, bool use_padding,
                                     uint32_t *offset, uint32_t *length) {
  if (offset == nullptr || length == nullptr || collation == nullptr || collation->coll == nullptr ||
      collation->cset == nullptr)
    return false;

  if (code == UINT32_MAX || code >= dictionary.size()) return false;

  if (m_offsets.size() <= code) {
    const size_t needed = static_cast<size_t>(code) + 1;
    if (!ShannonBase::Utils::Reserve(m_offsets, needed) || !ShannonBase::Utils::Reserve(m_lengths, needed))
      return false;

    m_offsets.resize(needed, UINT32_MAX);
    m_lengths.resize(needed, 0);
  }

  if (m_offsets[code] != UINT32_MAX) {
    *offset = m_offsets[code];
    *length = m_lengths[code];
    return true;
  }

  std::string decoded;
  const auto value = dictionary.get_decoded_view(code, decoded);
  if (value.empty() && dictionary.length_of(code) != 0) return false;

  const char *begin = value.data();
  const uint8_t *source = pointer_cast<const uint8_t *>(begin);
  const size_t character_length =
      use_padding ? max_character_length : collation->cset->numchars(collation, begin, begin + value.size());
  if (character_length > UINT32_MAX / std::max<size_t>(1, collation->mbmaxlen)) return false;

  const size_t buffer_size = collation->coll->strnxfrmlen(collation, character_length * collation->mbmaxlen);
  if (buffer_size > UINT32_MAX) return false;

  size_t actual{0};
  if (buffer_size > 0) {
    if (!ShannonBase::Utils::Reserve(m_encoded, buffer_size)) return false;

    m_encoded.resize(buffer_size);
    actual = my_strnxfrm(collation, m_encoded.data(), buffer_size, source, value.size());
    if (actual > buffer_size) return false;
  }

  const size_t arena_offset = m_arena.size();
  if (arena_offset > UINT32_MAX || actual > UINT32_MAX - arena_offset) return false;
  if (actual > 0) {
    if (!ShannonBase::Utils::Reserve(m_arena, arena_offset + actual)) return false;
    m_arena.insert(m_arena.end(), m_encoded.begin(), m_encoded.begin() + actual);
  }

  m_offsets[code] = static_cast<uint32_t>(arena_offset);
  m_lengths[code] = static_cast<uint32_t>(actual);
  m_max_length = std::max(m_max_length, actual);

  *offset = m_offsets[code];
  *length = m_lengths[code];
  return true;
}

void VectorizedHashJoinIterator::ClearBufferedKey() {
  m_buffered_key = false;
  m_buffered_key_parts_count = 0;

  for (auto &part : m_buffered_key_parts) part = BufferedJoinKeyPart{};
  for (auto &cache : m_build_string_key_caches) cache.reset();
  for (auto &cache : m_probe_string_key_caches) cache.reset();
}

bool VectorizedHashJoinIterator::ResolveBufferedKey() {
  ClearBufferedKey();
  if (m_direct_key || m_join_conditions.empty() || !m_build_batch_input || !m_probe_batch_input) return false;

  const auto find_chunk = [](const std::pmr::vector<ColumnChunk> &columns, Field *field) -> const ColumnChunk * {
    for (const ColumnChunk &chunk : columns) {
      if (chunk.valid() && chunk.table() == field->table && chunk.field_index() == field->field_index()) return &chunk;
    }
    return nullptr;
  };
  const bool pad_char_mode = (thd()->variables.sql_mode & MODE_PAD_CHAR_TO_FULL_LENGTH) != 0;

  for (const HashJoinCondition &condition : m_join_conditions) {
    if (m_buffered_key_parts_count >= kMaxBufferedJoinKeyParts) return false;

    Item_eq_base *eq = condition.join_condition();
    if (eq == nullptr || eq->functype() != Item_func::EQ_FUNC || eq->argument_count() != 2) return false;

    Item *left = eq->arguments()[0]->real_item();
    Item *right = eq->arguments()[1]->real_item();
    if (left == nullptr || right == nullptr || left->type() != Item::FIELD_ITEM || right->type() != Item::FIELD_ITEM)
      return false;

    Field *left_field = down_cast<Item_field *>(left)->field;
    Field *right_field = down_cast<Item_field *>(right)->field;
    if (left_field == nullptr || right_field == nullptr) return false;

    const ColumnChunk *left_build = find_chunk(m_build_columns, left_field);
    const ColumnChunk *left_probe = find_chunk(m_probe_columns, left_field);
    const ColumnChunk *right_build = find_chunk(m_build_columns, right_field);
    const ColumnChunk *right_probe = find_chunk(m_probe_columns, right_field);
    const bool left_is_build =
        left_build != nullptr && right_probe != nullptr && left_probe == nullptr && right_build == nullptr;
    const bool right_is_build =
        right_build != nullptr && left_probe != nullptr && right_probe == nullptr && left_build == nullptr;
    if (!left_is_build && !right_is_build) return false;

    BufferedJoinKeyPart buffered;
    DirectJoinKeyPart direct;
    if (DirectJoinKeyFieldsCompatible(left_field, right_field) && BuildDirectJoinKeyPart(left_field, &direct)) {
      direct.build_chunk = left_is_build ? left_build : right_build;
      direct.probe_chunk = left_is_build ? right_probe : left_probe;
      if (!DirectJoinKeyChunkCompatible(*direct.build_chunk, direct) ||
          !DirectJoinKeyChunkCompatible(*direct.probe_chunk, direct))
        return false;

      buffered.is_string = false;
      buffered.direct = direct;
      m_buffered_key_parts[m_buffered_key_parts_count++] = buffered;
      continue;
    }

    if (eq->compare_type() != STRING_RESULT || left_field->type() != right_field->type() ||
        left_field->type() == MYSQL_TYPE_JSON || !ShannonBase::Utils::Util::is_string(left_field->type()) ||
        ShannonBase::Utils::Util::is_off_page(left_field) || ShannonBase::Utils::Util::is_off_page(right_field))
      return false;

    DictionaryStringJoinKeyPart &part = buffered.string_part;
    part.build_chunk = left_is_build ? left_build : right_build;
    part.probe_chunk = left_is_build ? right_probe : left_probe;
    part.build_dictionary = m_build_batch_input->Dictionary(left_is_build ? left_field : right_field);
    part.probe_dictionary = m_probe_batch_input->Dictionary(left_is_build ? right_field : left_field);
    if (part.build_chunk->width() != sizeof(uint32_t) || part.probe_chunk->width() != sizeof(uint32_t) ||
        !part.build_dictionary || !part.probe_dictionary)
      return false;

    const CHARSET_INFO *collation = eq->compare_collation();
    if (collation == nullptr || collation->coll == nullptr || collation->cset == nullptr) return false;
    if (left_field->charset() == nullptr || right_field->charset() == nullptr ||
        left_field->charset()->number != collation->number || right_field->charset()->number != collation->number)
      return false;

    const size_t max_character_length = condition.max_character_length();
    if (max_character_length == 0 || max_character_length > UINT32_MAX / std::max<size_t>(1, collation->mbmaxlen))
      return false;

    const bool use_padding = collation->pad_attribute == PAD_SPACE;
    if (!use_padding && pad_char_mode &&
        (left_field->type() == MYSQL_TYPE_STRING || right_field->type() == MYSQL_TYPE_STRING))
      return false;

    part.collation = collation;
    part.max_character_length = max_character_length;
    part.use_padding = use_padding;
    buffered.is_string = true;
    if (!m_build_string_key_caches[m_buffered_key_parts_count] ||
        !m_probe_string_key_caches[m_buffered_key_parts_count]) {
      m_build_string_key_caches[m_buffered_key_parts_count] = std::make_unique<DictionaryJoinKeyCache>(&m_aux_memory);
      m_probe_string_key_caches[m_buffered_key_parts_count] = std::make_unique<DictionaryJoinKeyCache>(&m_aux_memory);
    }
    m_buffered_key_parts[m_buffered_key_parts_count++] = std::move(buffered);
  }

  m_buffered_key = m_buffered_key_parts_count > 0;
  return m_buffered_key;
}

VectorizedHashJoinIterator::JoinKeyResult VectorizedHashJoinIterator::BuildBufferedKey(
    bool build, const std::pmr::vector<ColumnChunk> &columns, size_t row_idx) {
  if (!m_buffered_key || m_buffered_key_parts_count == 0) return JoinKeyResult::ERROR;
  if (!((build && &columns == &m_build_columns) || (!build && &columns == &m_probe_columns)))
    return JoinKeyResult::ERROR;

  m_join_key_buffer.length(0);

  for (size_t i = 0; i < m_buffered_key_parts_count; ++i) {
    const BufferedJoinKeyPart &buffered = m_buffered_key_parts[i];
    if (!buffered.is_string) {
      const DirectJoinKeyPart &part = buffered.direct;
      const ColumnChunk *chunk = build ? part.build_chunk : part.probe_chunk;
      if (chunk == nullptr || !chunk->valid() || row_idx >= chunk->size()) return JoinKeyResult::ERROR;

      uint64_t value{0};
      const DirectJoinKeyStatus status = DecodeDirectJoinKeyValue(*chunk, row_idx, part, &value);
      if (status == DirectJoinKeyStatus::ERROR) return JoinKeyResult::ERROR;
      if (status == DirectJoinKeyStatus::NULL_KEY) return JoinKeyResult::NULL_KEY;

      uint8_t canonical[kDirectJoinKeyCanonicalBytes];
      const size_t length = EncodeDirectJoinKeyCanonical(part, value, canonical);
      if (m_join_key_buffer.append(pointer_cast<const char *>(canonical), length)) return JoinKeyResult::ERROR;
      continue;
    }

    const DictionaryStringJoinKeyPart &part = buffered.string_part;
    const ColumnChunk *chunk = build ? part.build_chunk : part.probe_chunk;
    DictionaryJoinKeyCache *cache_ptr = build ? m_build_string_key_caches[i].get() : m_probe_string_key_caches[i].get();
    const auto &dictionary = build ? part.build_dictionary : part.probe_dictionary;
    if (chunk == nullptr || !chunk->valid() || row_idx >= chunk->size() || chunk->width() != sizeof(uint32_t) ||
        !dictionary || cache_ptr == nullptr)
      return JoinKeyResult::ERROR;

    if (chunk->nullable_fast(row_idx)) return JoinKeyResult::NULL_KEY;

    uint32_t code{0};
    std::memcpy(&code, chunk->data_fast(row_idx), sizeof(code));
    uint32_t offset{0}, length{0};
    if (!cache_ptr->Resolve(code, *dictionary, part.collation, part.max_character_length, part.use_padding, &offset,
                            &length))
      return JoinKeyResult::ERROR;

    DictionaryJoinKeyCache &cache = *cache_ptr;

    if (m_join_key_buffer.append(pointer_cast<const char *>(&length), sizeof(length))) return JoinKeyResult::ERROR;
    if (length != 0 &&
        m_join_key_buffer.append(pointer_cast<const char *>(cache.bytes(offset)), length, static_cast<size_t>(0)))
      return JoinKeyResult::ERROR;
  }

  ++m_stats.buffered_join_key_rows;
  return JoinKeyResult::OK;
}

bool VectorizedHashJoinIterator::BufferedKeyEquals(const HashSlot &slot, const void *key, size_t length) const {
  const uchar *data = m_hash_key_arena.data() + slot.key_offset;
  uint32_t stored_length;
  std::memcpy(&stored_length, data, sizeof(stored_length));
  return stored_length == length && (!length || std::memcmp(data + sizeof(stored_length), key, length) == 0);
}

// Indexes one resident build row; *overflowed means "does not fit", not an error.
bool VectorizedHashJoinIterator::IndexBuildRow(size_t row_idx, bool *overflowed, uint64_t *out_hash) {
  if (overflowed != nullptr) *overflowed = false;

  if (m_direct_key) {
    uint64_t key_value{0}, hash{0};
    const DirectKeyResult direct = ReadDirectKey(/*build=*/true, row_idx, &key_value, &hash);
    if (direct == DirectKeyResult::ERROR) return true;
    if (direct == DirectKeyResult::NULL_KEY) return false;
    if (out_hash != nullptr) *out_hash = hash;
    if (EnsureHashCapacity(m_hash_slots.size() + 1, m_hash_key_arena.size(), overflowed)) return true;
    if (overflowed != nullptr && *overflowed) return false;

    GrowHashTableIfNeeded();
    const size_t bucket_idx = hash & (m_hash_table_size - 1);
    const size_t slot_idx = m_hash_slots.size();
    if (slot_idx >= UINT32_MAX || row_idx > UINT32_MAX) {
      if (overflowed != nullptr) {
        *overflowed = true;
        return false;
      }
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid vectorized hash join exceeded its row limit");
      return true;
    }

    m_hash_slots.push_back({hash, key_value, static_cast<uint32_t>(row_idx)});
    LinkSlot(m_hash_buckets.data(), m_hash_slots.data(), bucket_idx, slot_idx, hash);
    ++m_stats.direct_join_key_rows;
    return false;
  }

  const JoinKeyResult key_result = BuildJoinKey(m_build_columns, row_idx, m_build_input_tables);
  if (key_result == JoinKeyResult::ERROR) return true;
  if (key_result == JoinKeyResult::NULL_KEY) return false;  // never matches

  const uint64_t hash = HashJoinKeyBuffer();
  if (out_hash != nullptr) *out_hash = hash;

  const size_t key_offset = m_hash_key_arena.size();
  const size_t key_length = m_join_key_buffer.length();
  if (key_length > UINT32_MAX || key_offset > SIZE_MAX - sizeof(uint32_t) ||
      key_length > SIZE_MAX - key_offset - sizeof(uint32_t))
    return ReportBuildMemoryLimit();
  const size_t end = key_offset + sizeof(uint32_t) + key_length;

  // Debug-only baseline for paired spill measurements of the former check.
  DBUG_EXECUTE_IF("rapid_hash_join_legacy_capacity_check", {
    const size_t slot_bytes = (m_hash_slots.size() + 1) * sizeof(HashSlot);
    if (overflowed != nullptr && (BuildMemoryWouldExceed(slot_bytes) || BuildMemoryWouldExceed(end))) {
      *overflowed = true;
      return false;
    }
  });

  if (EnsureHashCapacity(m_hash_slots.size() + 1, end, overflowed)) return true;
  if (overflowed != nullptr && *overflowed) return false;

  // Reserve essential row/key storage before considering optional rehashing.
  // Rehash retains insertion order and cannot change the exact join result.
  GrowHashTableIfNeeded();
  const size_t bucket_idx = hash & (m_hash_table_size - 1);

  const auto length = static_cast<uint32_t>(key_length);
  const auto *prefix = pointer_cast<const uchar *>(&length);
  m_hash_key_arena.insert(m_hash_key_arena.end(), prefix, prefix + sizeof(length));
  if (key_length != 0) {
    const auto *begin = pointer_cast<const uchar *>(m_join_key_buffer.ptr());
    m_hash_key_arena.insert(m_hash_key_arena.end(), begin, begin + key_length);
  }

  const size_t slot_idx = m_hash_slots.size();
  // Inline slots and the overflow chain are addressed by 32-bit indices.
  if (slot_idx >= UINT32_MAX || row_idx > UINT32_MAX) {
    if (overflowed != nullptr) {
      *overflowed = true;
      return false;
    }
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid vectorized hash join exceeded its row limit");
    return true;
  }

  m_hash_slots.push_back({hash, key_offset, static_cast<uint32_t>(row_idx)});
  m_stats.key_bytes += key_length;
  LinkSlot(m_hash_buckets.data(), m_hash_slots.data(), bucket_idx, slot_idx, hash);
  return false;
}

namespace {
struct ParallelKeyPart {
  bool is_string{false};
  DirectJoinKeyPart direct;
  size_t column{0};
  size_t buffered_index{0};
};

// Fixed columns already contain the canonical input for every key part.
// A unique build can revisit them during count and scatter without retaining
// a LocalRow for every input row. Both passes must skip exactly the same NULLs.
template <class Visit>
bool VisitFixedKeys(const LocalBatch &batch, const std::pmr::vector<ParallelKeyPart> &key_parts, Visit visit) {
  if (batch.columns.empty()) return true;
  const size_t count = batch.columns.front().size();
  for (size_t row = 0; row < count; ++row) {
    uint64_t hash = kDirectJoinHashSeed, packed = 0;
    bool null = false;
    for (size_t k = 0; k < key_parts.size(); ++k) {
      const auto &spec = key_parts[k];
      const auto &chunk = batch.columns[spec.column];
      if (row >= chunk.size()) return false;
      uint64_t value{0};
      const auto status = DecodeJoinSlot(chunk, row, spec.direct, &value);
      if (status == DirectJoinKeyStatus::ERROR) return false;
      if (status == DirectJoinKeyStatus::NULL_KEY) {
        null = true;
        break;
      }
      const uint64_t bits = DirectJoinKeyBits(spec.direct, value);
      packed = k == 0 ? bits : (packed << (spec.direct.width * 8)) | bits;
      hash = MixDirectJoinKeyPart(hash, spec.direct.type, value);
    }
    if (null) continue;

    visit(row, hash, packed);
  }
  return true;
}

struct LocalBuild {
  explicit LocalBuild(BatchMemory *memory) : batches(memory) {}

  std::pmr::list<LocalBatch> batches;
  size_t input_rows{0};
};

struct RowRef {
  const LocalRow *row;
  const LocalBatch *batch;
};
}  // namespace

// Minimum staging cost. Duplicate keys can additionally require RowRefs
// to restore build order, and variable payloads may need a second copy.
size_t VectorizedHashJoinIterator::ParallelRowOverhead(bool direct_key, bool unique_build) {
  if (direct_key && unique_build) return 0;
  return sizeof(LocalRow) + (direct_key ? sizeof(ParallelBuildState::Location) : sizeof(RowRef));
}

namespace {
struct ParallelBuildContext {
  LocalBuild *local{nullptr};
  BatchMemory *batches_memory{nullptr};
  std::pmr::string *key{nullptr};
  std::atomic<bool> *retry{nullptr};
  const std::atomic<bool> *cancelled{nullptr};
  const std::pmr::vector<ParallelKeyPart> *key_parts{nullptr};
  bool direct_key{false};
  bool fixed_direct{false};
  bool scatter_slots{false};
  size_t row_bytes{0};
  size_t stored_key_bytes{0};
  bool local_retry{false};
};
}  // namespace

bool VectorizedHashJoinIterator::ProcessParallelBuildBatch(void *context, const DataChunk &batch) {
  auto &ctx = *static_cast<ParallelBuildContext *>(context);
  LocalBuild &local = *ctx.local;
  BatchMemory &batches_memory = *ctx.batches_memory;
  std::pmr::string &key = *ctx.key;
  std::atomic<bool> &retry = *ctx.retry;
  const std::atomic<bool> &cancelled = *ctx.cancelled;
  const auto &key_parts = *ctx.key_parts;
  const bool direct_key = ctx.direct_key;
  const size_t row_bytes = ctx.row_bytes;
  const size_t stored_key_bytes = ctx.stored_key_bytes;
  const auto request_retry = [&] {
    ctx.local_retry = true;
    return true;
  };
  const auto &chunks = batch.columns;
  const size_t rows = batch.rows;
  const auto &selection = batch.selection;
  const auto &ordinals = batch.ordinals;

  if (cancelled.load(std::memory_order_acquire)) return false;
  if (retry.load(std::memory_order_relaxed)) return request_retry();

  const size_t count = selection.empty() ? rows : selection.size();
  local.input_rows += count;
  const bool single_direct = direct_key && key_parts.size() == 1;
  const bool fixed_direct = ctx.fixed_direct;
  if (chunks.size() != m_build_columns.size() || count > UINT32_MAX ||
      (ctx.scatter_slots && count > ParallelBuildState::kBatchRows))
    return request_retry();
  // Include an alignment allowance for each column's bitmap descriptor.
  const size_t column_bytes =
      fixed_direct ? count * (row_bytes - chunks.size()) + chunks.size() * (sizeof(ColumnChunk) + sizeof(bit_array_t) +
                                                                            alignof(bit_array_t) + CeilDivide(count, 8))
                   : 0;
  if (!ShannonBase::Utils::Allocation([&] {
        local.batches.emplace_back(&batches_memory, column_bytes);
        auto &fresh = local.batches.back();
        if (!ctx.scatter_slots) fresh.rows.reserve(count);
        if (!direct_key) fresh.key_lengths.reserve(count);
        if (fixed_direct)
          fresh.columns.reserve(chunks.size());
        else
          fresh.bytes.reserve(count * (row_bytes + stored_key_bytes));
      })) {
    return request_retry();
  }

  auto &local_batch = local.batches.back();
  if (fixed_direct) {
    for (const auto &spec : key_parts) {
      const auto &chunk = chunks[spec.column];
      if (!chunk.valid() || chunk.width() != spec.direct.width) return request_retry();
    }
    // Retain each column with its validity bitmap. Dense inputs
    // need two copies per column, independent of the number of rows.
    if (!count) return false;

    const size_t mask_bytes = CeilDivide(count, 8);
    for (size_t col = 0; col < chunks.size(); ++col) {
      const auto &chunk = chunks[col];
      if (!chunk.valid() || col >= m_build_columns.size() || chunk.width() != m_build_columns[col].width() ||
          m_build_columns[col].varlen_capable())
        return request_retry();
      const size_t width = chunk.width();
      auto &column =
          local_batch.columns.emplace_back(m_build_columns[col].source_field(), count, width, &local_batch.storage);
      if (!column.valid() || chunk.varlen_capable()) return request_retry();
      column.set_holds_native_slots(chunk.holds_native_slots());
      auto *out = column.mutable_null_mask_data();
      auto *values = column.mutable_data_base();
      if (selection.empty()) {
        if (chunk.size() < count) return request_retry();
        std::memcpy(out, chunk.null_mask_data(), mask_bytes);
        std::memcpy(values, chunk.data_fast(0), count * width);
      } else {
        for (size_t pos = 0; pos < count; ++pos) {
          const size_t row = selection[pos];
          if (row >= chunk.size()) return request_retry();
          if (chunk.nullable_fast(row))
            out[pos >> 3] |= static_cast<uchar>(1u << (pos & 7));
          else
            std::memcpy(values + pos * width, chunk.data_fast(row), width);
        }
      }
      column.resize(count);
    }
    if (ctx.scatter_slots) return false;
    return !VisitFixedKeys(local_batch, key_parts, [&](size_t pos, uint64_t hash, uint64_t packed) {
      const size_t row = selection.empty() ? pos : selection[pos];
      local_batch.rows.push_back({ordinals[row], hash, pos, static_cast<size_t>(packed)});
    }) && request_retry();
  }

  for (size_t pos = 0; pos < count; ++pos) {
    if (cancelled.load(std::memory_order_relaxed)) return false;

    const size_t row = selection.empty() ? pos : selection[pos];
    bool null{false};
    uint64_t packed{0};
    key.clear();
    uint64_t single_direct_hash{0};
    if (single_direct) {
      const ParallelKeyPart &spec = key_parts[0];
      uint64_t value{0};
      const DirectJoinKeyStatus status = DecodeDirectJoinKeyValue(chunks[spec.column], row, spec.direct, &value);
      if (status == DirectJoinKeyStatus::ERROR) return request_retry();
      if (status == DirectJoinKeyStatus::NULL_KEY) continue;
      packed = DirectJoinKeyBits(spec.direct, value);
      single_direct_hash = HashSingleDirectKey(spec.direct, value);
    } else {
      for (size_t k = 0; k < key_parts.size(); ++k) {
        const ParallelKeyPart &spec = key_parts[k];
        const auto &chunk = chunks[spec.column];
        if (!spec.is_string) {
          uint64_t value{0};
          const DirectJoinKeyStatus status = DecodeDirectJoinKeyValue(chunk, row, spec.direct, &value);
          if (status == DirectJoinKeyStatus::ERROR) {
            return request_retry();
          }
          if (status == DirectJoinKeyStatus::NULL_KEY) {
            null = true;
            break;
          }
          if (direct_key) {
            const uint64_t bits = DirectJoinKeyBits(spec.direct, value);
            packed = k == 0 ? bits : ((packed << (spec.direct.width * 8)) | bits);
          }
          uint8_t canonical[kDirectJoinKeyCanonicalBytes];
          const size_t length = EncodeDirectJoinKeyCanonical(spec.direct, value, canonical);
          key.append(reinterpret_cast<const char *>(canonical), length);
          continue;
        }

        if (chunk.width() != sizeof(uint32_t)) {
          return request_retry();
        }
        if (chunk.nullable_fast(row)) {
          null = true;
          break;
        }
        uint32_t code{0};
        std::memcpy(&code, chunk.data_fast(row), sizeof(code));
        uint32_t offset{0}, length{0};
        const DictionaryJoinKeyCache *cache = m_build_string_key_caches[spec.buffered_index].get();
        if (cache == nullptr || !cache->Lookup(code, &offset, &length)) {
          return request_retry();
        }
        key.append(reinterpret_cast<const char *>(&length), sizeof(length));
        if (length != 0) key.append(reinterpret_cast<const char *>(cache->bytes(offset)), length);
      }
    }

    if (null) continue;  // Ordinary equality cannot match a NULL key.
    if (key.size() > std::numeric_limits<uint32_t>::max()) {
      return request_retry();
    }

    const uint64_t hash =
        single_direct
            ? single_direct_hash
            : (direct_key ? HashCanonicalDirectJoinKey(reinterpret_cast<const uint8_t *>(key.data()), key.size())
                          : XXH64(key.data(), key.size(), 0));
    bool malformed{false};
    if (!ShannonBase::Utils::Allocation([&] {
          const size_t start = local_batch.bytes.size();
          for (const auto &chunk : chunks) {
            const bool is_null = chunk.nullable_fast(row);
            if (chunk.varlen_capable()) {
              local_batch.bytes.push_back(is_null ? 1 : 0);
              if (is_null) continue;
              const uchar *payload{nullptr};
              size_t length{0};
              if (!chunk.varlen_value(row, &payload, &length) || length > std::numeric_limits<uint32_t>::max()) {
                malformed = true;
                return;
              }

              const uint32_t len32 = static_cast<uint32_t>(length);
              const auto *len_ptr = reinterpret_cast<const uchar *>(&len32);
              local_batch.bytes.insert(local_batch.bytes.end(), len_ptr, len_ptr + sizeof(len32));
              if (length != 0) local_batch.bytes.insert(local_batch.bytes.end(), payload, payload + length);
              continue;
            }

            local_batch.bytes.push_back(is_null ? 1 : 0);
            if (chunk.width() > 0) {
              if (is_null)
                local_batch.bytes.insert(local_batch.bytes.end(), chunk.width(), 0);
              else
                local_batch.bytes.insert(local_batch.bytes.end(), chunk.data_fast(row),
                                         chunk.data_fast(row) + chunk.width());
            }
          }

          if (!direct_key) local_batch.bytes.insert(local_batch.bytes.end(), key.begin(), key.end());
          local_batch.rows.push_back({ordinals[row], hash, start, static_cast<size_t>(packed)});
          if (!direct_key) local_batch.key_lengths.push_back(static_cast<uint32_t>(key.size()));
        })) {
      return request_retry();
    }

    if (malformed) {
      return request_retry();
    }
  }
  return false;
}

namespace {
struct FinalizeContext {
  void *candidate{nullptr};
  std::pmr::vector<RowRef> *refs{nullptr};
  void *buckets{nullptr};
  void *slots{nullptr};
  std::pmr::vector<uchar> *keys{nullptr};
  std::atomic<size_t> *next_partition{nullptr};
  size_t partitions{0};
  size_t bucket_count{0};
  bool scatter_slots{false};
  bool fixed_layout{false};
  bool chained{false};
  bool fail_finalize{false};
  bool direct_key{false};
};
}  // namespace

const char *VectorizedHashJoinIterator::FinalizePhase(THD *, void *context, size_t worker,
                                                      const std::atomic<bool> &cancelled) {
  auto &ctx = *static_cast<FinalizeContext *>(context);
  auto &candidate = *static_cast<ParallelBuildState *>(ctx.candidate);
  auto &refs = *ctx.refs;
  auto &buckets = *static_cast<std::pmr::vector<Bucket> *>(ctx.buckets);
  auto &slots = *static_cast<std::pmr::vector<HashSlot> *>(ctx.slots);
  auto &keys = *ctx.keys;
  auto &next_partition = *ctx.next_partition;
  const size_t partitions = ctx.partitions;
  const size_t bucket_count = ctx.bucket_count;
  const bool scatter_slots = ctx.scatter_slots;
  const bool fixed_layout = ctx.fixed_layout;
  const bool fail_finalize = ctx.fail_finalize;
  const bool direct_key = ctx.direct_key;
  RAPID_COUNT(query_parallel_join_finalize_workers_total, 1);
  if (fail_finalize && worker == 0) return "Rapid injected parallel join finalize failure";

  for (;;) {
    if (cancelled.load(std::memory_order_acquire)) return nullptr;

    const size_t p = next_partition.fetch_add(1, std::memory_order_relaxed);
    if (p >= partitions) return nullptr;

    auto &part = candidate.partitions[p];
    // A pure antijoin observes only existence. No build row is returned
    // and no residual expression can observe the order of equal keys.
    if (!scatter_slots && (m_join_type != JoinType::ANTI || m_extra_condition)) {
      auto first = refs.begin() + part.begin;
      std::sort(first, first + part.count,
                [](const RowRef &a, const RowRef &b) { return a.row->ordinal < b.row->ordinal; });
    }

    if (fixed_layout) {
      const size_t count = part.count;
      // Direct keys store the packed key bits in key_offset, with no key bytes.
      for (size_t i = part.begin; i < part.begin + count; ++i) {
        if (((i - part.begin) & kCancellationCheckMask) == 0 && cancelled.load(std::memory_order_relaxed))
          return nullptr;
        if (!scatter_slots) {
          const auto &ref = refs[i];
          candidate.locations[i] = {ref.batch->index, static_cast<uint32_t>(ref.row->offset)};
          slots[i] = {ref.row->hash, ref.row->key_offset, static_cast<uint32_t>(i)};
        }
        const uint64_t hash = slots[i].hash;
        const size_t index = hash & (bucket_count - 1);
        if (ctx.chained) {
          // Zero tags never match. Use every inline slot as a separate
          // one-based chain head, mixing bits independent of the bucket index.
          auto &bucket = buckets[index];
          bucket.chained = true;
          auto &head = bucket.slot[Bucket::Chain(hash)];
          slots[i].next = head ? head - 1 : UINT32_MAX;
          head = static_cast<uint32_t>(i + 1);
        } else {
          LinkSlot(buckets.data(), slots.data(), index, i, hash, scatter_slots);
        }
      }
      continue;
    }

    for (size_t i = part.begin; i < part.begin + part.count; ++i) {
      if (cancelled.load(std::memory_order_relaxed)) return nullptr;

      const auto &ref = refs[i];
      const uchar *data = ref.batch->bytes.data() + ref.row->offset;
      for (auto &column : part.columns) {
        const bool null = *data++ != 0;
        // Exact capacity was allocated by the coordinator. Appending
        // cannot grow or touch its PMR resource on a worker thread.
        if (column.varlen_capable()) {
          if (null) {
            if (!column.add_varlen(nullptr, 0, true)) return "Rapid parallel join finalize column failed";
            continue;
          }

          uint32_t length{0};
          std::memcpy(&length, data, sizeof(length));
          data += sizeof(length);

          if (!column.add_varlen(data, length, false)) return "Rapid parallel join finalize column failed";

          data += length;
          continue;
        }
        if (!column.add(data, column.width(), null)) return "Rapid parallel join finalize column failed";
        data += column.width();
      }

      if (!direct_key) {
        const uint32_t length = ref.batch->key_lengths[static_cast<size_t>(ref.row - ref.batch->rows.data())];
        auto *target = keys.data() + ref.row->key_offset;
        std::memcpy(target, &length, sizeof(length));
        if (length) std::memcpy(target + sizeof(length), data, length);
      }
      slots[i] = {ref.row->hash, ref.row->key_offset, static_cast<uint32_t>(i)};
      LinkSlot(buckets.data(), slots.data(), ref.row->hash & (bucket_count - 1), i, ref.row->hash);
    }
  }
}

namespace {
struct BuildScanContext {
  Parallel::ParallelSource *source{nullptr};
  std::pmr::vector<std::optional<LocalBuild>> *locals{nullptr};
  BatchMemory *batches_memory{nullptr};
  std::pmr::vector<ParallelKeyPart> *key_parts{nullptr};
  std::atomic<bool> *retry{nullptr};
  bool direct_key{false};
  bool fixed_direct{false};
  bool scatter_slots{false};
  bool fail_build{false};
  bool skew_build{false};
  size_t scratch_bytes{0};
  size_t key_bytes{0};
  size_t row_bytes{0};
  size_t stored_key_bytes{0};
};
}  // namespace

const char *VectorizedHashJoinIterator::BuildScanPhase(THD *thd, void *context, size_t worker,
                                                       const std::atomic<bool> &cancelled) {
  auto &ctx = *static_cast<BuildScanContext *>(context);
  RAPID_COUNT(query_parallel_join_build_workers_total, 1);
  if (ctx.fail_build && worker == 0) return "Rapid injected parallel join build failure";

  if (ctx.skew_build && worker != 0) return nullptr;
  auto &local = *(*ctx.locals)[worker];
  ResMgmt::BoundedMemoryResource scratch(ctx.scratch_bytes);

  std::pmr::string key(&scratch);
  if (!ShannonBase::Utils::Reserve(key, ctx.key_bytes)) {
    ctx.retry->store(true, std::memory_order_relaxed);
    return nullptr;
  }
  ParallelBuildContext batch_context;
  batch_context.local = &local;
  batch_context.batches_memory = ctx.batches_memory;
  batch_context.key = &key;
  batch_context.retry = ctx.retry;
  batch_context.cancelled = &cancelled;
  batch_context.key_parts = ctx.key_parts;
  batch_context.direct_key = ctx.direct_key;
  batch_context.fixed_direct = ctx.fixed_direct;
  batch_context.scatter_slots = ctx.scatter_slots;
  batch_context.row_bytes = ctx.row_bytes;
  batch_context.stored_key_bytes = ctx.stored_key_bytes;
  const Parallel::ParallelResult scan = ctx.source->Execute(
      thd, &scratch, cancelled,
      [this, &batch_context](const DataChunk &batch) { return ProcessParallelBuildBatch(&batch_context, batch); });

  if (cancelled.load(std::memory_order_acquire)) return nullptr;
  if (batch_context.local_retry || scan == Parallel::ParallelResult::kSerialRetry) {
    ctx.retry->store(true, std::memory_order_relaxed);
    return nullptr;
  }
  return scan == Parallel::ParallelResult::kError ? "Rapid parallel join build scan failed" : nullptr;
}

namespace {
struct CountContext {
  const std::pmr::vector<ParallelKeyPart> *retained_keys{nullptr};
  std::pmr::vector<std::optional<LocalBuild>> *locals{nullptr};
  void *candidate{nullptr};
  std::pmr::vector<size_t> *next{nullptr};
  std::pmr::vector<size_t> *payload{nullptr};
  std::pmr::vector<size_t> *key_offsets{nullptr};
  size_t partitions{0};
  size_t varlen{0};
  bool direct_key{false};
};
}  // namespace

const char *VectorizedHashJoinIterator::CountPhase(THD *, void *context, size_t worker,
                                                   const std::atomic<bool> &cancelled) {
  auto &ctx = *static_cast<CountContext *>(context);
  auto &locals = *ctx.locals;
  auto &candidate = *static_cast<ParallelBuildState *>(ctx.candidate);
  auto &next = *ctx.next;
  auto &payload = *ctx.payload;
  auto &key_offsets = *ctx.key_offsets;
  const size_t partitions = ctx.partitions;
  const size_t varlen = ctx.varlen;
  const bool direct_key = ctx.direct_key;
  size_t key_size{0};
  for (const auto &batch : locals[worker]->batches) {
    if (cancelled.load(std::memory_order_relaxed)) return nullptr;
    if (ctx.retained_keys) {
      if (!VisitFixedKeys(batch, *ctx.retained_keys, [&](size_t, uint64_t hash, uint64_t) {
            ++next[worker * partitions + candidate.PartitionFor(hash)];
          }))
        return "Rapid parallel count failed to decode a retained key";
      continue;
    }
    for (const auto &row : batch.rows) {
      const size_t cell = worker * partitions + candidate.PartitionFor(row.hash);
      ++next[cell];
      key_size +=
          (direct_key ? 0 : sizeof(uint32_t) + batch.key_lengths[static_cast<size_t>(&row - batch.rows.data())]);
      if (!varlen) continue;

      const uchar *data = batch.bytes.data() + row.offset;
      size_t col = cell * varlen;
      for (const auto &column : m_build_columns) {
        const bool null = *data++ != 0;
        if (!column.varlen_capable()) {
          data += column.width();
          continue;
        }
        if (!null) {
          uint32_t length;
          std::memcpy(&length, data, sizeof(length));
          payload[col] += length;
          data += sizeof(length) + length;
        }
        ++col;
      }
    }
  }
  key_offsets[worker] = key_size;
  return nullptr;
}

namespace {
struct ScatterContext {
  const std::pmr::vector<ParallelKeyPart> *retained_keys{nullptr};
  std::pmr::vector<std::optional<LocalBuild>> *locals{nullptr};
  void *candidate{nullptr};
  std::pmr::vector<size_t> *key_offsets{nullptr};
  std::pmr::vector<size_t> *next{nullptr};
  std::pmr::vector<RowRef> *refs{nullptr};
  void *unique_slots{nullptr};
  size_t partitions{0};
  bool direct_key{false};
};
}  // namespace

const char *VectorizedHashJoinIterator::ScatterPhase(THD *, void *context, size_t worker,
                                                     const std::atomic<bool> &cancelled) {
  auto &ctx = *static_cast<ScatterContext *>(context);
  auto &locals = *ctx.locals;
  auto &candidate = *static_cast<ParallelBuildState *>(ctx.candidate);
  auto &key_offsets = *ctx.key_offsets;
  auto &next = *ctx.next;
  auto &refs = *ctx.refs;
  HashSlot *unique_slots = static_cast<HashSlot *>(ctx.unique_slots);
  const size_t partitions = ctx.partitions;
  const bool direct_key = ctx.direct_key;
  size_t offset = key_offsets[worker];
  for (auto &batch : locals[worker]->batches) {
    if (cancelled.load(std::memory_order_relaxed)) return nullptr;
    if (ctx.retained_keys) {
      if (!VisitFixedKeys(batch, *ctx.retained_keys, [&](size_t row, uint64_t hash, uint64_t packed) {
            const size_t i = next[worker * partitions + candidate.PartitionFor(hash)]++;
            unique_slots[i] = {hash, packed, ParallelBuildState::PackedLocation(batch.index, row)};
          }))
        return "Rapid parallel scatter failed to decode a retained key";
      continue;
    }
    for (auto &row : batch.rows) {
      if (!direct_key) row.key_offset = offset;
      offset += (direct_key ? 0 : sizeof(uint32_t) + batch.key_lengths[static_cast<size_t>(&row - batch.rows.data())]);
      const size_t cell = worker * partitions + candidate.PartitionFor(row.hash);
      const size_t i = next[cell]++;
      refs[i] = {&row, &batch};
    }
  }
  return nullptr;
}

int VectorizedHashJoinIterator::BuildParallelHashTable() {
  const auto isolation = ResMgmt::work_governor().mode();
  const auto decline = [&](const char *reason) -> int {
    if (thd()->opt_trace.is_started()) {
      Opt_trace_object trace(&thd()->opt_trace);
      trace.add_alnum("decision", "rapid_parallel_join_build")
          .add_alnum("outcome", "declined")
          .add_alnum("reason", reason)
          .add("grant", static_cast<ulonglong>(m_memory_reservation.bytes()))
          .add("build_limit", static_cast<ulonglong>(m_build_memory.limit()))
          .add("build_used", static_cast<ulonglong>(m_build_memory.used()))
          .add("aux_limit", static_cast<ulonglong>(m_aux_memory.limit()))
          .add("aux_used", static_cast<ulonglong>(m_aux_memory.used()));
    }
    return -1;
  };
  if (Parallel::MaxThreads(thd()) <= 1) return decline("max_threads_le_1");
  if (!m_build_batch_input) return decline("no_batch_build_input");
  if (m_build_row_image) return decline("row_image");
  if (m_evict_requested) return decline("eviction_requested");
  if (m_join_conditions.empty()) return decline("no_join_conditions");
  if (!Parallel::WorkersAllowed(isolation)) return decline("workers_not_allowed");

  // -1 lets the serial path rebuild; after publication the same refusal is fatal.
  const auto allocation_failure = [&]() -> int {
    if (!m_parallel_build && (m_build_memory.last_failure() == ResMgmt::AllocationFailure::kBudgetExhausted ||
                              m_aux_memory.last_failure() == ResMgmt::AllocationFailure::kBudgetExhausted)) {
      RAPID_COUNT(query_parallel_join_build_fallbacks_total, 1);
      return decline("budget_exhausted");
    }
    return AllocationError("Rapid parallel join build allocation failed");
  };

  // Compile immutable field metadata on the coordinator. The worker only reads
  // normalized bytes; it never evaluates Item or stores into TABLE::record.
  const bool direct_key = m_direct_key;
  const size_t key_part_count = direct_key ? m_direct_key_parts_count : m_buffered_key_parts_count;
  if (key_part_count == 0 || key_part_count != m_join_conditions.size()) return -1;

  std::pmr::vector<Field *> fields(&m_aux_memory);
  std::pmr::vector<ParallelKeyPart> key_parts(&m_aux_memory);
  if (!ShannonBase::Utils::Reserve(fields, m_build_columns.size()) ||
      !ShannonBase::Utils::Reserve(key_parts, key_part_count))
    return allocation_failure();

  size_t row_bytes{0};
  for (const auto &column : m_build_columns) {
    fields.push_back(column.source_field());
    row_bytes += column.width() + 1;
  }

  size_t key_bytes{0};
  for (size_t i = 0; i < key_part_count; ++i) {
    ParallelKeyPart spec;
    spec.buffered_index = i;
    if (direct_key) {
      spec.direct = m_direct_key_parts[i];
      Field *field = spec.direct.build_chunk != nullptr ? spec.direct.build_chunk->source_field() : nullptr;
      if (field == nullptr) return -1;

      const auto it = std::find(fields.begin(), fields.end(), field);
      if (it == fields.end()) return -1;

      spec.column = it - fields.begin();
      if (m_build_columns[spec.column].width() != spec.direct.width) return -1;

      key_bytes += kDirectJoinKeyCanonicalBytes;
    } else {
      const BufferedJoinKeyPart &buffered = m_buffered_key_parts[i];
      if (!buffered.is_string) {
        spec.direct = buffered.direct;
        Field *field = spec.direct.build_chunk != nullptr ? spec.direct.build_chunk->source_field() : nullptr;
        if (field == nullptr) return -1;

        const auto it = std::find(fields.begin(), fields.end(), field);
        if (it == fields.end()) return -1;

        spec.column = it - fields.begin();
        if (m_build_columns[spec.column].width() != spec.direct.width) return -1;

        key_bytes += kDirectJoinKeyCanonicalBytes;
      } else {
        spec.is_string = true;
        const DictionaryStringJoinKeyPart &part = buffered.string_part;
        Field *field = part.build_chunk != nullptr ? part.build_chunk->source_field() : nullptr;
        if (field == nullptr || !part.build_dictionary || !m_build_string_key_caches[i]) return -1;

        const auto it = std::find(fields.begin(), fields.end(), field);
        if (it == fields.end()) return -1;

        spec.column = it - fields.begin();
        DictionaryJoinKeyCache &cache = *m_build_string_key_caches[i];
        cache.Clear();
        const Compress::Dictionary &dictionary = *part.build_dictionary;
        for (uint32_t code = 0; code < dictionary.size(); ++code) {
          uint32_t offset{0}, length{0};
          if (!cache.Resolve(code, dictionary, part.collation, part.max_character_length, part.use_padding, &offset,
                             &length))
            return -1;
        }
        if (cache.max_length() > std::numeric_limits<size_t>::max() - sizeof(uint32_t)) return -1;
        key_bytes += sizeof(uint32_t) + cache.max_length();
      }
    }
    key_parts.push_back(spec);
  }
  // Decide before building the source: constructing one can walk an index or
  // enumerate partitions, which costs as much as the work it would split.
  constexpr size_t min_rows =
      kMinimumParallelWorkers * Parallel::kMinWindowsPerWorker * Parallel::ParallelSource::kBatchRows;
  if (m_estimated_build_rows > 0 && m_estimated_build_rows < min_rows) return decline("estimated_rows_below_min");
  // Serial bitmap deduplication can index fewer keys than one parallel
  // lane would scatter. Statistics guide scheduling only. ReadBuildBatch
  // still checks every key and keeps values outside the bitmap.
  if (direct_key && m_join_type == JoinType::ANTI && !m_extra_condition && key_part_count == 1 &&
      m_join_conditions.front().join_condition()->functype() == Item_func::EQ_FUNC &&
      dynamic_cast<VectorizedTableScanIterator *>(m_build_batch_input)) {
    const Field *field = fields[key_parts.front().column];
    const size_t bits = AntiBitmapBytes(m_aux_memory.limit() - m_aux_memory.used()) * CHAR_BIT;
    if (field->type() == MYSQL_TYPE_LONG &&
        Optimizer::PlanningStatistics::FitsDistinctBitmap(thd(), field, bits,
                                                          m_estimated_build_rows / Parallel::MaxThreads(thd())))
      return decline("anti_bitmap");
    if (thd()->is_error()) return 1;
  }
  auto source = m_build_batch_input->CreateParallelSource(&m_aux_memory, fields);

  if (thd()->is_error()) return 1;
  if (!source) return decline("no_parallel_source");
  if (source->MaxThreads() < kMinimumParallelWorkers) return decline("source_max_threads_lt_2");

  // Only matches for the same key can observe build insertion order.
  // A base scan binding every primary-key part has at most one such row.
  // Do not infer this from field metadata across joins that can repeat it.
  const bool unique_build = [&] {
    if (!direct_key || !dynamic_cast<VectorizedTableScanIterator *>(m_build_batch_input)) return false;
    const TABLE *table = fields[key_parts.front().column]->table;
    if (!table || !table->s || table->s->primary_key >= table->s->keys) return false;
    const KEY &pk = table->key_info[table->s->primary_key];
    for (uint i = 0; i < pk.user_defined_key_parts; ++i) {
      if (std::none_of(key_parts.begin(), key_parts.end(),
                       [&](const ParallelKeyPart &part) { return fields[part.column] == pk.key_part[i].field; }))
        return false;
    }
    return pk.user_defined_key_parts != 0;
  }();

  // Covers local payloads, final columns/index and row-reference metadata; this
  // only guides growth, real allocations stay hard bounded.
  constexpr size_t batch_rows{Parallel::ParallelSource::kBatchRows};
  constexpr size_t list_links_bytes = 2 * sizeof(void *);
  const bool fixed_layout =
      direct_key && std::none_of(m_build_columns.begin(), m_build_columns.end(),
                                 [](const ColumnChunk &column) { return column.varlen_capable(); });
  const size_t batch_metadata = sizeof(LocalBatch) + list_links_bytes +
                                (fixed_layout ? fields.size() * (sizeof(ColumnChunk) + sizeof(bit_array_t)) : 0);
  // Like the serial hash table, keep fixed-width integer keys in the slot.
  // Canonical bytes are still needed for hashing, only in worker scratch.
  const size_t stored_key_bytes = direct_key ? 0 : key_bytes;
  const size_t key_length_bytes = direct_key ? 0 : sizeof(uint32_t);
  // A pure anti join never returns a build row. Equal keys can share the
  // unordered scatter path even when the build key is not unique.
  const bool scatter_slots = fixed_layout && (unique_build || (m_join_type == JoinType::ANTI && !m_extra_condition));
  const size_t payload_bytes =
      scatter_slots ? row_bytes - fields.size() + CeilDivide(fields.size(), CHAR_BIT) : row_bytes;
  const size_t staged_bytes =
      payload_bytes + stored_key_bytes + key_length_bytes + (scatter_slots ? 0 : sizeof(LocalRow));
  const size_t local_row_bytes = staged_bytes + CeilDivide(batch_metadata, batch_rows);
  const uint64_t input_bound = source->MaxOrdinal();
  // A filtered/estimated source can be smaller than its ordinal bound. Use the
  // better of the two so a filter does not force an unnecessarily huge layout.
  uint64_t layout_rows = input_bound + 1;
  if (m_estimated_build_rows > 0.0 && m_estimated_build_rows < static_cast<double>(SIZE_MAX)) {
    const uint64_t estimated = static_cast<uint64_t>(std::ceil(m_estimated_build_rows));
    if (estimated < layout_rows) layout_rows = estimated;
  }
  layout_rows = std::max<uint64_t>(1, layout_rows);
  // Size the bucket estimate the same way BucketCountFor() sizes the final
  // power-of-two table instead of charging two full tables per row.
  const size_t location_bytes = scatter_slots ? 0 : sizeof(ParallelBuildState::Location);
  const size_t fixed_bytes = (fixed_layout ? location_bytes : row_bytes) + stored_key_bytes + key_length_bytes +
                             sizeof(HashSlot) + (scatter_slots ? 0 : sizeof(RowRef));
  const auto layout_bytes = [&](size_t bytes_per_row) {
    size_t bytes = SaturatingMultiply(static_cast<size_t>(layout_rows), bytes_per_row);
    DBUG_EXECUTE_IF("rapid_parallel_join_test_headroom",
                    { bytes = SaturatingMultiply(bytes, Parallel::MaxThreads(thd())); });
    return bytes;
  };
  size_t bucket_bytes_per_row = CeilDivide(PreferredBucketBytes(layout_rows), layout_rows);
  size_t per_row = local_row_bytes + fixed_bytes + bucket_bytes_per_row;
  size_t desired = layout_bytes(per_row);

  while (m_max_memory_available < desired && GrowBuildBudget()) {
  }
  // Under pressure, cap the unique build's bucket array at the size already
  // admitted for serial execution. A larger resident array would take memory
  // from sibling builds. Bound the increase in chain length for underestimated
  // inputs by limiting the shrink factor to the number of slots per bucket.
  const size_t prior_limit = m_build_memory.limit();
  const size_t spill_limit = m_spill_memory.limit();
  bool borrowed = false;
  auto restore_spill = create_scope_guard([&] {
    if (!borrowed || m_parallel_build) return;
    m_build_memory.set_limit(prior_limit);
    m_max_memory_available = prior_limit;
    m_spill_memory.set_limits(spill_limit, m_memory_reservation.bytes());
  });
  const bool force_dense = DBUG_EVALUATE_IF("rapid_parallel_join_dense", true, false);
  const size_t available_build = prior_limit - m_build_memory.used();
  const bool dense = scatter_slots && (desired > available_build || force_dense);
  const size_t dense_limit =
      std::max(m_hash_table_size, PreferredBucketBytes(layout_rows) / sizeof(Bucket) / kBucketSlots);
  if (dense) {
    // ResetHashTable has already charged an empty array. When it covers
    // this layout the workers can link into it after all reservations succeed.
    bucket_bytes_per_row =
        dense_limit == m_hash_buckets.size() ? 0 : CeilDivide(dense_limit * sizeof(Bucket), layout_rows);
    per_row = local_row_bytes + fixed_bytes + bucket_bytes_per_row;
    desired = layout_bytes(per_row);
    // Parallel construction never opens spill files. Transfer unused workspace
    // within the same grant and restore it before any serial replay.
    if ((desired > available_build || force_dense) && spill_limit && desired <= available_build + spill_limit &&
        m_spill_memory.set_limits(0, m_memory_reservation.bytes())) {
      borrowed = true;
      m_max_memory_available = prior_limit + spill_limit;
      m_build_memory.set_limit(m_max_memory_available);
    }
  }
  // The local batches reserve their full share up front; if the grant cannot
  // cover the final+local layout, the scan would allocate rows only to retry.
  if (m_max_memory_available < desired) return decline("build_budget_below_parallel_layout");

  // Scan chunks, their null masks/descriptors, row ordinals and key scratch.
  // Source-specific MVCC/filter scratch is reported by the source itself.
  const size_t chunk_metadata =
      fields.size() * (sizeof(ColumnChunk) + sizeof(bit_array_t) + CeilDivide(batch_rows, CHAR_BIT));
  const size_t scratch_bytes = source->LocalStateBytes() + chunk_metadata +
                               batch_rows * (row_bytes + sizeof(uint64_t) + sizeof(uint32_t)) +
                               kCapacityGrowthFactor * key_bytes;
  const size_t available = m_build_memory.limit() - m_build_memory.used();
  // Split according to the actual local/final row layouts instead of a fixed
  // 40% quota. Real reservations still enforce the construction peak.
  const size_t local_budget = (available / per_row) * local_row_bytes;
  const size_t minimum_local_bytes = batch_metadata + batch_rows * staged_bytes;
  size_t workers = Parallel::WorkersForSource(
      *source,
      std::min({size_t(Parallel::MaxThreads(thd())), ResMgmt::work_governor().parallel_limit(),
                (m_aux_memory.limit() - m_aux_memory.used()) / scratch_bytes, local_budget / minimum_local_bytes}));
  if (workers < kMinimumParallelWorkers) return decline("worker_budget_lt_2");

  const auto fallback = [&](const char *reason) {
    RAPID_COUNT(query_parallel_join_build_fallbacks_total, 1);
    return decline(reason);
  };
  // Keep the same slots through build, coordinator combine and finalize. A
  // competing pipeline must not force us to discard an already completed scan.
  auto admission = ResMgmt::work_governor().try_acquire_parallel_workers(workers, kMinimumParallelWorkers);
  if (!admission) return fallback("admission_unavailable");
  workers = admission.size();

  // Charge the parent once. Only the coordinator touches its resources.
  ResMgmt::BoundedMemoryResource::Reservation local_charge(&m_build_memory, local_budget);
  ResMgmt::BoundedMemoryResource::Reservation scratch_charge(&m_aux_memory, workers * scratch_bytes);
  // One entry per admitted worker: the count is a property of this machine and
  // this admission, not a compile-time ceiling.
  // Charge the state before creating workers that borrow its allocator.
  std::unique_ptr<ParallelBuildState> candidate;
  try {
    candidate.reset(new ParallelBuildState(&m_build_memory, local_budget));
  } catch (const std::bad_alloc &) {
    return allocation_failure();
  }

  auto &batches_memory = candidate->batches_memory;
  std::pmr::vector<std::optional<LocalBuild>> locals(&m_aux_memory);
  if (!ShannonBase::Utils::Reserve(locals, workers)) return fallback("locals_reservation_failed");
  for (size_t i = 0; i < workers; ++i) locals.emplace_back(std::in_place, &batches_memory);

  bool fail_build{false}, fail_finalize{false}, refuse_build{false}, refuse_finalize{false};

  DBUG_EXECUTE_IF("rapid_parallel_join_build_failure", { fail_build = true; });
  DBUG_EXECUTE_IF("rapid_parallel_join_finalize_failure", { fail_finalize = true; });
  DBUG_EXECUTE_IF("rapid_parallel_join_build_budget", { refuse_build = true; });
  DBUG_EXECUTE_IF("rapid_parallel_join_finalize_budget", { refuse_finalize = true; });

  bool skew_build{false};
  DBUG_EXECUTE_IF("rapid_parallel_join_skew", { skew_build = true; });
  std::optional<ResMgmt::BoundedMemoryResource::Reservation> withhold;
  if (refuse_build) withhold.emplace(&batches_memory.budget, local_budget);
  std::atomic<bool> retry{false};

  DEBUG_SYNC(thd(), "rapid_before_parallel_join_build");

  Parallel::WorkerScheduler team(thd(), admission);
  // The same worker framework runs each phase; phases differ only in their
  // context and function implementation.
  const auto execute = [&](auto phase, auto &context) {
    return team.Run([&](size_t index, THD *worker, const std::atomic<bool> &cancelled) -> const char * {
      return (this->*phase)(worker, &context, index, cancelled);
    });
  };
  const auto finish_phase = [&](auto phase, auto &context) {
    return team.Finish([&](size_t index, THD *worker, const std::atomic<bool> &cancelled) -> const char * {
      return (this->*phase)(worker, &context, index, cancelled);
    });
  };
  BuildScanContext build_context;
  build_context.source = source.get();
  build_context.locals = &locals;
  build_context.batches_memory = &batches_memory;
  build_context.key_parts = &key_parts;
  build_context.retry = &retry;
  build_context.direct_key = direct_key;
  build_context.fixed_direct = fixed_layout;
  build_context.scatter_slots = scatter_slots;
  build_context.fail_build = fail_build;
  build_context.skew_build = skew_build;
  build_context.scratch_bytes = scratch_bytes;
  build_context.key_bytes = key_bytes;
  build_context.row_bytes = row_bytes;
  build_context.stored_key_bytes = stored_key_bytes;
  const auto built = execute(&VectorizedHashJoinIterator::BuildScanPhase, build_context);

  if (built == Parallel::ScheduleResult::kError) return 1;
  if (retry.load()) return fallback("worker_requested_retry");

  scratch_charge.reset();
  size_t rows{0}, input_rows{0}, batches{0};
  for (size_t i = 0; i < workers; ++i) {
    const auto &local = *locals[i];
    input_rows += local.input_rows;
    batches += local.batches.size();
    for (const auto &batch : local.batches) rows += batch.rows.size();
  }

  if (scatter_slots) rows = input_rows;  // Upper bound until the count pass excludes NULL keys.
  local_charge.reset();
  local_charge = ResMgmt::BoundedMemoryResource::Reservation(&m_build_memory, batches_memory.budget.used());

  // Test hook, same reason as the build stage: withhold the remaining budget so
  // the finalize reservations really fail and the serial replay is exercised.
  std::optional<ResMgmt::BoundedMemoryResource::Reservation> withhold_finalize;
  if (refuse_finalize) withhold_finalize.emplace(&m_build_memory, m_build_memory.limit() - m_build_memory.used());

  const size_t cache_bytes = std::max<size_t>(1, CACHE_L2_BYTES / kFinalizeCacheDivisor);
  // With direct scatter there is no sort. Only the buckets need random
  // access during finalize. Larger partitions keep the scatter from
  // writing hundreds of independent streams for the sequential columns.
  const size_t cache_row_bytes = scatter_slots ? bucket_bytes_per_row : fixed_bytes + bucket_bytes_per_row;
  const size_t cache_partitions = CeilDivide(SaturatingMultiply(rows, cache_row_bytes), cache_bytes);

  // Enough parallel work, without shrinking partitions below one input batch.
  const size_t useful_partitions = std::max(workers, CeilDivide(rows, batch_rows));
  const size_t target_partitions = std::min(useful_partitions, std::max(workers, cache_partitions));
  size_t partitions{1};
  while (partitions < target_partitions && partitions < kMaxHashBuckets) partitions <<= 1;

  const bool partitions_ready =
      ShannonBase::Utils::Reserve(candidate->partitions, partitions) && ShannonBase::Utils::Allocation([&] {
        for (size_t i = 0; i < partitions; ++i) candidate->partitions.emplace_back(&m_build_memory);
      });
  if (!partitions_ready) return allocation_failure();

  // Give each worker a contiguous range of buckets. Partitioning on
  // the lowest hash bits instead strides across the entire bucket array.
  size_t bucket_count = std::max(kMinHashBuckets, partitions);
  const size_t bucket_limit = dense ? dense_limit : kMaxHashBuckets;
  while (bucket_count < rows / kPreferredLoadFactor && bucket_count < bucket_limit) bucket_count <<= 1;

  // The scan gives us an upper bound including NULL keys. Keep the already
  // charged directory if it accommodates that load without exceeding the
  // normal growth threshold. Partitions must still own disjoint buckets.
  if (scatter_slots && m_hash_buckets.size() >= partitions && m_hash_buckets.size() < bucket_count &&
      CeilDivide(rows, kMaxLoadFactor) <= m_hash_buckets.size())
    bucket_count = m_hash_buckets.size();

  candidate->bucket_shift = std::countr_zero(bucket_count / partitions);

  // Counts become disjoint write cursors after the coordinator prefix sum.
  // The partition count depends on the actual (post-filter) build cardinality.
  const size_t varlen = std::count_if(m_build_columns.begin(), m_build_columns.end(),
                                      [](const ColumnChunk &column) { return column.varlen_capable(); });
  const size_t cells = workers * partitions;
  std::pmr::vector<size_t> next(&m_build_memory), payload(&m_build_memory), key_offsets(&m_build_memory);
  std::pmr::vector<RowRef> refs(&m_build_memory);
  if (!ShannonBase::Utils::Allocation([&] {
        next.resize(cells);
        payload.resize(SaturatingMultiply(cells, varlen));
        key_offsets.resize(workers);
        if (!scatter_slots) refs.resize(rows);
      }))
    return allocation_failure();

  CountContext count_context;
  count_context.locals = &locals;
  count_context.retained_keys = scatter_slots ? &key_parts : nullptr;
  count_context.candidate = candidate.get();
  count_context.partitions = partitions;
  count_context.varlen = varlen;
  count_context.next = &next;
  count_context.payload = &payload;
  count_context.key_offsets = &key_offsets;
  count_context.direct_key = direct_key;
  const auto counted = execute(&VectorizedHashJoinIterator::CountPhase, count_context);
  if (counted == Parallel::ScheduleResult::kError) return 1;
  if (scatter_slots) {
    rows = 0;
    for (size_t count : next) rows += count;
  }

  if (fixed_layout) {
    if (batches > (scatter_slots ? UINT32_MAX / ParallelBuildState::kBatchRows : UINT32_MAX))
      return fallback("too_many_build_batches");
    if (!ShannonBase::Utils::Reserve(candidate->blocks, batches) ||
        (!scatter_slots && !ShannonBase::Utils::Allocation([&] { candidate->locations.resize(rows); })))
      return allocation_failure();
    for (auto &local : locals) {
      for (auto &batch : local->batches) {
        batch.index = static_cast<uint32_t>(candidate->blocks.size());
        candidate->blocks.push_back(&batch);
      }
    }
  }

  size_t begin{0};
  for (size_t p = 0; p < partitions; ++p) {
    auto &part = candidate->partitions[p];
    part.begin = begin;
    for (size_t worker = 0; worker < workers; ++worker) begin += std::exchange(next[worker * partitions + p], begin);
    part.count = begin - part.begin;
    if (fixed_layout || !part.count) continue;

    if (!ShannonBase::Utils::Reserve(part.columns, fields.size())) return allocation_failure();
    size_t col{0};
    for (Field *field : fields) {
      auto &column = part.columns.emplace_back(field, part.count, &m_build_memory);
      if (column.failed()) return allocation_failure();
      if (!column.varlen_capable()) continue;
      size_t bytes{0};
      for (size_t worker = 0; worker < workers; ++worker) bytes += payload[(worker * partitions + p) * varlen + col];
      if (bytes > UINT32_MAX) return fallback("payload_overflow");
      if (!column.ensure_payload(bytes)) return allocation_failure();
      ++col;
    }
  }

  // Key bytes and payload bytes are subsets of the already budgeted local batches.
  size_t total_key_bytes{0};
  for (auto &offset : key_offsets) total_key_bytes += std::exchange(offset, total_key_bytes);
  // The bucket stores a one-based 32-bit slot index.
  if (rows >= UINT32_MAX) return fallback("too_many_build_rows");

  std::pmr::vector<Bucket> buckets(&m_build_memory);
  std::pmr::vector<HashSlot> slots(&m_build_memory);
  std::pmr::vector<uchar> keys(&m_build_memory);
  const bool reuse_buckets = scatter_slots && bucket_count == m_hash_buckets.size();
  const bool finalize_ready = ShannonBase::Utils::Allocation([&] {
    if (!reuse_buckets) buckets.assign(bucket_count, Bucket{});
    slots.resize(rows);
    keys.resize(total_key_bytes);
  });
  if (!finalize_ready) return allocation_failure();

  ScatterContext scatter_context;
  scatter_context.locals = &locals;
  scatter_context.retained_keys = scatter_slots ? &key_parts : nullptr;
  scatter_context.candidate = candidate.get();
  scatter_context.key_offsets = &key_offsets;
  scatter_context.next = &next;
  scatter_context.refs = &refs;
  scatter_context.unique_slots = scatter_slots ? slots.data() : nullptr;
  scatter_context.partitions = partitions;
  scatter_context.direct_key = direct_key;
  const auto scattered = execute(&VectorizedHashJoinIterator::ScatterPhase, scatter_context);
  if (scattered == Parallel::ScheduleResult::kError) return 1;

  std::atomic<size_t> next_partition{0};

  DEBUG_SYNC(thd(), "rapid_before_parallel_join_finalize");

  FinalizeContext finalize_context;
  finalize_context.candidate = candidate.get();
  finalize_context.refs = &refs;
  // All serial replay exits precede this phase. A worker error aborts
  // the query, and no probe runs until the entire team finishes.
  finalize_context.buckets = reuse_buckets ? &m_hash_buckets : &buckets;
  finalize_context.slots = &slots;
  finalize_context.keys = &keys;
  finalize_context.next_partition = &next_partition;
  finalize_context.partitions = partitions;
  finalize_context.bucket_count = bucket_count;
  finalize_context.scatter_slots = scatter_slots;
  finalize_context.fixed_layout = fixed_layout;
  finalize_context.chained = scatter_slots && (rows > bucket_count * kBucketSlots || force_dense);
  finalize_context.fail_finalize = fail_finalize;
  finalize_context.direct_key = direct_key;
  const auto finalized = finish_phase(&VectorizedHashJoinIterator::FinalizePhase, finalize_context);

  if (finalized == Parallel::ScheduleResult::kError) return 1;

  // Publication is allocation-free. No probe can observe partially finalized
  // buckets, and the foreground build cursor has never been advanced.
  if (!reuse_buckets) m_hash_buckets.swap(buckets);
  m_hash_slots.swap(slots);
  m_hash_key_arena.swap(keys);
  m_hash_table_size = bucket_count;
  m_parallel_build = std::move(candidate);
  m_stats.build_rows = input_rows;
  m_stats.build_batches = batches;

  if (direct_key)
    m_stats.direct_join_key_rows += input_rows;
  else
    m_stats.buffered_join_key_rows += input_rows;

  m_stats.key_bytes += total_key_bytes - rows * key_length_bytes;
  m_stats.bytes_copied += rows * row_bytes;
  m_stats.build_memory_limit_bytes = m_max_memory_available;

  // Include the construction peak, before releasing local copies and metadata.
  UpdateBuildMemoryPeak();

  for (auto &local : locals) {
    if (fixed_layout) {
      for (auto &batch : local->batches) decltype(batch.rows)(&batches_memory).swap(batch.rows);
      m_parallel_build->retained.splice(m_parallel_build->retained.end(), local->batches);
    }
    local.reset();
  }

  local_charge.reset();
  if (fixed_layout)
    m_parallel_build->payload_charge =
        ResMgmt::BoundedMemoryResource::Reservation(&m_build_memory, batches_memory.budget.used());
  decltype(refs)(&m_build_memory).swap(refs);
  decltype(buckets)(&m_build_memory).swap(buckets);

  if (m_hash_table_gen) m_last_hash_table_gen = *m_hash_table_gen;

  RAPID_COUNT(query_parallel_join_build_rows_total, input_rows);
  RAPID_COUNT(query_parallel_join_finalize_partitions_total, partitions);

  source->CommitStats();
  CaptureJoinBuildKeySet(rows);
  BuildRuntimeFilter();
  TrimBuildBudget();
  if (thd()->opt_trace.is_started()) {
    Opt_trace_object trace(&thd()->opt_trace);
    trace.add_alnum("decision", "rapid_parallel_join_build")
        .add_alnum("outcome", "parallel")
        .add("workers", static_cast<ulonglong>(workers))
        .add("partitions", static_cast<ulonglong>(partitions))
        .add("unique_build", unique_build)
        .add("retained_columns", fixed_layout)
        .add("bucket_count", static_cast<ulonglong>(bucket_count))
        .add("reused_buckets", reuse_buckets)
        .add("chained_buckets", finalize_context.chained)
        .add("borrowed_spill_workspace", borrowed)
        .add("staged_row_bytes", static_cast<ulonglong>(scatter_slots ? 0 : sizeof(LocalRow)))
        .add("rows", static_cast<ulonglong>(input_rows));
  }
  return 0;
}

int VectorizedHashJoinIterator::BuildParallelSpill() {
  const auto isolation = ResMgmt::work_governor().mode();
  if (Parallel::MaxThreads(thd()) <= 1 || !m_build_batch_input || m_build_row_image || m_evict_requested || m_spilled ||
      m_join_conditions.empty() || (!m_direct_key && !m_buffered_key) ||
      (m_direct_key ? m_direct_key_parts_count : m_buffered_key_parts_count) != m_join_conditions.size() ||
      !Parallel::WorkersAllowed(isolation))
    return -1;

  struct SpillKeyPart {
    bool is_string{false};
    DirectJoinKeyPart direct;
    size_t column{0};
    size_t buffered_index{0};
  };

  std::pmr::vector<Field *> fields(&m_aux_memory);
  std::pmr::vector<SpillKeyPart> spill_parts(&m_aux_memory);
  const size_t key_part_count = m_direct_key ? m_direct_key_parts_count : m_buffered_key_parts_count;
  if (!ShannonBase::Utils::Reserve(fields, m_build_columns.size()) ||
      !ShannonBase::Utils::Reserve(spill_parts, key_part_count))
    return -1;

  size_t row_bytes{0};
  for (const auto &column : m_build_columns) {
    if (!column.valid()) return -1;

    fields.push_back(column.source_field());
    row_bytes += column.width() + 1;
  }

  size_t key_bytes{0};
  for (size_t i = 0; i < key_part_count; ++i) {
    SpillKeyPart spec;
    spec.buffered_index = i;

    if (m_direct_key) {
      spec.direct = m_direct_key_parts[i];
      Field *field = spec.direct.build_chunk != nullptr ? spec.direct.build_chunk->source_field() : nullptr;
      if (field == nullptr) return -1;
      const auto it = std::find(fields.begin(), fields.end(), field);

      if (it == fields.end()) return -1;
      spec.column = it - fields.begin();
      key_bytes += kDirectJoinKeyCanonicalBytes;
    } else {
      const BufferedJoinKeyPart &buffered = m_buffered_key_parts[i];
      if (!buffered.is_string) {
        spec.direct = buffered.direct;
        Field *field = spec.direct.build_chunk != nullptr ? spec.direct.build_chunk->source_field() : nullptr;
        if (field == nullptr) return -1;

        const auto it = std::find(fields.begin(), fields.end(), field);
        if (it == fields.end()) return -1;

        spec.column = it - fields.begin();
        key_bytes += kDirectJoinKeyCanonicalBytes;
      } else {
        spec.is_string = true;
        const DictionaryStringJoinKeyPart &part = buffered.string_part;
        Field *field = part.build_chunk != nullptr ? part.build_chunk->source_field() : nullptr;
        if (field == nullptr || !part.build_dictionary || !m_build_string_key_caches[i]) return -1;

        const auto it = std::find(fields.begin(), fields.end(), field);
        if (it == fields.end()) return -1;

        spec.column = it - fields.begin();
        DictionaryJoinKeyCache &cache = *m_build_string_key_caches[i];
        const Compress::Dictionary &dictionary = *part.build_dictionary;
        for (uint32_t code = 0; code < dictionary.size(); ++code) {
          uint32_t offset{0}, length{0};
          if (!cache.Resolve(code, dictionary, part.collation, part.max_character_length, part.use_padding, &offset,
                             &length))
            return -1;
        }
        key_bytes += sizeof(uint32_t) + cache.max_length();
      }
    }
    spill_parts.push_back(spec);
  }
  const size_t serialized_row_bytes = SerializedRowBytes(m_build_columns);

  const double estimated_rows = std::max(1.0, m_estimated_build_rows);
  const double estimated_bytes = estimated_rows * static_cast<double>(serialized_row_bytes + key_bytes);
  if (m_max_memory_available == 0 || estimated_bytes <= static_cast<double>(m_max_memory_available)) return -1;

  m_initial_spill_fanout = ResMgmt::initial_spill_fanout(estimated_bytes, m_max_memory_available);
  m_initial_spill_bits = 0;
  for (size_t n = m_initial_spill_fanout; n > 1; n >>= 1) ++m_initial_spill_bits;

  for (size_t i = 0; i < m_initial_spill_fanout; ++i) {
    if (EnsureSpillFile(&m_build_partitions[i]) == nullptr) {
      for (size_t j = 0; j < m_initial_spill_fanout; ++j) m_build_partitions[j].reset();
      return -1;
    }
  }

  if (BuildSpillZeroBuildRow()) {
    for (size_t j = 0; j < m_initial_spill_fanout; ++j) m_build_partitions[j].reset();
    return 1;
  }

  auto source = m_build_batch_input->CreateParallelSource(&m_aux_memory, fields);
  if (thd()->is_error()) return 1;
  if (!source || source->MaxThreads() < kMinimumParallelWorkers) {
    for (size_t j = 0; j < m_initial_spill_fanout; ++j) m_build_partitions[j].reset();
    return -1;
  }

  const size_t scratch_bytes = source->LocalStateBytes() + 2 * (serialized_row_bytes + key_bytes) + SHANNON_KB;
  const size_t available_aux =
      m_aux_memory.limit() > m_aux_memory.used() ? m_aux_memory.limit() - m_aux_memory.used() : 0;
  size_t workers =
      std::min({size_t(Parallel::MaxThreads(thd())), source->MaxThreads(), ResMgmt::work_governor().parallel_limit(),
                scratch_bytes == 0 ? size_t{0} : available_aux / scratch_bytes});
  if (workers < kMinimumParallelWorkers) {
    for (size_t j = 0; j < m_initial_spill_fanout; ++j) m_build_partitions[j].reset();
    return -1;
  }

  auto admission = ResMgmt::work_governor().try_acquire_parallel_workers(workers, kMinimumParallelWorkers);
  if (!admission) {
    for (size_t j = 0; j < m_initial_spill_fanout; ++j) m_build_partitions[j].reset();
    return -1;
  }
  workers = admission.size();
  ResMgmt::BoundedMemoryResource::Reservation scratch_charge(&m_aux_memory, workers * scratch_bytes);
  const size_t fanout = m_initial_spill_fanout;
  std::array<std::mutex, kSpillFanout> partition_mutexes;
  std::atomic<size_t> spilled_rows{0}, spilled_bytes{0}, built_rows{0}, built_batches{0}, direct_rows{0};
  std::atomic<bool> retry{false};

  const auto built = Parallel::WorkerScheduler::ScheduleParallel(
      thd(), admission, [&](size_t, THD *worker, const std::atomic<bool> &cancelled) -> const char * {
        ResMgmt::BoundedMemoryResource scratch(scratch_bytes);
        std::pmr::string key(&scratch);
        std::pmr::vector<uchar> row(&scratch);
        if (!ShannonBase::Utils::Reserve(key, key_bytes) || !ShannonBase::Utils::Reserve(row, serialized_row_bytes))
          return "Rapid parallel spill scratch allocation failed";

        bool widths_checked{false};
        bool local_retry{false};
        const auto request_retry = [&] {
          local_retry = true;
          return true;
        };
        const Parallel::ParallelResult scan = source->Execute(worker, &scratch, cancelled, [&](const DataChunk &batch) {
          const auto &chunks = batch.columns;
          const size_t rows = batch.rows;
          const auto &selection = batch.selection;

          if (cancelled.load(std::memory_order_relaxed)) return false;
          if (retry.load(std::memory_order_relaxed)) return request_retry();
          if (!widths_checked) {
            if (chunks.size() != m_build_columns.size()) {
              return request_retry();
            }
            for (size_t i = 0; i < chunks.size(); ++i) {
              if (!chunks[i].valid() || chunks[i].width() != m_build_columns[i].width()) {
                return request_retry();
              }
            }
            widths_checked = true;
          }

          const size_t count = selection.empty() ? rows : selection.size();
          built_batches.fetch_add(1, std::memory_order_relaxed);
          for (size_t pos = 0; pos < count; ++pos) {
            if (cancelled.load(std::memory_order_relaxed)) return false;

            const size_t row_index = selection.empty() ? pos : selection[pos];
            key.clear();
            bool null{false};
            for (size_t k = 0; k < spill_parts.size(); ++k) {
              const SpillKeyPart &spec = spill_parts[k];
              const auto &chunk = chunks[spec.column];
              if (!spec.is_string) {
                uint64_t value{0};
                const DirectJoinKeyStatus status = DecodeDirectJoinKeyValue(chunk, row_index, spec.direct, &value);
                if (status == DirectJoinKeyStatus::ERROR) {
                  return request_retry();
                }
                if (status == DirectJoinKeyStatus::NULL_KEY) {
                  null = true;
                  break;
                }
                uint8_t canonical[kDirectJoinKeyCanonicalBytes];
                const size_t length = EncodeDirectJoinKeyCanonical(spec.direct, value, canonical);
                key.append(reinterpret_cast<const char *>(canonical), length);
                continue;
              }

              if (chunk.width() != sizeof(uint32_t) || chunk.nullable_fast(row_index)) {
                if (chunk.nullable_fast(row_index)) {
                  null = true;
                  break;
                }
                return request_retry();
              }
              uint32_t code{0};
              std::memcpy(&code, chunk.data_fast(row_index), sizeof(code));
              uint32_t offset{0}, length{0};
              const DictionaryJoinKeyCache *cache = m_build_string_key_caches[spec.buffered_index].get();
              if (cache == nullptr || !cache->Lookup(code, &offset, &length)) {
                return request_retry();
              }

              key.append(reinterpret_cast<const char *>(&length), sizeof(length));
              if (length != 0) key.append(reinterpret_cast<const char *>(cache->bytes(offset)), length);
            }
            if (null) continue;
            direct_rows.fetch_add(1, std::memory_order_relaxed);

            const uint64_t hash =
                m_direct_key ? HashCanonicalDirectJoinKey(reinterpret_cast<const uint8_t *>(key.data()), key.size())
                             : XXH64(key.data(), key.size(), 0);
            const size_t partition = SpillPartitionIndex(hash, 0);
            if (partition >= fanout) {
              return request_retry();
            }

            bool malformed{false};
            if (!ShannonBase::Utils::Allocation([&] {
                  row.clear();
                  row.resize(sizeof(uint32_t), 0);
                  for (const ColumnChunk &chunk : chunks) {
                    const bool is_null = chunk.nullable_fast(row_index);
                    row.push_back(is_null ? 1 : 0);
                    if (chunk.varlen_capable()) {
                      if (is_null) continue;

                      const uchar *payload{nullptr};
                      size_t length{0};
                      if (!chunk.varlen_value(row_index, &payload, &length) ||
                          length > std::numeric_limits<uint32_t>::max()) {
                        malformed = true;
                        return;
                      }

                      const uint32_t len32 = static_cast<uint32_t>(length);
                      const auto *len_ptr = reinterpret_cast<const uchar *>(&len32);
                      row.insert(row.end(), len_ptr, len_ptr + sizeof(len32));

                      if (length != 0) row.insert(row.end(), payload, payload + length);
                      continue;
                    }
                    if (chunk.width() > 0) {
                      const size_t start = row.size();
                      row.resize(start + chunk.width());
                      if (is_null)
                        std::memset(row.data() + start, 0, chunk.width());
                      else
                        std::memcpy(row.data() + start, chunk.data_fast(row_index), chunk.width());
                    }
                  }
                  if (row.size() - sizeof(uint32_t) > std::numeric_limits<uint32_t>::max()) {
                    malformed = true;
                    return;
                  }
                  const uint32_t row_bytes32 = static_cast<uint32_t>(row.size() - sizeof(uint32_t));
                  std::memcpy(row.data(), &row_bytes32, sizeof(row_bytes32));
                })) {
              return request_retry();
            }
            if (malformed) {
              return request_retry();
            }

            SpillFile *target = m_build_partitions[partition].get();
            if (target == nullptr) {
              return request_retry();
            }
            const size_t offset = row.size();
            {
              std::lock_guard<std::mutex> lock(partition_mutexes[partition]);
              ResMgmt::SpillIoScope io(worker, target->file.fd());
              if (!io || !target->file.append(reinterpret_cast<const char *>(row.data()), offset)) return true;
              target->bytes_written += offset;
              ++target->records;
            }
            spilled_bytes.fetch_add(offset, std::memory_order_relaxed);
            spilled_rows.fetch_add(1, std::memory_order_relaxed);
            built_rows.fetch_add(1, std::memory_order_relaxed);
          }
          return false;
        });

        if (local_retry || scan == Parallel::ParallelResult::kSerialRetry) {
          retry.store(true, std::memory_order_relaxed);
          return nullptr;
        }
        return scan == Parallel::ParallelResult::kError ? "Rapid parallel spill build scan failed" : nullptr;
      });

  if (built == Parallel::ScheduleResult::kError) {
    for (size_t j = 0; j < fanout; ++j) m_build_partitions[j].reset();
    return 1;
  }

  if (retry.load(std::memory_order_relaxed) || built == Parallel::ScheduleResult::kRetry) {
    for (size_t j = 0; j < fanout; ++j) m_build_partitions[j].reset();
    return -1;
  }
  if (thd()->killed) return 1;

  scratch_charge.reset();
  m_spill_rows += spilled_rows.load();
  m_spill_bytes += spilled_bytes.load();
  m_stats.build_rows += built_rows.load();
  m_stats.build_batches += built_batches.load();
  m_stats.direct_join_key_rows += direct_rows.load();
  m_spilled = true;

  ++m_stats.build_memory_limit_hits;
  decltype(m_hash_buckets)(&m_build_memory).swap(m_hash_buckets);
  decltype(m_hash_slots)(&m_build_memory).swap(m_hash_slots);
  decltype(m_hash_key_arena)(&m_build_memory).swap(m_hash_key_arena);
  m_hash_table_size = 0;
  source->CommitStats();
  return 0;
}

// For NOT EXISTS (b.key = p.key AND b.value <> p.value), a key has
// only three useful states: absent, one distinct non-NULL value, or many.
// A second distinct value guarantees a match for every non-NULL probe.
// Workers publish the key and state together, without retaining build rows.
int VectorizedHashJoinIterator::BuildAntiSummary() {
  if (m_join_type != JoinType::ANTI) return -1;

  Opt_trace_object wrapper(&thd()->opt_trace);
  Opt_trace_object trace(&thd()->opt_trace, "rapid_anti_summary");
  trace.add("batch_input", m_build_batch_input != nullptr)
      .add("keys", m_join_conditions.size())
      .add("inequality", m_extra_condition && is_function_of_type(m_extra_condition, Item_func::NE_FUNC))
      .add("requested_workers", Parallel::MaxThreads(thd()));

  const auto isolation = ResMgmt::work_governor().mode();
  if (!m_build_batch_input || m_join_conditions.size() != 1 || !m_extra_condition ||
      !is_function_of_type(m_extra_condition, Item_func::NE_FUNC) || m_evict_requested ||
      !Parallel::WorkersAllowed(isolation))
    return -1;

  std::pmr::vector<Field *> fields(&m_aux_memory);
  if (!ShannonBase::Utils::Reserve(fields, 2)) return -1;

  auto bind = [&](Item_func *cmp, size_t *probe) {
    if (!cmp || cmp->argument_count() != 2) return false;

    Field *build{nullptr};
    *probe = SIZE_MAX;
    for (size_t i = 0; i < 2; ++i) {
      Item *item = cmp->arguments()[i]->real_item();
      if (item->type() != Item::FIELD_ITEM) return false;

      Field *field = down_cast<Item_field *>(item)->field;
      if (!field || field->type() != MYSQL_TYPE_LONG || field->is_unsigned()) return false;

      for (const auto &column : m_build_columns)
        if (column.source_field() == field && column.width() == sizeof(uint32_t)) build = field;
      for (size_t c = 0; c < m_probe_columns.size(); ++c)
        if (m_probe_columns[c].source_field() == field && m_probe_columns[c].width() == sizeof(uint32_t)) *probe = c;
    }

    if (!build || *probe == SIZE_MAX) return false;
    fields.push_back(build);
    return true;
  };

  auto *eq = m_join_conditions.front().join_condition();
  if (!eq || eq->functype() != Item_func::EQ_FUNC || !bind(eq, &m_anti_key) ||
      !bind(down_cast<Item_func *>(m_extra_condition), &m_anti_value) || fields[0] == fields[1])
    return -1;

  trace.add("bound", true);
  std::unique_ptr<Parallel::ParallelSource> source;
  if (!ShannonBase::Utils::Allocation(
          [&] { source = m_build_batch_input->CreateParallelSource(&m_aux_memory, fields); }))
    return -1;

  if (thd()->is_error()) return 1;
  trace.add("source", source != nullptr);
  if (!source) return -1;

  const size_t scratch = source->LocalStateBytes() + 128 * SHANNON_KB;
  size_t workers = Parallel::WorkersForSource(
      *source, std::min({size_t(Parallel::MaxThreads(thd())), ResMgmt::work_governor().parallel_limit(),
                         (m_aux_memory.limit() - m_aux_memory.used()) / scratch}));
  if (!workers) return -1;
  auto admission = workers > 1 ? ResMgmt::work_governor().try_acquire_parallel_workers(workers, 2)
                               : ResMgmt::WorkGovernor::WorkerLease{};
  workers = admission ? admission.size() : 1;
  trace.add("workers", workers).add("tasks", source->MaxThreads());

  ResMgmt::BoundedMemoryResource::Reservation charge(&m_aux_memory, workers * scratch);
  // Keep the table below its grant even when cardinality was underestimated.
  // A long collision chain rejects this speculative build before publication.
  // DISTINCT estimates may undercount keys. Allow headroom but never
  // request more than twice the source row bound before rounding up.
  const double desired = std::min(std::max(1.0, m_estimated_build_rows) * 4, (double(source->MaxOrdinal()) + 1) * 2);
  size_t slots{1};
  while (slots <= SIZE_MAX / (2 * sizeof(uint64_t)) && slots < desired) slots *= 2;
  while (slots * sizeof(uint64_t) > m_build_memory.limit() - m_build_memory.used() && GrowBuildBudget()) {
  }

  const size_t available = (m_build_memory.limit() - m_build_memory.used()) / sizeof(uint64_t);
  trace.add("estimated", m_estimated_build_rows).add("available", available);

  while (slots > available) slots /= 2;

  std::pmr::vector<uint64_t> table(&m_build_memory);
  if (slots < 2 || !ShannonBase::Utils::Allocation([&] { table.resize(slots); })) return -1;

  std::atomic<bool> retry{false};
  std::atomic<size_t> rows{0};
  const auto build = [&](size_t, THD *worker, const std::atomic<bool> &cancelled) -> const char * {
    if (workers > 1) RAPID_COUNT(query_parallel_join_build_workers_total, 1);

    ResMgmt::BoundedMemoryResource memory(scratch);
    bool local_retry{false};
    const auto request_retry = [&] {
      local_retry = true;
      return true;
    };
    const Parallel::ParallelResult scan = source->Execute(worker, &memory, cancelled, [&](const DataChunk &batch) {
      const auto &columns = batch.columns;
      const size_t count = batch.rows;
      const auto &selection = batch.selection;

      if (worker->killed) return true;
      if (retry.load(std::memory_order_relaxed)) return request_retry();
      if (columns.size() != 2 || columns[0].width() != 4 || columns[1].width() != 4) return true;
      const size_t n = selection.empty() ? count : selection.size();
      rows.fetch_add(n, std::memory_order_relaxed);

      for (size_t i = 0; i < n; ++i) {
        const size_t row = selection.empty() ? i : selection[i];
        if (columns[0].nullable_fast(row) || columns[1].nullable_fast(row)) continue;

        uint32_t key, value;
        std::memcpy(&key, columns[0].data_fast(row), sizeof(key));
        std::memcpy(&value, columns[1].data_fast(row), sizeof(value));
        // Zero denotes an empty slot and UINT32_MAX denotes multiple values.
        if (value >= UINT32_MAX - 1) {
          return request_retry();
        }
        size_t slot = XXH64(&key, sizeof(key), 0) & (slots - 1);
        const uint64_t tag = uint64_t(key) << 32;
        for (size_t step = 0;; ++step) {
          if (step == kAntiProbeLimit) {
            return request_retry();
          }

          std::atomic_ref<uint64_t> cell(table[slot]);
          uint64_t old{0};
          if (cell.compare_exchange_strong(old, tag | (value + 1), std::memory_order_relaxed)) break;
          if ((old >> 32) == key) {
            if (uint32_t(old) != value + 1 && uint32_t(old) != UINT32_MAX)
              cell.store(tag | UINT32_MAX, std::memory_order_relaxed);
            break;
          }
          slot = (slot + 1) & (slots - 1);
        }
      }
      return false;
    });

    if (local_retry || scan == Parallel::ParallelResult::kSerialRetry) {
      retry.store(true, std::memory_order_relaxed);
      return nullptr;
    }
    return scan == Parallel::ParallelResult::kError && !cancelled.load() ? "Rapid anti join build failed" : nullptr;
  };

  if (workers == 1) {
    // Reuse the immutable scan and compact table on the coordinator.
    const std::atomic<bool> cancelled{false};
    const char *error{nullptr};
    if (!ShannonBase::Utils::Allocation([&] { error = build(0, thd(), cancelled); }))
      return AllocationError("Rapid anti join allocation failed");

    if (CheckCancelled() || thd()->is_error()) return 1;

    if (error) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), error);
      return 1;
    }
  } else {
    const auto result = Parallel::WorkerScheduler::ScheduleParallel(thd(), admission, build);
    if (result == Parallel::ScheduleResult::kError) return 1;
    if (result == Parallel::ScheduleResult::kRetry) return -1;
  }

  trace.add("slots", slots).add("input_rows", rows.load()).add("retry", retry.load());
  if (retry.load()) return -1;

  source->CommitStats();
  m_stats.build_rows += rows.load();
  m_anti_summary.swap(table);

  if (workers > 1) RAPID_COUNT(query_parallel_join_build_rows_total, rows.load());
  UpdateBuildMemoryPeak();
  if (m_hash_table_gen) m_last_hash_table_gen = *m_hash_table_gen;
  return 0;
}

bool VectorizedHashJoinIterator::BuildHashTable() {
  auto trace_build = create_scope_guard([&] {
    if (!thd()->opt_trace.is_started()) return;
    Opt_trace_object trace(&thd()->opt_trace);
    trace.add_alnum("decision", "rapid_hash_build")
        .add("estimated_rows", m_estimated_build_rows)
        .add("direct_key", m_direct_key)
        .add("slot_bytes", static_cast<ulonglong>(sizeof(HashSlot)))
        .add("peak_bytes", static_cast<ulonglong>(m_stats.build_memory_peak_bytes))
        .add("spilled", m_spilled)
        .add("spill_rows", static_cast<ulonglong>(m_spill_rows))
        .add("spill_bytes", static_cast<ulonglong>(m_spill_bytes));
  });
  const int anti = BuildAntiSummary();
  if (anti >= 0) return anti != 0;
  // A rebuild must not inherit capacity from the previous execution; retained
  // capacity is real memory and therefore part of the budget.
  if (ResetHashTable(m_estimated_build_rows)) return ReportBuildMemoryLimit();
  UpdateBuildMemoryPeak();
  if (BuildMemoryWouldExceed(0)) return ReportBuildMemoryLimit();

  for (auto &chunk : m_build_columns) chunk.clear();
  m_curr_build_size = 0;
  m_build_error = false;

  // Direct keys live in the slots. Try the resident footprint before the
  // parallel spill policy compares serialized rows against the initial grant.
  size_t reserve_rows{0};
  if (m_direct_key && m_build_batch_input && m_estimated_build_rows > m_batch_size &&
      m_estimated_build_rows < UINT32_MAX && !m_evict_requested) {
    const size_t rows = static_cast<size_t>(m_estimated_build_rows);
    // ResetHashTable already charged the buckets. Count each projected
    // column once, including its bitmap, before reserving the slot array.
    size_t bytes = SaturatingMultiply(rows, sizeof(HashSlot));
    for (const auto &column : m_build_columns) {
      bytes += std::min(SIZE_MAX - bytes, ColumnChunkStorageBytes(column, rows));
    }
    if (bytes <= ResMgmt::system_memory_limits().query) {
      while (bytes > m_build_memory.limit() - m_build_memory.used() && GrowBuildBudget()) {
      }
      if (bytes <= m_build_memory.limit() - m_build_memory.used()) reserve_rows = rows;
    }
  }

  if (m_allow_spill_to_disk) {
    const int parallel_spill = BuildParallelSpill();
    if (parallel_spill >= 0) return parallel_spill != 0;
  }

  const int parallel = BuildParallelHashTable();
  if (parallel >= 0) return parallel != 0;

  // Avoid holding both the old and new slot arrays at the last doubling.
  // A refused hint leaves the normal incremental build and spill path intact.
  if (reserve_rows) ShannonBase::Utils::Reserve(m_hash_slots, reserve_rows);

  // With one equality and no residual, a repeated integer key can never
  // change an anti probe. Discard duplicates before projecting build rows.
  // Keep the first row in the normal table so spill needs no special format.
  size_t anti_column{SIZE_MAX};
  std::pmr::vector<uint8_t> seen(&m_aux_memory);
  if (m_join_type == JoinType::ANTI && !m_extra_condition && m_build_batch_input && m_join_conditions.size() == 1) {
    auto *eq = m_join_conditions.front().join_condition();
    if (eq && eq->functype() == Item_func::EQ_FUNC && eq->argument_count() == 2 &&
        eq->arguments()[0]->real_item()->type() == Item::FIELD_ITEM &&
        eq->arguments()[1]->real_item()->type() == Item::FIELD_ITEM) {
      Field *lhs = down_cast<Item_field *>(eq->arguments()[0]->real_item())->field;
      Field *rhs = down_cast<Item_field *>(eq->arguments()[1]->real_item())->field;
      for (size_t i = 0; i < m_build_batch_columns.size(); ++i) {
        const auto &chunk = m_build_batch_columns[i];
        if (!chunk.valid() || (chunk.source_field() != lhs && chunk.source_field() != rhs)) continue;

        if (anti_column != SIZE_MAX || chunk.source_field()->type() != MYSQL_TYPE_LONG ||
            chunk.width() != sizeof(uint32_t)) {
          anti_column = SIZE_MAX;
          break;
        }
        anti_column = i;
      }
    }
    const size_t bytes = AntiBitmapBytes(m_aux_memory.limit() - m_aux_memory.used());
    if (anti_column != SIZE_MAX && bytes && ShannonBase::Utils::Reserve(m_build_selection, m_batch_size))
      ShannonBase::Utils::Allocation([&] { seen.resize(bytes); });
  }

  size_t total_build_rows{0};

  // An eviction request only arms a flag; this loop reacts at the next capacity check.
  struct BuildLoopScope {
    bool &in_loop;

    explicit BuildLoopScope(bool &flag) : in_loop(flag) { in_loop = true; }

    ~BuildLoopScope() { in_loop = false; }
  } build_loop_scope(m_in_build_loop);

  for (;;) {
    m_build_capacity_exceeded = false;
    if (!ReadBuildBatch(anti_column, seen)) {
      if (m_build_capacity_exceeded && !m_spilled && !m_build_error) {
        // The build buffer cannot grow any further. Move what is buffered to
        // disk and keep reading; from here the build side is partitioned.
        if (BeginBuildSpill(total_build_rows)) {
          m_build_error = true;
          return true;
        }

        for (auto &chunk : m_build_columns) chunk.clear();
        total_build_rows = 0;
        continue;
      }
      break;
    }

    if (m_spilled) {
      // Already partitioning: this batch goes straight to disk and the buffer
      // is reused, so build-side memory stays flat from here on.
      if (SpillBuildRange(0, m_curr_build_size)) {
        m_build_error = true;
        return true;
      }
      for (auto &chunk : m_build_columns) chunk.clear();
      continue;
    }

    for (size_t i = total_build_rows; i < total_build_rows + m_curr_build_size; ++i) {
      ++m_stats.build_rows;
      bool overflowed{false};
      if (IndexBuildRow(i, &overflowed, nullptr)) {
        m_build_error = true;
        return true;
      }
      if (!overflowed) continue;

      // Out of budget. Rather than aborting the query, switch to a partitioned external join. Everything buffered so
      // far, including this row, moves to disk.
      if (BeginBuildSpill(total_build_rows + m_curr_build_size)) {
        m_build_error = true;
        return true;
      }
      break;
    }

    if (m_spilled) {
      for (auto &chunk : m_build_columns) chunk.clear();
      total_build_rows = 0;
      continue;
    }
    total_build_rows += m_curr_build_size;
  }

  if (m_hash_table_gen != nullptr) m_last_hash_table_gen = *m_hash_table_gen;
  if (m_build_error) return true;

  // Tails are construction-only state. Free them before probing.
  CaptureJoinBuildKeySet(total_build_rows);
  BuildRuntimeFilter();
  TrimBuildBudget();
  return false;
}

void VectorizedHashJoinIterator::CaptureJoinBuildKeySet(size_t build_rows) {
  if (m_join_key_set == nullptr || m_join_key_set_capture_field == nullptr) return;
  auto note = [&](const char *outcome, size_t keys) {
    if (thd()->opt_trace.is_started()) {
      Opt_trace_object trace(&thd()->opt_trace);
      trace.add_alnum("decision", "rapid_join_key_set_capture").add_alnum("outcome", outcome).add("keys", keys);
    }
  };

  if (m_spilled) {
    m_join_key_set->Disable();
    note("spilled", 0);
    return;
  }

  Field *target = m_join_key_set_capture_field;
  const char *failure{nullptr};
  auto capture_columns = [&](const std::pmr::vector<ColumnChunk> &columns, size_t rows, size_t first = 0) {
    const ColumnChunk *chunk{nullptr};
    for (const ColumnChunk &candidate : columns) {
      if (!candidate.valid()) continue;
      if (candidate.source_field() == target ||
          (candidate.table() == target->table && candidate.field_index() == target->field_index())) {
        chunk = &candidate;
        break;
      }
    }

    if (chunk == nullptr) {
      failure = "capture_chunk_missing";
      m_join_key_set->Disable();
      return false;
    }

    if (chunk->width() != sizeof(int32_t) && chunk->width() != sizeof(int64_t)) {
      failure = "capture_chunk_width";
      m_join_key_set->Disable();
      return false;
    }

    for (size_t row = first; row < first + rows; ++row) {
      if (row >= chunk->size()) {
        failure = "capture_row_overflow";
        m_join_key_set->Disable();
        return false;
      }

      if (chunk->nullable_fast(row)) continue;

      int64_t key{0};
      if (chunk->width() == sizeof(int32_t)) {
        int32_t value{0};
        std::memcpy(&value, chunk->data_fast(row), sizeof(value));
        key = value;
      } else {
        std::memcpy(&key, chunk->data_fast(row), sizeof(key));
      }
      if (!m_join_key_set->Add(key)) {
        failure = "capture_key_limit";
        return false;
      }
    }
    return true;
  };

  if (m_parallel_build && !m_parallel_build->blocks.empty()) {
    // Index only matching rows. A retained batch can also hold NULL join keys.
    for (const auto &slot : m_hash_slots) {
      size_t row = slot.build_row_idx;
      const auto &columns = BuildColumns(&row);
      if (!capture_columns(columns, 1, row)) {
        note(failure != nullptr ? failure : "capture_failed", 0);
        return;
      }
    }
  } else if (m_parallel_build != nullptr) {
    for (const auto &partition : m_parallel_build->partitions) {
      if (partition.count == 0) continue;
      if (!capture_columns(partition.columns, partition.count)) {
        note(failure != nullptr ? failure : "capture_failed", 0);
        return;
      }
    }
  } else if (!capture_columns(m_build_columns, build_rows)) {
    note(failure != nullptr ? failure : "capture_failed", 0);
    return;
  }
  m_join_key_set->Finalize();
  note(m_join_key_set->IsDisabled() ? "capture_disabled" : "captured", m_join_key_set->size());
}

void VectorizedHashJoinIterator::BuildRuntimeFilter() {
  m_probe_range.clear();
  m_bloom.reset();
  m_bloom_active = false;
  // A partition-local filter must never reject rows for an unseen partition.
  if (m_spilled || m_join_conditions.empty() || (m_join_type != JoinType::INNER && m_join_type != JoinType::SEMI) ||
      m_hash_slots.size() < kBloomMinimumBuildRows ||
      !(m_estimated_probe_rows >= kBloomMinimumProbeRatio * static_cast<double>(m_hash_slots.size())))
    return;

  DBUG_EXECUTE_IF("rapid_bloom_disabled", { return; });
  DBUG_EXECUTE_IF("rapid_bloom_allocation_failure", { return; });

  const auto policy = RuntimeFilterPolicy();
  if (!m_bloom.prepare(m_hash_slots.size(), policy.max_bytes)) return;

  for (const auto &slot : m_hash_slots) m_bloom.insert(slot.hash);

  // INT zone maps are exact. Read build values from the retained column
  // (including parallel builds), independently of the hash key encoding.
  if (!m_build_row_image && m_join_conditions.size() == 1 && CanPushRuntimeFilter() &&
      dynamic_cast<VectorizedTableScanIterator *>(m_probe_batch_input)) {
    auto *eq = m_join_conditions.front().join_condition();
    auto *probe = down_cast<Item_field *>(eq->arguments()[0]->real_item())->field;
    auto *build = down_cast<Item_field *>(eq->arguments()[1]->real_item())->field;
    if (probe->table != m_probe_input_tables.tables()[0].table) std::swap(probe, build);

    if (probe->type() == MYSQL_TYPE_LONG || probe->type() == MYSQL_TYPE_LONGLONG) {
      const bool is_long = probe->type() == MYSQL_TYPE_LONG;
      size_t chunk_index{SIZE_MAX};
      int64_t low{INT64_MAX}, high{INT64_MIN};
      bool found{false};

      for (const auto &slot : m_hash_slots) {
        size_t row = slot.build_row_idx;
        const auto &columns = BuildColumns(&row);
        if (chunk_index == SIZE_MAX) {
          for (size_t i = 0; i < columns.size(); ++i) {
            const ColumnChunk &chunk = columns[i];
            if (chunk.valid() && chunk.source_field() == build && chunk.width() == (is_long ? 4u : 8u)) {
              chunk_index = i;
              break;
            }
          }
          if (chunk_index == SIZE_MAX) break;
        }

        if (chunk_index >= columns.size() || row >= columns[chunk_index].size()) continue;

        const ColumnChunk &chunk = columns[chunk_index];
        if (chunk.nullable_fast(row)) continue;
        if (is_long) {
          int32_t v{0};
          std::memcpy(&v, chunk.data_fast(row), sizeof(v));
          low = std::min(low, static_cast<int64_t>(v));
          high = std::max(high, static_cast<int64_t>(v));
        } else {
          int64_t v{0};
          std::memcpy(&v, chunk.data_fast(row), sizeof(v));
          low = std::min(low, v);
          high = std::max(high, v);
        }
        found = true;
      }

      if (found) {
        // Optional acceleration. Allocation failure leaves the Bloom path usable.
        Utils::Allocation([&] {
          m_probe_range.push_back(std::make_unique<Imcs::Simple_Predicate>(
              probe->field_index(), Imcs::PredicateValue(low), Imcs::PredicateValue(high), probe->type()));
        });
      }
    }
  }

  m_bloom_active = true;  // publish only after all build keys are included
  m_stats.bloom_bytes = m_bloom.bytes();
  UpdateBuildMemoryPeak();

  DBUG_EXECUTE_IF("rapid_test_bloom_evict", {
    const size_t released = Evict(1);
    ut_a(released > 0);
    ut_a(m_max_memory_available == m_build_memory.limit());
  });
}

RuntimeBloomPolicy VectorizedHashJoinIterator::RuntimeFilterPolicy() const {
  const auto pool = ResMgmt::system_pool_stats();
  const auto ap = ResMgmt::work_governor().snapshot(ResMgmt::WorkClass::AP);
  const auto sync = ResMgmt::work_governor().snapshot(ResMgmt::WorkClass::SYNC);
  const auto maint = ResMgmt::work_governor().snapshot(ResMgmt::WorkClass::MAINT);

  auto policy = RuntimeBloomPolicy::choose(
      m_build_memory.limit(), m_build_memory.used() - m_bloom.bytes(), pool.capacity, pool.used, pool.reserved,
      ap.active + sync.active + maint.active, ap.waiting != 0 || sync.waiting != 0 || maint.waiting != 0);

  DBUG_EXECUTE_IF("rapid_bloom_resource_pressure", { policy.max_bytes = 0; });

  return policy;
}

void VectorizedHashJoinIterator::ReassessRuntimeFilter() {
  auto policy = RuntimeFilterPolicy();

  DBUG_EXECUTE_IF("rapid_bloom_probe_pressure", { policy.max_bytes = 0; });

  const size_t checks = m_stats.bloom_checks - m_bloom_sample_checks;
  const size_t rejects = m_stats.bloom_rejects - m_bloom_sample_rejects;

  m_bloom_sample_checks = m_stats.bloom_checks;
  m_bloom_sample_rejects = m_stats.bloom_rejects;
  if (m_bloom.bytes() > policy.max_bytes || rejects * 100 < checks * policy.min_reject_percent) {
    m_bloom_active = false;
    m_bloom.reset();  // Return optional memory when workload pressure rises.
    m_stats.bloom_adaptively_disabled = true;
  }
}

bool VectorizedHashJoinIterator::RejectRuntimeHash(uint64_t hash) {
  if (!m_bloom_active) return false;

  ++m_stats.bloom_checks;

  const bool rejected = !m_bloom.may_contain(hash);
  if (rejected) ++m_stats.bloom_rejects;

  if (m_stats.bloom_checks == kBloomFirstSampleRows || (m_stats.bloom_checks % kBloomResampleRows) == 0)
    ReassessRuntimeFilter();
  // Observe both placements so a later selective phase can restore pushdown.
  ++m_pushdown_checks;
  m_pushdown_rejects += rejected;
  if (m_pushdown_checks == kBloomFirstSampleRows) {
    m_bloom_pushdown_disabled = !RuntimeBloomPolicy::scan_pushdown_after_sample(!m_bloom_pushdown_disabled,
                                                                                m_pushdown_checks, m_pushdown_rejects);
    m_pushdown_checks = m_pushdown_rejects = 0;
  }
  return rejected;
}

bool VectorizedHashJoinIterator::CanPushRuntimeFilter() const {
  if (m_join_conditions.empty() || m_probe_input_tables.tables().size() != 1) return false;

  TABLE *probe = m_probe_input_tables.tables()[0].table;
  for (const auto &condition : m_join_conditions) {
    const auto *eq = condition.join_condition();
    if (!eq || eq->functype() != Item_func::EQ_FUNC || eq->argument_count() != 2) return false;

    Item *left = eq->arguments()[0]->real_item();
    Item *right = eq->arguments()[1]->real_item();
    if (left->type() != Item::FIELD_ITEM || right->type() != Item::FIELD_ITEM) return false;

    Field *a = down_cast<Item_field *>(left)->field;
    Field *b = down_cast<Item_field *>(right)->field;
    if (!a || !b || (a->table == probe) == (b->table == probe)) return false;

    DirectJoinKeyPart part;
    if (!DirectJoinKeyFieldsCompatible(a, b) || !BuildDirectJoinKeyPart(a, &part)) return false;
  }
  return true;
}

bool VectorizedHashJoinIterator::HashDirectKey(const std::pmr::vector<ColumnChunk> &columns, size_t row, uint64_t *hash,
                                               JoinKeyResult *result) const {
  if (!m_direct_key) return false;
  // A filtered scan hands the callback the same ColumnChunk vector for the
  // whole batch; resolve each key field to its chunk once instead of scanning
  // the column list per row.
  if (m_filter_columns_owner != static_cast<const void *>(columns.data()) || m_filter_columns_count != columns.size()) {
    m_filter_columns_owner = columns.data();
    m_filter_columns_count = columns.size();
    for (size_t i = 0; i < kMaxDirectJoinKeyParts; ++i) m_filter_direct_chunks[i] = nullptr;

    m_filter_direct_valid = true;
    for (size_t i = 0; i < m_direct_key_parts_count; ++i) {
      const DirectKeyPart &part = m_direct_key_parts[i];
      const Field *field = part.probe_chunk ? part.probe_chunk->source_field() : nullptr;
      for (const ColumnChunk &candidate : columns) {
        if (field != nullptr && candidate.valid() && candidate.table() == field->table &&
            candidate.field_index() == field->field_index() && DirectJoinKeyChunkCompatible(candidate, part)) {
          m_filter_direct_chunks[i] = &candidate;
          break;
        }
      }
      if (m_filter_direct_chunks[i] == nullptr) m_filter_direct_valid = false;
    }
  }
  if (!m_filter_direct_valid) return false;

  uint8_t canonical[kMaxDirectJoinKeyParts * kDirectJoinKeyCanonicalBytes];
  size_t canonical_len{0};
  for (size_t i = 0; i < m_direct_key_parts_count; ++i) {
    const DirectKeyPart &part = m_direct_key_parts[i];
    const ColumnChunk *chunk = m_filter_direct_chunks[i];
    if (row >= chunk->size()) return false;

    uint64_t value{0};
    const DirectJoinKeyStatus status = DecodeJoinSlot(*chunk, row, part, &value);
    if (status == DirectJoinKeyStatus::ERROR) {
      *result = JoinKeyResult::ERROR;
      return true;
    }

    if (status == DirectJoinKeyStatus::NULL_KEY) {
      *result = JoinKeyResult::NULL_KEY;
      return true;
    }
    if (m_direct_key_parts_count == 1) {
      *hash = HashSingleDirectKey(part, value);
      *result = JoinKeyResult::OK;
      return true;
    }
    canonical_len += EncodeDirectJoinKeyCanonical(part, value, canonical + canonical_len);
  }
  *hash = HashCanonicalDirectJoinKey(canonical, canonical_len);
  *result = JoinKeyResult::OK;
  return true;
}

int VectorizedHashJoinIterator::FilterScanRow(void *owner, const std::pmr::vector<ColumnChunk> &columns, size_t row) {
  auto *join = static_cast<VectorizedHashJoinIterator *>(owner);
  if ((row & kCancellationCheckMask) == 0 && join->CheckCancelled()) return -1;
  if (!join->m_bloom_active || join->m_bloom_pushdown_disabled) return 1;

  uint64_t hash{0};
  JoinKeyResult key{JoinKeyResult::ERROR};
  if (join->HashDirectKey(columns, row, &hash, &key)) {
    if (key == JoinKeyResult::ERROR) return -1;
    if (key == JoinKeyResult::NULL_KEY) return 1;
  } else {
    // Fixed-width numeric/date/decimal equality keys use the canonical path.
    if (!join->BuildDirectJoinKey(columns, row, &key)) return 1;
    if (key == JoinKeyResult::ERROR) return -1;
    if (key == JoinKeyResult::NULL_KEY) return 1;
    hash = join->HashJoinKeyBuffer();
  }

  const bool rejected = join->RejectRuntimeHash(hash);
  if (rejected) ++join->m_stats.bloom_scan_rejects;
  return rejected ? 0 : 1;
}

// Batch form of FilterScanRow. The single fixed-width direct key is the common
// pushdown shape: resolve its column once per batch and keep the bloom/sampling
// counters in locals, flushing at batch end or when a decision is due.
int VectorizedHashJoinIterator::FilterScanBatch(void *owner, const std::pmr::vector<ColumnChunk> &columns, size_t rows,
                                                std::pmr::vector<uint32_t> &selection) {
  auto *join = static_cast<VectorizedHashJoinIterator *>(owner);
  selection.clear();
  if (!join->m_bloom_active || join->m_bloom_pushdown_disabled) {
    for (size_t row = 0; row < rows; ++row) selection.push_back(static_cast<uint32_t>(row));
    return 0;
  }

  const DirectKeyPart *part{nullptr};
  const ColumnChunk *key_chunk{nullptr};
  if (join->m_direct_key && join->m_direct_key_parts_count == 1) {
    const DirectKeyPart &candidate_part = join->m_direct_key_parts[0];
    const Field *field = candidate_part.probe_chunk ? candidate_part.probe_chunk->source_field() : nullptr;
    if (field != nullptr) {
      for (const ColumnChunk &candidate : columns) {
        if (candidate.valid() && candidate.table() == field->table && candidate.field_index() == field->field_index() &&
            candidate.width() == candidate_part.width) {
          key_chunk = &candidate;
          part = &candidate_part;
          break;
        }
      }
    }
  }
  if (key_chunk == nullptr) {
    for (size_t row = 0; row < rows; ++row) {
      const int keep = FilterScanRow(owner, columns, row);
      if (keep < 0) return -1;
      if (keep) selection.push_back(static_cast<uint32_t>(row));
    }
    return 0;
  }

  auto &stats = join->m_stats;
  size_t checks = stats.bloom_checks;
  size_t rejects = stats.bloom_rejects;
  size_t pushdown_checks = join->m_pushdown_checks;
  size_t pushdown_rejects = join->m_pushdown_rejects;
  size_t scan_rejects = 0;
  const auto flush = [&] {
    stats.bloom_checks = checks;
    stats.bloom_rejects = rejects;
    join->m_pushdown_checks = pushdown_checks;
    join->m_pushdown_rejects = pushdown_rejects;
    stats.bloom_scan_rejects += scan_rejects;
    scan_rejects = 0;
  };

  if (part->field_type == MYSQL_TYPE_LONG && part->width == sizeof(int32_t)) {
    const uchar *base = key_chunk->data_fast(0);
    const uint8_t *null_mask = key_chunk->null_mask_data();
    const uint64_t seed = kDirectJoinHashSeed ^ (static_cast<uint64_t>(part->type) * 0xbf58476d1ce4e5b9ULL);
    for (size_t row = 0; row < rows; ++row) {
      if ((row & kCancellationCheckMask) == 0 && join->CheckCancelled()) {
        flush();
        return -1;
      }

      if ((null_mask[row >> 3] >> (row & 7)) & 1) {
        selection.push_back(static_cast<uint32_t>(row));
        continue;
      }

      int32_t raw;
      std::memcpy(&raw, base + row * sizeof(int32_t), sizeof(raw));
      uint64_t mixed = static_cast<uint64_t>(static_cast<int64_t>(raw)) ^ seed;
      mixed ^= mixed >> 30;
      mixed *= 0xbf58476d1ce4e5b9ULL;
      mixed ^= mixed >> 27;
      mixed *= 0x94d049bb133111ebULL;
      const uint64_t hash = mixed ^ (mixed >> 31);

      ++checks;
      const bool rejected = !join->m_bloom.may_contain(hash);
      if (rejected) ++rejects;

      bool reassessed{false};
      if (checks == kBloomFirstSampleRows || (checks % kBloomResampleRows) == 0) {
        flush();
        join->ReassessRuntimeFilter();
        reassessed = true;
      }
      ++pushdown_checks;
      pushdown_rejects += rejected;
      if (pushdown_checks == kBloomFirstSampleRows) {
        flush();
        join->m_bloom_pushdown_disabled = !RuntimeBloomPolicy::scan_pushdown_after_sample(
            !join->m_bloom_pushdown_disabled, pushdown_checks, pushdown_rejects);
        pushdown_checks = pushdown_rejects = 0;
      }

      if (rejected)
        ++scan_rejects;
      else
        selection.push_back(static_cast<uint32_t>(row));

      if (reassessed && !join->m_bloom_active) {
        flush();
        for (size_t rest = row + 1; rest < rows; ++rest) selection.push_back(static_cast<uint32_t>(rest));
        return 0;
      }
      if (join->m_bloom_pushdown_disabled) {
        flush();
        for (size_t rest = row + 1; rest < rows; ++rest) selection.push_back(static_cast<uint32_t>(rest));
        return 0;
      }
    }
    flush();
    return 0;
  }

  for (size_t row = 0; row < rows; ++row) {
    if ((row & kCancellationCheckMask) == 0 && join->CheckCancelled()) {
      flush();
      return -1;
    }

    uint64_t value{0};
    const DirectJoinKeyStatus status = DecodeJoinSlot(*key_chunk, row, *part, &value);
    if (status == DirectJoinKeyStatus::ERROR) {
      flush();
      return -1;
    }
    if (status == DirectJoinKeyStatus::NULL_KEY) {
      selection.push_back(static_cast<uint32_t>(row));
      continue;
    }

    const uint64_t hash = HashSingleDirectKey(*part, value);
    ++checks;
    const bool rejected = !join->m_bloom.may_contain(hash);
    if (rejected) ++rejects;

    bool reassessed{false};
    if (checks == kBloomFirstSampleRows || (checks % kBloomResampleRows) == 0) {
      flush();
      join->ReassessRuntimeFilter();
      reassessed = true;
    }
    ++pushdown_checks;
    pushdown_rejects += rejected;
    if (pushdown_checks == kBloomFirstSampleRows) {
      flush();
      join->m_bloom_pushdown_disabled = !RuntimeBloomPolicy::scan_pushdown_after_sample(
          !join->m_bloom_pushdown_disabled, pushdown_checks, pushdown_rejects);
      pushdown_checks = pushdown_rejects = 0;
    }

    if (rejected)
      ++scan_rejects;
    else
      selection.push_back(static_cast<uint32_t>(row));

    if (reassessed && !join->m_bloom_active) {
      flush();
      for (size_t rest = row + 1; rest < rows; ++rest) selection.push_back(static_cast<uint32_t>(rest));
      return 0;
    }
    if (join->m_bloom_pushdown_disabled) {
      flush();
      for (size_t rest = row + 1; rest < rows; ++rest) selection.push_back(static_cast<uint32_t>(rest));
      return 0;
    }
  }
  flush();
  return 0;
}

size_t VectorizedHashJoinIterator::SpillPartitionIndex(uint64_t hash, size_t depth) const {
  // Partition on high bits, bucket on low bits; each level consumes the next nibble.
  const unsigned shift = depth == 0 ? kSpillHashBitOffset
                                    : kSpillHashBitOffset + m_initial_spill_bits +
                                          static_cast<unsigned>(kSpillPartitionBits * (depth - 1));
  const size_t fanout = depth == 0 ? m_initial_spill_fanout : kSpillFanout;
  return static_cast<size_t>((hash >> shift) & (fanout - 1));
}

bool VectorizedHashJoinIterator::SpillBuildRange(size_t first_row, size_t row_count) {
  for (size_t i = first_row; i < first_row + row_count; ++i) {
    const JoinKeyResult key_result = BuildJoinKey(m_build_columns, i, m_build_input_tables);
    if (key_result == JoinKeyResult::ERROR) return true;
    // A NULL join key can never match, so it need not be partitioned at all.
    if (key_result == JoinKeyResult::NULL_KEY) continue;

    const uint64_t hash = HashJoinKeyBuffer();
    const size_t partition = SpillPartitionIndex(hash, 0);

    SpillFile *target = EnsureSpillFile(&m_build_partitions[partition]);
    if (target == nullptr || WriteSpillRow(target, m_build_columns, i)) return true;
  }
  return false;
}

bool VectorizedHashJoinIterator::BeginBuildSpill(size_t buffered_rows) {
  // Size the first radix from the measured width; freezing it here keeps pairs intact.
  const double rows = std::max(1.0, static_cast<double>(buffered_rows));
  const double estimated_bytes = static_cast<double>(m_build_memory.used()) / rows *
                                 std::max(m_estimated_build_rows, rows * kCapacityGrowthFactor);
  m_initial_spill_fanout = ResMgmt::initial_spill_fanout(estimated_bytes, m_max_memory_available);
  m_initial_spill_bits = 0;
  for (size_t n = m_initial_spill_fanout; n > 1; n >>= 1) ++m_initial_spill_bits;

  m_spilled = true;
  ++m_stats.build_memory_limit_hits;

  // Null-complemented build image, built once for the whole spill.
  if (BuildSpillZeroBuildRow()) return true;

  if (SpillBuildRange(0, buffered_rows)) return true;

  // Every build row now lives in a partition; release the in-memory table.
  decltype(m_hash_buckets)(&m_build_memory).swap(m_hash_buckets);
  decltype(m_hash_slots)(&m_build_memory).swap(m_hash_slots);
  decltype(m_hash_key_arena)(&m_build_memory).swap(m_hash_key_arena);
  m_hash_table_size = 0;
  return false;
}

// Drains the probe input in order; the recorded ordinal restores probe order.
bool VectorizedHashJoinIterator::PartitionProbeInput() {
  DBUG_SIGNAL_WAIT_FOR(thd(), "rapid_pause_hash_spill", "rapid_hash_spill_ready", "rapid_hash_spill_continue");
  DBUG_SIGNAL_WAIT_FOR(thd(), "rapid_reservation_hold_a", "rapid_reservation_a_ready", "rapid_reservation_continue_a");
  DBUG_SIGNAL_WAIT_FOR(thd(), "rapid_reservation_hold_b", "rapid_reservation_b_ready", "rapid_reservation_continue_b");
  if (CheckCancelled()) return true;
  m_probe_ordinal_counter = 0;

  for (;;) {
    if (CheckCancelled()) return true;
    const int result = ReadProbeBatch();
    if (result == -1) break;  // clean EOF
    if (result != 0) return true;

    for (size_t row = 0; row < m_curr_probe_size; ++row) {
      if ((row & kCancellationCheckMask) == 0 && CheckCancelled()) return true;
      const uint64_t ordinal = m_probe_ordinal_counter++;
      ++m_stats.probe_rows;

      const JoinKeyResult key_result = BuildJoinKey(m_probe_columns, row, m_probe_input_tables);
      if (key_result == JoinKeyResult::ERROR) return true;

      SpillFile *target{nullptr};
      if (key_result == JoinKeyResult::NULL_KEY) {
        // Never matches; OUTER/ANTI still owe an output at this ordinal.
        if (m_join_type != JoinType::OUTER && m_join_type != JoinType::ANTI) continue;

        target = EnsureSpillFile(&m_unmatched_run);
        if (target == nullptr) return true;
      } else {
        const uint64_t hash = HashJoinKeyBuffer();
        const size_t partition = SpillPartitionIndex(hash, 0);

        target = EnsureSpillFile(&m_probe_partitions[partition]);
        if (target == nullptr) return true;
      }

      if (WriteSpillProbeRecord(target, ordinal, target == m_unmatched_run.get(), m_probe_columns, row)) return true;
    }
    m_curr_probe_size = 0;
  }
  return false;
}

VectorizedHashJoinIterator::SpillFile *VectorizedHashJoinIterator::NewOutputRun() {
  auto run = CreateSpillFile();
  if (!run || !run->valid()) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join could not create a spill file");
    return nullptr;
  }
  if (AllocateJoinAux([&] { m_output_runs.push_back(std::move(run)); })) return nullptr;
  return m_output_runs.back().get();
}

// Joins one build/probe pair in memory; a pair that still does not fit is split
// again on the next hash nibble, up to kMaxSpillDepth.
int VectorizedHashJoinIterator::ProcessPartitionPair(SpillFile *build_file, SpillFile *probe_file, size_t depth) {
  if (probe_file == nullptr || probe_file->records == 0) return 0;  // nothing can match
  if (build_file == nullptr || build_file->records == 0) {
    // No build rows: only OUTER/ANTI produce anything, and NextProbeOutput()
    // handles that once the (empty) table is in place.
    if (m_join_type != JoinType::OUTER && m_join_type != JoinType::ANTI) return 0;
  }

  if (ResetHashTable(build_file != nullptr ? static_cast<double>(build_file->records) : 0.0)) {
    ReportBuildMemoryLimit();  // sets the error; returning 1 alone would leave none
    return 1;
  }

  // load the build partition
  size_t build_rows{0};
  bool build_overflowed{false};
  {
    for (auto &chunk : m_build_columns) chunk.clear();
    if (build_file != nullptr) {
      if (build_file->RewindForRead()) return 1;
      for (;;) {
        m_build_capacity_exceeded = false;
        if (EnsureBuildCapacity(build_rows + 1)) {
          if (!m_build_capacity_exceeded) return 1;
          build_overflowed = true;
          break;
        }
        bool eof{false};
        if (ReadSpillRow(build_file, m_build_columns, &eof)) return 1;
        if (eof) break;
        bool overflowed{false};
        if (IndexBuildRow(build_rows, &overflowed, nullptr)) return 1;
        if (overflowed) {
          build_overflowed = true;
          break;
        }
        ++build_rows;
      }
    }
  }

  if (build_overflowed) {
    if (depth + 1 >= kMaxSpillDepth) {
      // Re-splitting cannot split one key; consume the build side in blocks.
      return ProcessPartitionPairBlockwise(build_file, probe_file);
    }
    return RepartitionAndProcess(build_file, probe_file, depth + 1);
  }

  return StreamProbePartition(probe_file);
}

bool VectorizedHashJoinIterator::ReadProbePartitionBatch(SpillFile *probe_file) {
  for (auto &chunk : m_probe_columns) chunk.clear();
  m_probe_ordinals.clear();
  m_curr_probe_size = 0;

  for (size_t i = 0; i < m_batch_size; ++i) {
    uint64_t ordinal{0};
    size_t read{0};
    if (ReadSpillRaw(probe_file, &ordinal, sizeof(ordinal), &read)) return true;
    if (read == 0 && probe_file->file.at_eof()) break;
    if (read != sizeof(ordinal)) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
      return true;
    }

    bool eof{false};
    if (ReadSpillRow(probe_file, m_probe_columns, &eof)) return true;

    if (eof) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
      return true;
    }
    if (AllocateJoinAux([&] { m_probe_ordinals.push_back(ordinal); })) return true;
    ++m_curr_probe_size;
  }
  return false;
}

int VectorizedHashJoinIterator::WriteOutputRecord(SpillFile *output, uint64_t ordinal, bool null_complemented,
                                                  size_t probe_row_idx, size_t build_row_idx) {
  if (EnsureSpillBuffer(sizeof(ordinal) + sizeof(uint8_t))) return 1;
  size_t offset{0};
  std::memcpy(m_spill_row_buffer.data(), &ordinal, sizeof(ordinal));
  offset += sizeof(ordinal);
  m_spill_row_buffer[offset++] = null_complemented ? 1 : 0;

  if (AppendSerializedRow(m_probe_columns, probe_row_idx, &offset)) return 1;

  if (null_complemented) {
    const size_t build_bytes = m_spill_zero_build.size();
    if (EnsureSpillBuffer(offset + build_bytes)) return 1;
    if (build_bytes != 0) {
      std::memcpy(m_spill_row_buffer.data() + offset, m_spill_zero_build.data(), build_bytes);
      offset += build_bytes;
    }
  } else if (AppendSerializedRow(m_build_columns, build_row_idx, &offset)) {
    return 1;
  }

  if (WriteSpillRaw(output, m_spill_row_buffer.data(), offset)) return 1;

  const size_t written_rows = null_complemented ? 1 : 2;
  output->records += written_rows;
  m_spill_rows += written_rows;

  for (size_t i = 0; i < written_rows; ++i) RapidMonitor::rapid_counter_vectorized_hash_join_spill_row();
  return 0;
}

// Joins the probe partition against the resident build rows, appending to this
// call's own run.
int VectorizedHashJoinIterator::StreamProbePartition(SpillFile *probe_file, SpillFile *in_flags, SpillFile *out_flags,
                                                     JoinType logical_type) {
  // Rows enter the run in probe order, so it is ordinal-ascending; the run is
  // created on the first output, so an empty pass leaves no empty run behind.
  SpillFile *output{nullptr};
  const bool track_matches = (out_flags != nullptr);

  if (probe_file->RewindForRead() || (in_flags != nullptr && in_flags->RewindForRead())) return 1;

  for (;;) {
    if (ReadProbePartitionBatch(probe_file)) return 1;
    if (m_curr_probe_size == 0) break;

    if (track_matches) {
      if (AllocateJoinAux([&] { m_block_prev_flags.assign(m_curr_probe_size, 0); })) return 1;
      // The flag stream is written in partition order by the previous pass and
      // read back in the same order here, so the byte counts line up exactly.
      size_t read = m_curr_probe_size;
      if (in_flags && ReadSpillRaw(in_flags, m_block_prev_flags.data(), m_curr_probe_size, &read)) return 1;
      if (read != m_curr_probe_size) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
        return 1;
      }
      if (AllocateJoinAux([&] { m_block_matched.assign(m_curr_probe_size, 0); })) return 1;
    }

    ResetProbeCursor();

    for (;;) {
      OutputRow out;
      const int rc = NextProbeOutput(&out);
      if (rc == -1) break;  // batch exhausted
      if (rc != 0) return rc;

      bool emit{true};
      if (track_matches) {
        // NextProbeOutput() ran as INNER, so this is a raw match: decide per type.
        const bool matched_earlier = m_block_prev_flags[out.probe_row_idx] != 0;
        switch (logical_type) {
          case JoinType::ANTI:
            // A match means this row produces nothing at all; the unmatched
            // pass at the end emits the rows that never matched.
            emit = false;
            break;
          case JoinType::SEMI:
            // Exactly one row per matching probe row, no matter how many
            // blocks or build rows it matches.
            emit = !matched_earlier && m_block_matched[out.probe_row_idx] == 0;
            break;
          default:
            break;  // INNER and OUTER emit every match
        }
        m_block_matched[out.probe_row_idx] = 1;
      }
      if (!emit) {
        --m_stats.output_rows;  // NextProbeOutput() counted a row we do not emit
        continue;
      }

      if (output == nullptr) {
        output = NewOutputRun();
        if (output == nullptr) return 1;
      }
      if (WriteOutputRecord(output, m_probe_ordinals[out.probe_row_idx], out.is_null_complemented, out.probe_row_idx,
                            out.build_row_idx))
        return 1;
    }

    if (track_matches) {
      for (size_t row = 0; row < m_curr_probe_size; ++row) {
        m_block_prev_flags[row] = static_cast<uint8_t>(m_block_prev_flags[row] | m_block_matched[row]);
      }
      if (WriteSpillRaw(out_flags, m_block_prev_flags.data(), m_curr_probe_size)) return 1;
    }
  }
  return 0;
}

int VectorizedHashJoinIterator::EmitUnmatchedProbeRows(SpillFile *probe_file, SpillFile *flags) {
  if (probe_file->RewindForRead() || (flags != nullptr && flags->RewindForRead())) return 1;

  SpillFile *output{nullptr};
  for (;;) {
    if (ReadProbePartitionBatch(probe_file)) return 1;
    if (m_curr_probe_size == 0) break;

    if (AllocateJoinAux([&] { m_block_prev_flags.assign(m_curr_probe_size, 0); })) return 1;
    size_t read = m_curr_probe_size;
    if (flags && ReadSpillRaw(flags, m_block_prev_flags.data(), m_curr_probe_size, &read)) return 1;
    if (read != m_curr_probe_size) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
      return 1;
    }

    for (size_t row = 0; row < m_curr_probe_size; ++row) {
      if (m_block_prev_flags[row] != 0) continue;
      if (output == nullptr) {
        output = NewOutputRun();
        if (output == nullptr) return 1;
      }
      ++m_stats.output_rows;
      if (WriteOutputRecord(output, m_probe_ordinals[row], /*null_complemented=*/true, row, 0)) return 1;
    }
  }
  return 0;
}

// Finishes a pair that re-splitting cannot break up: the build side is consumed
// in memory-sized blocks, and one byte per probe row carries "matched somewhere"
// between blocks so OUTER/SEMI/ANTI stay correct.
int VectorizedHashJoinIterator::ProcessPartitionPairBlockwise(SpillFile *build_file, SpillFile *probe_file) {
  if (build_file == nullptr || build_file->records == 0) return 0;  // nothing can match
  if (probe_file == nullptr || probe_file->records == 0) return 0;

  ++m_stats.build_memory_limit_hits;
  if (build_file->RewindForRead()) return 1;

  const JoinType logical_type = m_join_type;

  // A block only knows "these rows match", so probe as INNER and restore the type.
  struct JoinTypeRestorer {
    VectorizedHashJoinIterator *self;
    JoinType saved;

    ~JoinTypeRestorer() { self->m_join_type = saved; }
  } restorer{this, logical_type};

  m_join_type = JoinType::INNER;

  const bool needs_flags = (logical_type != JoinType::INNER);
  std::unique_ptr<SpillFile> matched_flags;

  for (;;) {
    if (ResetHashTable(static_cast<double>(build_file->records))) {
      ReportBuildMemoryLimit();
      return 1;
    }
    for (auto &chunk : m_build_columns) chunk.clear();

    size_t build_rows{0};
    bool exhausted{false};
    for (;;) {
      // Where this row starts, so a row that does not fit in the current block
      // can be re-read as the first row of the next one.
      const uint64_t row_pos = build_file->file.tell();

      m_build_capacity_exceeded = false;
      if (EnsureBuildCapacity(build_rows + 1)) {
        if (!m_build_capacity_exceeded) return 1;
        break;  // nothing was read, so the file already points at this row
      }

      bool eof{false};
      if (ReadSpillRow(build_file, m_build_columns, &eof)) return 1;
      if (eof) {
        exhausted = true;
        break;
      }

      bool overflowed{false};
      if (IndexBuildRow(build_rows, &overflowed, nullptr)) return 1;
      if (overflowed) {
        if (build_file->file.seek(row_pos)) {
          my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join could not position a spill file");
          return 1;
        }
        break;
      }
      ++build_rows;
    }

    if (build_rows == 0) {
      if (exhausted) break;
      // Not even one build row fits: no amount of blocking helps.
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
               "Rapid hash join could not fit a single build row in the join buffer; raise join_buffer_size");
      return 1;
    }

    std::unique_ptr<SpillFile> next_flags;
    if (needs_flags && EnsureSpillFile(&next_flags) == nullptr) return 1;

    const int rc = StreamProbePartition(probe_file, matched_flags.get(), next_flags.get(), logical_type);
    if (rc != 0) return rc;
    if (needs_flags) matched_flags = std::move(next_flags);
    if (exhausted) break;
  }

  if (logical_type == JoinType::OUTER || logical_type == JoinType::ANTI) {
    return EmitUnmatchedProbeRows(probe_file, matched_flags.get());
  }
  return 0;
}

// Splits a skewed pair on the next hash nibble; memory stays at one row.
int VectorizedHashJoinIterator::RepartitionAndProcess(SpillFile *build_file, SpillFile *probe_file, size_t depth) {
  ++m_stats.build_memory_limit_hits;
  std::array<std::unique_ptr<SpillFile>, kSpillFanout> child_build;
  std::array<std::unique_ptr<SpillFile>, kSpillFanout> child_probe;

  if (build_file != nullptr && build_file->records > 0) {
    if (build_file->RewindForRead()) return 1;

    for (;;) {
      for (auto &chunk : m_build_columns) chunk.clear();
      bool eof{false};
      if (ReadSpillRow(build_file, m_build_columns, &eof)) return 1;
      if (eof) break;

      const JoinKeyResult key_result = BuildJoinKey(m_build_columns, 0, m_build_input_tables);
      if (key_result == JoinKeyResult::ERROR) return 1;
      if (key_result == JoinKeyResult::NULL_KEY) continue;

      const uint64_t hash = HashJoinKeyBuffer();
      SpillFile *dest = EnsureSpillFile(&child_build[SpillPartitionIndex(hash, depth)]);
      if (dest == nullptr || WriteSpillRow(dest, m_build_columns, 0)) return 1;
    }
  }

  if (probe_file->RewindForRead()) return 1;
  for (;;) {
    uint64_t ordinal{0};
    size_t read{0};
    if (ReadSpillRaw(probe_file, &ordinal, sizeof(ordinal), &read)) return 1;
    if (read == 0 && probe_file->file.at_eof()) break;
    if (read != sizeof(ordinal)) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
      return 1;
    }

    for (auto &chunk : m_probe_columns) chunk.clear();

    bool eof{false};
    if (ReadSpillRow(probe_file, m_probe_columns, &eof) || eof) return 1;

    const JoinKeyResult key_result = BuildJoinKey(m_probe_columns, 0, m_probe_input_tables);
    if (key_result == JoinKeyResult::ERROR) return 1;
    if (key_result == JoinKeyResult::NULL_KEY) continue;  // already routed to the unmatched run

    const uint64_t hash = HashJoinKeyBuffer();
    SpillFile *dest = EnsureSpillFile(&child_probe[SpillPartitionIndex(hash, depth)]);
    if (dest == nullptr || WriteSpillRaw(dest, &ordinal, sizeof(ordinal))) return 1;
    if (WriteSpillRow(dest, m_probe_columns, 0)) return 1;
  }

  for (size_t i = 0; i < kSpillFanout; ++i) {
    const int rc = ProcessPartitionPair(child_build[i].get(), child_probe[i].get(), depth);
    if (rc != 0) return rc;
    child_build[i].reset();
    child_probe[i].reset();
  }
  return 0;
}

int VectorizedHashJoinIterator::RunSpilledJoin() {
  m_unordered_spill = !m_preserve_probe_order;
  if (PartitionProbeInput()) return 1;
  if (ProcessSpilledPartitions() != 0) return 1;
  return 0;
}

int VectorizedHashJoinIterator::ProcessSpilledPartitions() {
  for (size_t i = 0; i < kSpillFanout; ++i) {
    if (m_probe_partitions[i] == nullptr) {
      m_build_partitions[i].reset();
      continue;
    }
    const int rc = ProcessPartitionPair(m_build_partitions[i].get(), m_probe_partitions[i].get(), 0);
    if (rc != 0) return rc;
    m_build_partitions[i].reset();
    m_probe_partitions[i].reset();
  }

  m_merge_heads.clear();
  if (m_unordered_spill) {
    // Unordered joins consume each partition run sequentially, no ordinal merge.
    for (auto &run : m_output_runs) {
      if (run != nullptr && run->RewindForRead()) return 1;
    }
    if (m_unmatched_run != nullptr && m_unmatched_run->RewindForRead()) return 1;
    m_unordered_run_index = 0;
    m_unordered_run = nullptr;
  } else {
    // Every run is ordinal-sorted because probe rows entered their partition in
    // probe order, so a k-way merge over them yields the original probe order.
    for (auto &run : m_output_runs) {
      if (run == nullptr) continue;
      if (run->RewindForRead()) return 1;
      if (AllocateJoinAux([&] { m_merge_heads.push_back(MergeHead{false, 0, false, run.get()}); })) return 1;
    }
    if (m_unmatched_run != nullptr) {
      if (m_unmatched_run->RewindForRead()) return 1;
      if (AllocateJoinAux([&] { m_merge_heads.push_back(MergeHead{false, 0, false, m_unmatched_run.get()}); }))
        return 1;
    }

    for (MergeHead &head : m_merge_heads) {
      if (RefillMergeHead(&head)) return 1;
    }
  }

  // Scratch rows must mirror each side's write layout, or the stream desynchronises.
  if (InitializeColumnChunks(m_probe_input_tables, m_merge_probe_row, 1, false, m_probe_row_image) ||
      InitializeColumnChunks(m_build_input_tables, m_merge_build_row, 1, false, m_build_row_image))
    return 1;

  m_spill_output_ready = true;
  return 0;
}

bool VectorizedHashJoinIterator::RefillMergeHead(MergeHead *head) {
  if (CheckCancelled()) return true;

  head->valid = false;
  uint64_t ordinal{0};
  size_t read{0};

  if (ReadSpillRaw(head->run, &ordinal, sizeof(ordinal), &read)) return true;
  if (read == 0 && head->run->file.at_eof()) return false;  // run exhausted
  if (read != sizeof(ordinal)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
    return true;
  }

  uint8_t null_complemented{0};
  if (ReadSpillRaw(head->run, &null_complemented, sizeof(null_complemented), &read)) return true;
  if (read != sizeof(null_complemented)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
    return true;
  }

  head->ordinal = ordinal;
  head->null_complemented = null_complemented != 0;
  head->valid = true;
  return false;
}

int VectorizedHashJoinIterator::NextMergedOutput(bool *have_row, bool *null_complemented, bool materialize) {
  *have_row = false;
  if (null_complemented != nullptr) *null_complemented = false;
  if (m_unordered_spill) return NextUnorderedOutput(have_row, null_complemented, materialize);

  MergeHead *winner{nullptr};
  size_t visited{0};
  for (MergeHead &head : m_merge_heads) {
    if ((visited++ & kCancellationCheckMask) == 0 && CheckCancelled()) return 1;
    if (!head.valid) continue;
    if (winner == nullptr || head.ordinal < winner->ordinal) winner = &head;
  }

  if (winner == nullptr) return 0;  // all runs drained

  for (auto &chunk : m_merge_probe_row) chunk.clear();
  for (auto &chunk : m_merge_build_row) chunk.clear();

  bool eof{false};
  if (ReadSpillRow(winner->run, m_merge_probe_row, &eof) || eof) return 1;
  if (ReadSpillRow(winner->run, m_merge_build_row, &eof) || eof) return 1;

  if (null_complemented != nullptr) *null_complemented = winner->null_complemented;

  if (materialize) {
    if (LoadRowFromColumnChunks(m_merge_probe_row, 0, m_probe_input_tables)) return 1;
    ++m_stats.output_row_materializations;
    if (winner->null_complemented) {
      m_build_input->SetNullRowFlag(true);
    } else {
      if (LoadRowFromColumnChunks(m_merge_build_row, 0, m_build_input_tables)) return 1;
      ++m_stats.output_row_materializations;
      m_build_input->SetNullRowFlag(false);
    }
  }

  if (RefillMergeHead(winner)) return 1;
  *have_row = true;
  return 0;
}

int VectorizedHashJoinIterator::NextUnorderedOutput(bool *have_row, bool *null_complemented, bool materialize) {
  *have_row = false;
  if (null_complemented != nullptr) *null_complemented = false;

  for (;;) {
    if (m_unordered_run == nullptr) {
      SpillFile *next{nullptr};
      if (m_unordered_run_index < m_output_runs.size()) {
        next = m_output_runs[m_unordered_run_index++].get();
      } else if (m_unordered_run_index == m_output_runs.size() && m_unmatched_run != nullptr) {
        next = m_unmatched_run.get();
        ++m_unordered_run_index;
      } else {
        return 0;
      }
      if (next == nullptr) continue;
      m_unordered_run = next;
    }

    uint64_t ordinal{0};
    size_t read{0};
    if (ReadSpillRaw(m_unordered_run, &ordinal, sizeof(ordinal), &read)) return 1;
    if (read == 0 && m_unordered_run->file.at_eof()) {
      m_unordered_run = nullptr;
      continue;
    }
    if (read != sizeof(ordinal)) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
      return 1;
    }

    uint8_t marker{0};
    if (ReadSpillRaw(m_unordered_run, &marker, sizeof(marker), &read)) return 1;
    if (read != sizeof(marker)) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join read a truncated spill record");
      return 1;
    }

    for (auto &chunk : m_merge_probe_row) chunk.clear();
    for (auto &chunk : m_merge_build_row) chunk.clear();

    bool eof{false};
    if (ReadSpillRow(m_unordered_run, m_merge_probe_row, &eof) || eof) return 1;
    if (ReadSpillRow(m_unordered_run, m_merge_build_row, &eof) || eof) return 1;

    const bool null_complemented_row = marker != 0;
    if (null_complemented != nullptr) *null_complemented = null_complemented_row;
    if (materialize) {
      if (LoadRowFromColumnChunks(m_merge_probe_row, 0, m_probe_input_tables)) return 1;
      ++m_stats.output_row_materializations;
      if (null_complemented_row) {
        m_build_input->SetNullRowFlag(true);
      } else {
        if (LoadRowFromColumnChunks(m_merge_build_row, 0, m_build_input_tables)) return 1;
        ++m_stats.output_row_materializations;
        m_build_input->SetNullRowFlag(false);
      }
    }
    *have_row = true;
    return 0;
  }
}

bool VectorizedHashJoinIterator::ReadBuildBatch(size_t anti_column, std::pmr::vector<uint8_t> &seen) {
  m_curr_build_size = 0;
  // Ask for a larger grant while there is still room to finish this batch.
  MaybeGrowBuildBudget();

  if (m_build_batch_input != nullptr) {
    while (m_pending_build_rows == 0) {
      for (ColumnChunk &chunk : m_build_batch_columns) chunk.clear();
      size_t rows{0};
      const int result =
          m_build_batch_input->ReadSelectedBatch(m_build_batch_columns, m_batch_size, rows, m_build_selection);
      if (result != 0 && result != HA_ERR_END_OF_FILE) {
        m_build_error = true;
        return false;
      }

      if (!rows) return false;
      if (!seen.empty()) {
        const auto &key = m_build_batch_columns[anti_column];
        const bool dense = m_build_selection.empty();
        if (rows > m_batch_size || (!dense && m_build_selection.size() != rows)) {
          m_build_error = true;
          return false;
        }

        if (dense) m_build_selection.resize(rows);

        size_t kept{0};
        for (size_t i = 0; i < rows; ++i) {
          const uint32_t row = dense ? i : m_build_selection[i];
          if (row >= key.size()) {
            m_build_error = true;
            return false;
          }
          if (key.nullable_fast(row)) continue;

          uint32_t value;
          std::memcpy(&value, key.data_fast(row), sizeof(value));
          // Sparse and negative keys still go through the normal hash table.
          if (value / 8 < seen.size()) {
            const uint8_t bit = 1U << (value % 8);
            if (seen[value / 8] & bit) continue;
            seen[value / 8] |= bit;
          }
          m_build_selection[kept++] = row;
        }
        m_build_selection.resize(kept);
        // A capacity refusal retries this selection without testing it again.
        rows = kept;

        if (!rows && CheckCancelled()) {
          m_build_error = true;
          return false;
        }
      }
      m_pending_build_rows = rows;
    }

    const size_t rows = m_pending_build_rows;

    const size_t existing_rows = m_build_columns.empty() ? 0 : m_build_columns.front().size();
    if (EnsureBuildCapacity(existing_rows + rows)) {
      if (!m_build_capacity_exceeded) m_build_error = true;
      return false;
    }

    if (CopyBatchColumns(m_build_batch_columns, rows, m_build_columns, m_build_selection)) {
      m_build_error = true;
      return false;
    }
    // A capacity refusal enters spill and retries with this same input batch.
    // Only retire it after the selected rows have actually been retained.
    m_pending_build_rows = 0;
    m_curr_build_size = rows;
    ++m_stats.build_batches;

    return true;
  }

  size_t existing_rows{0};
  for (const ColumnChunk &chunk : m_build_columns) {
    if (chunk.valid()) {
      existing_rows = chunk.size();
      break;
    }
  }

  if (EnsureBuildCapacity(existing_rows + m_batch_size)) {
    if (!m_build_capacity_exceeded) m_build_error = true;
    return false;
  }

  for (size_t i = 0; i < m_batch_size; ++i) {
    int result = m_build_input->Read();
    if (result == -1) break;  // EOF
    if (result != 0) {
      m_build_error = true;
      return false;  // Error from child iterator
    }

    // Extract current row to column chunks
    if (ExtractRowToColumnChunks(m_build_input_tables, m_build_columns)) {
      m_build_error = true;  // capacity exceeded / extraction error
      return false;
    }

    m_curr_build_size++;
  }

  if (m_curr_build_size > 0) ++m_stats.build_batches;
  return m_curr_build_size > 0;
}

int VectorizedHashJoinIterator::ReadProbeBatch() {
  // A paused row-mode child needs its last INPUT row back, not the last output.
  if (m_probe_resume_row != kInvalidHashSlot) {
    if (LoadRowFromColumnChunks(m_probe_columns, m_probe_resume_row, m_probe_input_tables)) return 1;
    m_probe_resume_row = kInvalidHashSlot;
  }
  m_probe_batch_filtered = false;
  m_curr_probe_size = 0;
  ResetProbeCursor();

  // Clear probe columns
  for (auto &chunk : m_probe_columns) {
    chunk.clear();
  }

  if (m_probe_batch_input != nullptr) {
    for (ColumnChunk &chunk : m_probe_batch_columns) chunk.clear();

    size_t rows{0};
    auto *scan = dynamic_cast<VectorizedTableScanIterator *>(m_probe_batch_input);
    bool pushdown = m_bloom_active && !m_bloom_pushdown_disabled && !m_spilled && scan != nullptr &&
                    scan->SupportsRuntimeFilter() && CanPushRuntimeFilter();

    DBUG_EXECUTE_IF("rapid_bloom_pushdown_disabled", { pushdown = false; });

    m_probe_selection.clear();
    const int result =
        pushdown ? scan->ReadFilteredBatch(m_probe_batch_columns, m_batch_size, rows, m_probe_selection, this,
                                           FilterScanBatch, m_probe_range.empty() ? nullptr : &m_probe_range)
                 : m_probe_batch_input->ReadSelectedBatch(m_probe_batch_columns, m_batch_size, rows, m_probe_selection);
    m_probe_batch_filtered = pushdown;

    if (result != 0 && result != HA_ERR_END_OF_FILE) return result;
    if (rows == 0) return -1;
    if (CopyBatchColumns(m_probe_batch_columns, rows, m_probe_columns, m_probe_selection)) return 1;

    m_curr_probe_size = rows;
    // A dependent lookup can return less than a transport window. Assemble
    // several such batches before launching work, without reading past EOF.
    if (!pushdown && !m_spilled && m_direct_key && !m_probe_fanout && !m_extra_condition &&
        m_batch_size > Parallel::ParallelSource::kBatchRows && result == 0) {
      while (m_curr_probe_size < m_batch_size) {
        for (auto &chunk : m_probe_batch_columns) chunk.clear();
        m_probe_selection.clear();
        rows = 0;
        const size_t room = m_batch_size - m_curr_probe_size;
        const int rc = m_probe_batch_input->ReadSelectedBatch(m_probe_batch_columns, room, rows, m_probe_selection);
        if (rc && rc != HA_ERR_END_OF_FILE) return rc;
        if (!rows) break;
        if (rows > room || CopyBatchColumns(m_probe_batch_columns, rows, m_probe_columns, m_probe_selection)) return 1;
        m_curr_probe_size += rows;
        if (rc == HA_ERR_END_OF_FILE) break;
      }
    }
    ++m_stats.probe_batches;
    if (m_anti_summary.empty()) PrepareProbeDirectKeys();
    return m_probe_fanout ? 0 : ProbeDirectBatch();
  }

  for (size_t i = 0; i < m_batch_size; ++i) {
    int result = m_probe_input->Read();
    if (result == -1) break;
    if (result != 0) return result;

    // Extract current row to column chunks
    if (ExtractRowToColumnChunks(m_probe_input_tables, m_probe_columns)) return 1;

    m_curr_probe_size++;
  }

  if (m_curr_probe_size > 0) {
    m_probe_resume_row = m_curr_probe_size - 1;
    ++m_stats.probe_batches;
    PrepareProbeDirectKeys();
  }
  return m_curr_probe_size > 0 ? 0 : -1;
}

// The published summary is immutable. A NULL operand cannot satisfy <>.
static bool AntiSummaryMatches(const std::pmr::vector<uint64_t> &summary, const ColumnChunk &keys,
                               const ColumnChunk &values, size_t row) {
  if (keys.nullable_fast(row) || values.nullable_fast(row)) return false;
  uint32_t key, value;
  std::memcpy(&key, keys.data_fast(row), sizeof(key));
  std::memcpy(&value, values.data_fast(row), sizeof(value));
  const size_t mask = summary.size() - 1;
  size_t slot = XXH64(&key, sizeof(key), 0) & mask;
  for (size_t step = 0; step < kAntiProbeLimit; ++step, slot = (slot + 1) & mask) {
    const uint64_t cell = summary[slot];
    if (!cell) break;
    if ((cell >> 32) == key) return uint32_t(cell) == UINT32_MAX || uint32_t(cell) - 1 != value;
  }
  return false;
}

// A dependent lookup can supply a dense batch but cannot be split into
// independent scans. Partition only the immutable probe batch here. Each
// worker writes the output row id at its probe ordinal; the normal gather
// can then consume any prefix, including after a Read/ReadBatch switch.
int VectorizedHashJoinIterator::ProbeDirectBatch() {
  constexpr size_t window = Parallel::ParallelSource::kBatchRows;
  const bool existence = m_join_type == JoinType::SEMI || m_join_type == JoinType::ANTI;
  const bool summary = !m_anti_summary.empty();
  if (m_spilled || m_curr_probe_size < window || m_stats.probe_rows < Parallel::ParallelScanState::kClaimRows) return 0;
  if (!summary && (!m_probe_direct_prepared || m_extra_condition || (!existence && m_join_type != JoinType::INNER) ||
                   m_hash_slots.size() < Parallel::ParallelScanState::kClaimRows || m_hash_table_size == 0))
    return 0;

  const auto isolation = ResMgmt::work_governor().mode();
  size_t lanes = std::min<size_t>(Parallel::MaxThreads(thd()), m_curr_probe_size / (window / 2));
  if (lanes < 2 || !Parallel::WorkersAllowed(isolation)) return 0;
  if (!Utils::Reserve(m_probe_matches, m_batch_size) || !Utils::Reserve(m_probe_selection, m_batch_size)) return 0;

  // Release admission at the batch boundary. In particular, a dependent
  // lookup below this join must be able to claim the next window's lanes.
  auto lease = ResMgmt::work_governor().try_acquire_parallel_workers(lanes, 2);
  if (!lease) return 0;

  lanes = lease.size();
  auto *context = thd()->opt_trace.is_started() && thd()->lex
                      ? dynamic_cast<Rapid_execution_context *>(thd()->lex->secondary_engine_execution_context())
                      : nullptr;
  std::weak_ptr<Parallel::PipelineWorkers> previous;
  if (context) previous = context->m_pipeline_workers;

  m_probe_matches.resize(m_curr_probe_size);
  m_probe_selection.resize(m_curr_probe_size);
  struct SHANNON_ALIGNAS Counts {
    size_t visited{0}, mismatches{0}, outputs{0};
    bool multiple{false};
  } counts[SHANNON_HARDWARE_WORKERS];
  const auto result = Parallel::WorkerScheduler::ScheduleParallel(
      thd(), lease, [&](size_t worker, THD *, const std::atomic<bool> &cancelled) -> const char * {
        auto &stats = counts[worker];
        const size_t begin = worker * m_curr_probe_size / lanes;
        const size_t end = (worker + 1) * m_curr_probe_size / lanes;
        for (size_t row = begin; row < end && !cancelled.load(std::memory_order_relaxed); ++row) {
          size_t &match = m_probe_matches[row].global_row;
          match = kInvalidHashSlot;
          if (summary) {
            if (AntiSummaryMatches(m_anti_summary, m_probe_columns[m_anti_key], m_probe_columns[m_anti_value], row))
              match = 0;  // Existence only. No build row is retained.
            continue;
          }
          if (m_probe_direct_states[row]) continue;

          const uint64_t hash = m_probe_direct_hashes[row];
          const Bucket &bucket = m_hash_buckets[hash & (m_hash_table_size - 1)];
          uint64_t mask = BucketTagMask(bucket, BucketTag(hash));
          size_t next = bucket.Overflow(hash);
          while (mask || next != kInvalidHashSlot) {
            const size_t index = mask ? bucket.slot[std::countr_zero(mask)] - 1 : next;
            const HashSlot &slot = m_hash_slots[index];
            if (mask)
              mask &= mask - 1;
            else
              next = slot.Next();

            ++stats.visited;
            if (slot.hash != hash || slot.key_offset != m_probe_direct_keys[row]) {
              ++stats.mismatches;
              continue;
            }
            if (match != kInvalidHashSlot) {
              stats.multiple = true;
              return nullptr;
            }
            match = slot.build_row_idx;
            if (existence || bucket.chained) break;
          }
        }
        // Build the output selection in disjoint slices. Probe ordinals
        // remain stable across a partial drain and Read/ReadBatch switches.
        for (size_t row = begin; row < end && !cancelled.load(std::memory_order_relaxed); ++row) {
          if (!summary && m_probe_direct_states[row] == 2) return "Rapid direct probe key decoding failed";
          auto &match = m_probe_matches[row];
          if ((match.global_row == kInvalidHashSlot) != (m_join_type == JoinType::ANTI)) continue;

          if (m_parallel_build && !existence) {
            match.local_row = match.global_row;
            match.columns = &BuildColumns(&match.local_row);
          }
          m_probe_selection[begin + stats.outputs++] = static_cast<uint32_t>(row);
        }
        return nullptr;
      });
  if (result != Parallel::ScheduleResult::kSuccess) return 1;
  // Nothing has been published. Replay a fan-out batch with the normal
  // resumable slot cursor and avoid speculative work on subsequent batches.
  if (std::any_of(counts, counts + lanes, [](const Counts &stats) { return stats.multiple; })) {
    m_probe_fanout = true;
    return 0;
  }

  size_t outputs = 0;
  for (size_t lane = 0; lane < lanes; ++lane) {
    const auto &stats = counts[lane];
    const size_t start = lane * m_curr_probe_size / lanes;
    if (start != outputs && stats.outputs)
      std::memmove(m_probe_selection.data() + outputs, m_probe_selection.data() + start,
                   stats.outputs * sizeof(uint32_t));
    outputs += stats.outputs;
    m_stats.hash_slots_visited += stats.visited;
    m_stats.hash_key_mismatches += stats.mismatches;
  }

  m_probe_selection.resize(outputs);
  m_probe_output_pos = 0;
  if (++m_stats.parallel_probe_batches == 1 && thd()->opt_trace.is_started()) {
    Opt_trace_object wrapper(&thd()->opt_trace);
    Opt_trace_object trace(&thd()->opt_trace, "rapid_direct_probe");
    trace.add("workers", static_cast<ulonglong>(lanes))
        .add("reused", context && !previous.expired() && previous.lock() == context->m_pipeline_workers)
        .add("batch_rows", static_cast<ulonglong>(m_curr_probe_size))
        .add("anti_summary", summary);
  }
  m_probe_matches_ready = true;
  return 0;
}

void VectorizedHashJoinIterator::PrepareProbeDirectKeys() {
  m_probe_direct_prepared = false;
  if (!m_direct_key || m_direct_key_parts_count == 0) return;

  const size_t rows = m_curr_probe_size;
  for (size_t i = 0; i < m_direct_key_parts_count; ++i) {
    const DirectKeyPart &part = m_direct_key_parts[i];
    if (part.probe_chunk == nullptr || !DirectJoinKeyChunkCompatible(*part.probe_chunk, part) ||
        part.probe_chunk->size() < rows)
      return;
  }
  if (!ShannonBase::Utils::Allocation([&] {
        m_probe_direct_keys.resize(rows);
        m_probe_direct_hashes.resize(rows);
        m_probe_direct_states.resize(rows);
      }))
    return;

  const DirectKeyPart &first = m_direct_key_parts[0];
  if (m_direct_key_parts_count == 1 &&
      (first.field_type == MYSQL_TYPE_LONG || first.field_type == MYSQL_TYPE_LONGLONG)) {
    const ColumnChunk &chunk = *first.probe_chunk;
    for (size_t row = 0; row < rows; ++row) {
      if (chunk.nullable_fast(row)) {
        m_probe_direct_states[row] = 1;
        continue;
      }

      int64_t value{0};
      if (first.field_type == MYSQL_TYPE_LONG) {
        int32_t narrow{0};
        std::memcpy(&narrow, chunk.data_fast(row), sizeof(narrow));
        value = narrow;
      } else {
        std::memcpy(&value, chunk.data_fast(row), sizeof(value));
      }
      m_probe_direct_keys[row] = DirectJoinKeyBits(first, static_cast<uint64_t>(value));
      m_probe_direct_hashes[row] = HashSingleDirectKey(first, value);
      m_probe_direct_states[row] = 0;
    }
    m_probe_direct_prepared = true;
    return;
  }

  for (size_t row = 0; row < rows; ++row) {
    uint64_t key{0}, hash{0};
    const DirectKeyResult result = ReadDirectKey(false, row, &key, &hash);
    if (result == DirectKeyResult::ERROR) {
      m_probe_direct_states[row] = 2;
      continue;
    }
    if (result == DirectKeyResult::NULL_KEY) {
      m_probe_direct_states[row] = 1;
      continue;
    }
    m_probe_direct_keys[row] = key;
    m_probe_direct_hashes[row] = hash;
    m_probe_direct_states[row] = 0;
  }
  m_probe_direct_prepared = true;
}

void VectorizedHashJoinIterator::ResetProbeCursor() {
  m_probe_matches_ready = false;
  m_probe_direct_prepared = false;
  m_probe_cursor_row = 0;
  m_probe_cursor_slot = kInvalidHashSlot;
  m_probe_cursor_mask = 0;
  m_probe_cursor_bucket = kInvalidHashSlot;
  m_probe_cursor_hash = 0;
  m_probe_cursor_key_ready = false;
  m_probe_cursor_found_match = false;
}

void VectorizedHashJoinIterator::AdvanceProbeRow() {
  ++m_probe_cursor_row;
  m_probe_cursor_slot = kInvalidHashSlot;
  m_probe_cursor_hash = 0;
  m_probe_cursor_key_ready = false;
  m_probe_cursor_found_match = false;
}

int VectorizedHashJoinIterator::NextProbeOutput(OutputRow *out) {
  ut_a(out != nullptr);
  if ((m_stats.probe_rows & kCancellationCheckMask) == 0 && CheckCancelled()) return 1;

  // Probe-major order: emit one match at a time and keep the next slot in state.
  while (m_probe_cursor_row < m_curr_probe_size) {
    const size_t probe_idx = m_probe_cursor_row;
    if (m_probe_matches_ready) {
      ++m_stats.probe_rows;
      if (m_anti_summary.empty()) {
        if (m_probe_direct_states[probe_idx] == 2) return 1;
        if (!m_probe_direct_states[probe_idx] && !m_probe_batch_filtered)
          RejectRuntimeHash(m_probe_direct_hashes[probe_idx]);
      }
      const size_t match = m_probe_matches[probe_idx].global_row;
      AdvanceProbeRow();
      const bool missing = match == kInvalidHashSlot;
      if (missing != (m_join_type == JoinType::ANTI)) continue;

      *out = {missing ? 0 : match, probe_idx, missing};
      ++m_stats.output_rows;
      return 0;
    }

    if (!m_anti_summary.empty()) {
      ++m_stats.probe_rows;
      const bool matched =
          AntiSummaryMatches(m_anti_summary, m_probe_columns[m_anti_key], m_probe_columns[m_anti_value], probe_idx);
      AdvanceProbeRow();
      if (matched) continue;

      *out = {0, probe_idx, true};
      ++m_stats.output_rows;
      return 0;
    }

    if (!m_probe_cursor_key_ready) {
      ++m_stats.probe_rows;
      m_probe_cursor_found_match = false;

      JoinKeyResult key_result{JoinKeyResult::OK};
      uint64_t direct_key{0}, direct_hash{0};
      const bool direct_key_path = m_direct_key;
      if (direct_key_path && m_probe_direct_prepared && probe_idx < m_probe_direct_states.size()) {
        const uint8_t state = m_probe_direct_states[probe_idx];
        if (state == 2) return 1;
        if (state == 1) {
          key_result = JoinKeyResult::NULL_KEY;
        } else {
          direct_key = m_probe_direct_keys[probe_idx];
          direct_hash = m_probe_direct_hashes[probe_idx];
        }
      } else if (direct_key_path) {
        const DirectKeyResult direct = ReadDirectKey(/*build=*/false, probe_idx, &direct_key, &direct_hash);
        if (direct == DirectKeyResult::ERROR) return 1;
        if (direct == DirectKeyResult::NULL_KEY) key_result = JoinKeyResult::NULL_KEY;
      } else {
        key_result = BuildJoinKey(m_probe_columns, probe_idx, m_probe_input_tables);
        if (key_result == JoinKeyResult::ERROR) return 1;
      }

      m_probe_cursor_key_ready = true;
      m_probe_cursor_slot = kInvalidHashSlot;
      m_probe_cursor_mask = 0;
      m_probe_cursor_bucket = kInvalidHashSlot;
      if (key_result == JoinKeyResult::OK) {
        m_probe_cursor_direct_key = direct_key;
        m_probe_cursor_hash = direct_key_path ? direct_hash : HashJoinKeyBuffer();
        bool rejected{false};
        if (!m_probe_batch_filtered) rejected = RejectRuntimeHash(m_probe_cursor_hash);

        if (!rejected) {
          const size_t bucket_idx = m_probe_cursor_hash & (m_hash_table_size - 1);
          const Bucket &bucket = m_hash_buckets[bucket_idx];
          m_probe_cursor_bucket = bucket_idx;
          m_probe_cursor_mask = BucketTagMask(bucket, BucketTag(m_probe_cursor_hash));
          m_probe_cursor_slot = bucket.Overflow(m_probe_cursor_hash);
        }
      }
    }

    // Inline bucket slots first (tag-filtered), then the rare overflow chain.
    while (m_probe_cursor_mask != 0 || m_probe_cursor_slot != kInvalidHashSlot) {
      if ((m_stats.hash_slots_visited & kCancellationCheckMask) == 0 && CheckCancelled()) return 1;

      size_t slot_idx;
      if (m_probe_cursor_mask != 0) {
        const size_t bit = std::countr_zero(m_probe_cursor_mask);
        m_probe_cursor_mask &= m_probe_cursor_mask - 1;
        slot_idx = m_hash_buckets[m_probe_cursor_bucket].slot[bit] - 1;
      } else {
        slot_idx = m_probe_cursor_slot;
        // Advance before any return so the next call resumes at the next slot.
        m_probe_cursor_slot = m_hash_slots[slot_idx].Next();
      }

      const HashSlot &slot = m_hash_slots[slot_idx];

      bool same_key{false};
      if (m_direct_key) {
        same_key = slot.hash == m_probe_cursor_hash && slot.key_offset == m_probe_cursor_direct_key;
      } else {
        same_key = slot.hash == m_probe_cursor_hash &&
                   BufferedKeyEquals(slot, m_join_key_buffer.ptr(), m_join_key_buffer.length());
      }
      ++m_stats.hash_slots_visited;
      if (!same_key) {
        ++m_stats.hash_key_mismatches;
        continue;
      }

      bool passes_extra_conditions{true};
      if (m_extra_condition != nullptr) {
        size_t build_row = slot.build_row_idx;
        const auto &columns = BuildColumns(&build_row);
        if (!EvaluateExtraConditionsVectorized(columns, build_row, probe_idx, &passes_extra_conditions)) {
          if (LoadRowFromColumnChunks(columns, build_row, m_build_input_tables) ||
              LoadRowFromColumnChunks(m_probe_columns, probe_idx, m_probe_input_tables))
            return 1;

          m_stats.extra_condition_row_materializations += 2;
          passes_extra_conditions = EvaluateExtraConditions();
          if (thd()->is_error()) return 1;
        }
      }
      if (!passes_extra_conditions) continue;

      m_probe_cursor_found_match = true;
      if (m_join_type == JoinType::ANTI) {
        AdvanceProbeRow();
        break;
      }

      if (m_join_type == JoinType::SEMI) {
        *out = {slot.build_row_idx, probe_idx, false};
        ++m_stats.output_rows;
        AdvanceProbeRow();
        return 0;
      }

      *out = {slot.build_row_idx, probe_idx, false};
      ++m_stats.output_rows;
      return 0;
    }

    // ANTI matched and already advanced to the next probe row.
    if (m_probe_cursor_row != probe_idx) continue;

    if (!m_probe_cursor_found_match && (m_join_type == JoinType::OUTER || m_join_type == JoinType::ANTI)) {
      *out = {0, probe_idx, true};
      ++m_stats.output_rows;
      AdvanceProbeRow();
      return 0;
    }

    AdvanceProbeRow();
  }

  return -1;
}

bool VectorizedHashJoinIterator::ExtractRowToColumnChunks(const pack_rows::TableCollection &tables,
                                                          std::pmr::vector<ColumnChunk> &chunks) {
  size_t chunk_idx{0};

  for (const pack_rows::Table &table : tables.tables()) {
    for (const pack_rows::Column &column : table.columns) {
      if (chunk_idx >= chunks.size()) return true;  // Error: not enough chunks

      Field *field = column.field;
      bool is_null = field->is_null();
      bool ok{false};
      if (chunks[chunk_idx].varlen_capable()) {
        if (is_null) {
          ok = chunks[chunk_idx].add_varlen(nullptr, 0, true);
        } else {
          auto *blob = down_cast<Field_blob *>(field);
          const uchar *payload = blob->get_blob_data();
          const size_t length = field->data_length();
          ok = chunks[chunk_idx].add_varlen(payload, length, false);
          if (ok) m_stats.bytes_copied += length;
        }
      } else if (is_null) {
        ok = chunks[chunk_idx].add(nullptr, 0, true);
      } else {
        auto data = field->field_ptr();
        size_t length = field->pack_length();
        ok = chunks[chunk_idx].add(data, length, false);
        if (ok) m_stats.bytes_copied += length;
      }

      if (!ok) return true;  // capacity exceeded — do not silently continue
      chunk_idx++;
    }
  }

  return false;
}

bool VectorizedHashJoinIterator::LoadRowFromColumnChunks(const std::pmr::vector<ColumnChunk> &chunks, size_t row_idx,
                                                         const pack_rows::TableCollection &tables) {
  size_t chunk_idx{0};

  // set_null_row() is sticky; clear it or this row inherits the last one's NULLs.
  for (const pack_rows::Table &table : tables.tables()) {
    if (table.table != nullptr && table.table->null_row) table.table->reset_null_row();
  }

  for (const pack_rows::Table &table : tables.tables()) {
    for (const pack_rows::Column &column : table.columns) {
      if (chunk_idx >= chunks.size() || row_idx >= chunks[chunk_idx].size()) return true;  // Error

      const auto &chunk = chunks[chunk_idx];
      Field *field = column.field;
      if (chunk.nullable_fast(row_idx)) {
        if (field->is_nullable()) {
          field->set_null();
        } else if (table.table != nullptr) {
          // A NULL in a NOT NULL column lives in the table's null_row flag.
          table.table->set_null_row();
        }
      } else {
        field->set_notnull();
        const bool row_image = &tables == &m_build_input_tables ? m_build_row_image : m_probe_row_image;
        if (RestoreColumn(chunk, row_idx, row_image)) return true;
      }

      chunk_idx++;
    }
  }

  return false;
}

bool VectorizedHashJoinIterator::BuildDirectJoinKey(const std::pmr::vector<ColumnChunk> &columns, size_t row_idx,
                                                    JoinKeyResult *result) {
  if (result == nullptr || m_join_conditions.empty()) return false;
  m_join_key_buffer.length(0);

  auto find_chunk = [&columns](Field *field) -> const ColumnChunk * {
    if (field == nullptr) return nullptr;
    for (const ColumnChunk &chunk : columns) {
      if (chunk.valid() && chunk.table() == field->table && chunk.field_index() == field->field_index()) return &chunk;
    }
    return nullptr;
  };

  for (const HashJoinCondition &condition : m_join_conditions) {
    Item_eq_base *eq = condition.join_condition();
    if (eq == nullptr || eq->functype() != Item_func::EQ_FUNC || eq->argument_count() != 2) return false;

    Item *left = eq->arguments()[0]->real_item();
    Item *right = eq->arguments()[1]->real_item();
    if (left->type() != Item::FIELD_ITEM || right->type() != Item::FIELD_ITEM) return false;

    Field *left_field = down_cast<Item_field *>(left)->field;
    Field *right_field = down_cast<Item_field *>(right)->field;
    DirectJoinKeyPart part;
    if (!DirectJoinKeyFieldsCompatible(left_field, right_field) || !BuildDirectJoinKeyPart(left_field, &part))
      return false;

    // MySQL row images store packed DECIMAL, while batches store scaled
    // integers. Both sides must use the same encoder for the entire key,
    // including composite keys too wide for ResolveDirectKey().
    if (part.decimal64 && m_columns_hold_row_images) return false;

    const ColumnChunk *left_chunk = find_chunk(left_field);
    const ColumnChunk *right_chunk = find_chunk(right_field);
    if ((left_chunk == nullptr) == (right_chunk == nullptr)) return false;

    const ColumnChunk *chunk = left_chunk != nullptr ? left_chunk : right_chunk;
    if (chunk == nullptr || !DirectJoinKeyChunkCompatible(*chunk, part)) return false;

    uint64_t value{0};
    const DirectJoinKeyStatus status = DecodeDirectJoinKeyValue(*chunk, row_idx, part, &value);
    if (status == DirectJoinKeyStatus::ERROR) {
      *result = JoinKeyResult::ERROR;
      return true;
    }
    if (status == DirectJoinKeyStatus::NULL_KEY) {
      *result = JoinKeyResult::NULL_KEY;
      return true;
    }

    uint8_t canonical[kDirectJoinKeyCanonicalBytes];
    const size_t length = EncodeDirectJoinKeyCanonical(part, value, canonical);
    if (m_join_key_buffer.append(pointer_cast<const char *>(canonical), length)) {
      *result = JoinKeyResult::ERROR;
      return true;
    }
  }

  *result = JoinKeyResult::OK;
  ++m_stats.direct_join_key_rows;
  return true;
}

VectorizedHashJoinIterator::JoinKeyResult VectorizedHashJoinIterator::BuildJoinKey(
    const std::pmr::vector<ColumnChunk> &columns, size_t row_idx, const pack_rows::TableCollection &tables) {
  JoinKeyResult direct_result{JoinKeyResult::ERROR};
  if (BuildDirectJoinKey(columns, row_idx, &direct_result)) return direct_result;

  if (m_buffered_key && (&columns == &m_build_columns || &columns == &m_probe_columns))
    return BuildBufferedKey(&columns == &m_build_columns, columns, row_idx);

  if (LoadRowFromColumnChunks(columns, row_idx, tables)) return JoinKeyResult::ERROR;
  ++m_stats.join_key_row_materializations;

  m_join_key_buffer.length(0);
  for (const HashJoinCondition &condition : m_join_conditions) {
    const bool is_null = condition.join_condition()->append_join_key_for_hash_join(
        thd(), tables.tables_bitmap(), condition, m_join_conditions.size() > 1, &m_join_key_buffer);
    if (thd()->is_error()) return JoinKeyResult::ERROR;
    if (is_null) return JoinKeyResult::NULL_KEY;
  }
  return JoinKeyResult::OK;
}

bool VectorizedHashJoinIterator::EvaluateExtraConditions() {
  if (m_extra_condition == nullptr) return true;

  return m_extra_condition->val_int() != 0;
}

void VectorizedHashJoinIterator::ClearExtraConditionExpression() {
  m_extra_expression.reset();
  m_extra_condition_fields.clear();
  m_extra_condition_chunks.clear();
}

void VectorizedHashJoinIterator::CompileExtraConditionExpression() {
  ClearExtraConditionExpression();
  if (m_extra_condition == nullptr) return;

  auto expression = std::make_unique<VectorizedExpression>(&m_aux_memory);
  if (!expression->Compile(m_extra_condition)) return;

  std::vector<Field *> fields;
  if (!expression->FieldList(&fields) || fields.empty()) return;

  if (!ShannonBase::Utils::Reserve(m_extra_condition_fields, fields.size()) ||
      !ShannonBase::Utils::Reserve(m_extra_condition_chunks, fields.size()))
    return;

  for (Field *field : fields) {
    ExtraConditionField entry;
    entry.field = field;
    bool found{false};
    for (size_t i = 0; i < m_probe_columns.size(); ++i) {
      if (m_probe_columns[i].valid() && m_probe_columns[i].source_field() == field) {
        entry.from_build = false;
        entry.column_index = i;
        found = true;
        break;
      }
    }
    if (!found) {
      for (size_t i = 0; i < m_build_columns.size(); ++i) {
        if (m_build_columns[i].valid() && m_build_columns[i].source_field() == field) {
          entry.from_build = true;
          entry.column_index = i;
          found = true;
          break;
        }
      }
    }
    if (!found) {
      ClearExtraConditionExpression();
      return;
    }

    m_extra_condition_chunks.emplace_back(field, 1, &m_aux_memory);
    if (m_extra_condition_chunks.back().failed() || m_extra_condition_chunks.back().width() != field->pack_length()) {
      ClearExtraConditionExpression();
      return;
    }
    m_extra_condition_fields.push_back(entry);
  }

  m_extra_expression = std::move(expression);
}

bool VectorizedHashJoinIterator::EvaluateExtraConditionsVectorized(const std::pmr::vector<ColumnChunk> &build_columns,
                                                                   size_t build_row, size_t probe_row, bool *result) {
  if (!m_extra_expression || m_extra_condition_fields.empty() || result == nullptr) return false;

  for (size_t i = 0; i < m_extra_condition_fields.size(); ++i) {
    const ExtraConditionField &entry = m_extra_condition_fields[i];
    ColumnChunk &scratch = m_extra_condition_chunks[i];
    scratch.clear();

    const ColumnChunk *source{nullptr};
    size_t row = probe_row;
    if (entry.from_build) {
      if (entry.column_index >= build_columns.size()) return false;
      source = &build_columns[entry.column_index];
      row = build_row;
    } else {
      if (entry.column_index >= m_probe_columns.size()) return false;
      source = &m_probe_columns[entry.column_index];
    }
    if (source == nullptr || !source->valid() || row >= source->size()) return false;

    const bool is_null = source->nullable_fast(row);
    if (!scratch.add(is_null ? nullptr : source->data_fast(row), is_null ? 0 : source->width(), is_null)) return false;
  }

  if (!m_extra_expression->Evaluate(m_extra_condition_chunks, 1, nullptr)) return false;
  *result = m_extra_expression->Matches(0);
  ++m_stats.extra_condition_vector_rows;
  return true;
}

void VectorizedHashJoinIterator::EndPSIBatchModeIfStarted() {
  m_build_input->EndPSIBatchModeIfStarted();
  m_probe_input->EndPSIBatchModeIfStarted();
}

void VectorizedHashJoinIterator::SetNullRowFlag(bool is_null_row) {
  m_build_input->SetNullRowFlag(is_null_row);
  m_probe_input->SetNullRowFlag(is_null_row);
}

void VectorizedHashJoinIterator::UnlockRow() {
  // Forward to appropriate input based on current state
  if (m_state == State::PROBING_HASH_TABLE) {
    m_probe_input->UnlockRow();
  }
}

bool VectorizedHashJoinIterator::SupportsBatchRead() const {
  if (m_columns_hold_row_images) return false;
  // Batch consumers read read_set, which can hold columns the join does not keep.
  const auto complete = [](const pack_rows::TableCollection &tables) {
    for (const auto &entry : tables.tables()) {
      TABLE *table = entry.table;
      for (uint i = 0; i < table->s->fields; ++i) {
        if (!bitmap_is_set(table->read_set, i) || table->field[i]->is_flag_set(NOT_SECONDARY_FLAG)) continue;
        bool retained{false};
        for (const auto &column : entry.columns) retained |= column.field == table->field[i];
        if (!retained) return false;
      }
    }
    return true;
  };
  return complete(m_build_input_tables) && complete(m_probe_input_tables);
}

int VectorizedHashJoinIterator::ReadBatch(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity,
                                          size_t &rows_read) {
  const int result = ReadBatchImpl(col_chunks, capacity, rows_read);
  if (result != 0) EndPSIBatchModeIfStarted();

  if (result != 0 && result != HA_ERR_END_OF_FILE && !thd()->is_error() && !thd()->killed)
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join could not preserve its batch input or output layout");

  return result;
}

// Resolve each match once and reuse the batch pointers for all projected
// build columns. A null batch represents an outer-join complement.
static bool GatherBuildColumn(ColumnChunk &dst, size_t col, const std::pmr::vector<ColumnChunk> *const *blocks,
                              const uint32_t *rows, size_t count, size_t &bytes_copied) {
  if (!dst.valid() || dst.varlen_capable() || dst.has_varlen_payloads() || count > dst.capacity() - dst.size())
    return false;
  const auto gather = [&](auto width_tag) {
    constexpr size_t width = decltype(width_tag)::value;
    const size_t start = dst.size();
    auto *out = dst.mutable_data_base() + start * width;
    auto *mask = dst.mutable_null_mask_data();
    size_t copied = 0;
    // Write the destination bitmap once per byte. Preserve any prefix
    // already emitted by a preceding batch and the unused tail bits.
    for (size_t i = 0; i < count;) {
      const size_t byte = (start + i) >> 3;
      const size_t end = std::min(count, ((byte + 1) << 3) - start);
      uint8_t bits = mask[byte];
      for (; i < end; ++i) {
        const uint8_t bit = static_cast<uint8_t>(1u << ((start + i) & 7));
        const ColumnChunk *src = nullptr;
        if (blocks[i]) {
          if (col >= blocks[i]->size()) return false;
          src = &(*blocks[i])[col];
          if (rows[i] >= src->size() || src->width() != width || src->varlen_capable()) return false;
        }
        if (!src || src->nullable_fast(rows[i])) {
          bits |= bit;
        } else {
          bits &= static_cast<uint8_t>(~bit);
          std::memcpy(out + i * width, src->data_fast(rows[i]), width);
          copied += width;
        }
      }
      mask[byte] = bits;
    }
    dst.resize(start + count);
    bytes_copied += copied;
    return true;
  };
  switch (dst.width()) {
    case 1:
      return gather(std::integral_constant<size_t, 1>{});
    case 2:
      return gather(std::integral_constant<size_t, 2>{});
    case 3:
      return gather(std::integral_constant<size_t, 3>{});
    case 4:
      return gather(std::integral_constant<size_t, 4>{});
    case 7:
      return gather(std::integral_constant<size_t, 7>{});
    case 8:
      return gather(std::integral_constant<size_t, 8>{});
    case 16:
      return gather(std::integral_constant<size_t, 16>{});
    default:
      return false;
  }
}

int VectorizedHashJoinIterator::ReadBatchImpl(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity,
                                              size_t &rows_read) {
  rows_read = 0;
  capacity = std::min(capacity, m_batch_size);

  if (m_lookahead_count > 0) {
    if (col_chunks.size() != m_lookahead_chunks.size()) return 1;

    size_t to_copy = std::min(m_lookahead_count, capacity);
    for (size_t ci = 0; ci < col_chunks.size(); ++ci) {
      if (!col_chunks[ci].valid()) continue;  // caller does not request this slot

      const ColumnChunk &src = m_lookahead_chunks[ci];
      if (!src.valid() || src.table() != col_chunks[ci].table() || src.field_index() != col_chunks[ci].field_index() ||
          m_lookahead_start + to_copy > src.size()) {
        return 1;
      }
      if (src.table() == col_chunks[ci].table() && src.field_index() == col_chunks[ci].field_index() &&
          col_chunks[ci].append_range_from(src, m_lookahead_start, to_copy)) {
        m_stats.bytes_copied += src.width() * to_copy;
      } else {
        for (size_t r = 0; r < to_copy; ++r) {
          const size_t source_row = m_lookahead_start + r;
          if (!col_chunks[ci].append_from(src, source_row)) return 1;
          if (!src.nullable_fast(source_row)) m_stats.bytes_copied += src.width();
        }
      }
    }
    m_lookahead_start += to_copy;
    m_lookahead_count -= to_copy;
    if (m_lookahead_count == 0) {
      m_lookahead_start = 0;
      for (auto &c : m_lookahead_chunks) c.clear();
    }
    rows_read = to_copy;
    return 0;
  }

  bool needs_reinit = (m_chunk_map.size() != col_chunks.size());
  for (size_t ci = 0; !needs_reinit && ci < col_chunks.size(); ++ci) {
    const ColumnChunk &target = col_chunks[ci];
    const auto &mapping = m_chunk_map[ci];
    if (!target.valid()) {
      needs_reinit = mapping.source_columns != nullptr;
      continue;
    }
    if (mapping.source_columns == nullptr || mapping.source_col_idx >= mapping.source_columns->size()) {
      needs_reinit = true;
      continue;
    }
    const ColumnChunk &source = (*mapping.source_columns)[mapping.source_col_idx];
    needs_reinit = source.table() != target.table() || source.field_index() != target.field_index();
  }

  if (needs_reinit) {
    if (AllocateJoinAux([&] { m_chunk_map.resize(col_chunks.size()); })) return 1;

    for (size_t ci = 0; ci < col_chunks.size(); ++ci) {
      auto &mapping = m_chunk_map[ci];
      mapping.source_columns = nullptr;
      Field *target = col_chunks[ci].source_field();
      if (target == nullptr) continue;

      // Match by stable identity: (table, field_index).
      TABLE *target_tbl = col_chunks[ci].table();
      uint16_t target_idx = col_chunks[ci].field_index();

      for (size_t j = 0; j < m_build_columns.size(); ++j) {
        if (m_build_columns[j].table() == target_tbl && m_build_columns[j].field_index() == target_idx) {
          mapping.source_columns = &m_build_columns;
          mapping.source_col_idx = j;
          break;
        }
      }

      if (mapping.source_columns != nullptr) continue;

      for (size_t j = 0; j < m_probe_columns.size(); ++j) {
        if (m_probe_columns[j].table() == target_tbl && m_probe_columns[j].field_index() == target_idx) {
          mapping.source_columns = &m_probe_columns;
          mapping.source_col_idx = j;
          break;
        }
      }
    }
  }

  if (m_state == State::BUILDING_HASH_TABLE) {
    if (BuildHashTable()) return 1;
    if (m_spilled) {
      // The parent already committed to batches, so spill here as Read() does.
      if (RunSpilledJoin() != 0) return 1;
    }

    m_state = State::PROBING_HASH_TABLE;
    m_curr_probe_size = 0;
    ResetProbeCursor();
  }

  // A scalar derived table attached by an unconditional left join
  // contributes the same row to every probe. Check the resident build,
  // since the optimizer's cardinality estimate cannot prove this.
  const bool singleton = !m_spilled && m_join_type == JoinType::OUTER && m_join_conditions.empty() &&
                         !m_extra_condition && m_hash_slots.size() == 1;
  size_t produced{0};
  constexpr size_t kGatherRows{256};
  std::array<OutputRow, kGatherRows> pending{};
  size_t pending_count{0};

  auto flush_pending = [&]() -> bool {
    if (pending_count == 0) return true;

    const size_t count = pending_count;
    bool any_null{false};
    // All projected columns share the same gather indices.
    const std::pmr::vector<ColumnChunk> *build_columns[kGatherRows];
    uint32_t probe_rows[kGatherRows], build_rows[kGatherRows];
    size_t max_probe{0}, max_build{0};
    bool dense_probe{true};
    for (size_t i = 0; i < count; ++i) {
      const auto &row = pending[i];
      any_null |= row.is_null_complemented;
      if (m_spilled) continue;
      max_probe = std::max(max_probe, row.probe_row_idx);
      probe_rows[i] = static_cast<uint32_t>(row.probe_row_idx);
      dense_probe &= row.probe_row_idx == pending[0].probe_row_idx + i;
      if (row.is_null_complemented) {
        build_columns[i] = nullptr;
      } else if (!m_parallel_build) {
        build_columns[i] = &m_build_columns;
        max_build = std::max(max_build, row.build_row_idx);
        build_rows[i] = static_cast<uint32_t>(row.build_row_idx);
      } else {
        // Resolve the partition once for all projected build columns.
        // Parallel builds are bounded to fewer than UINT32_MAX rows.
        if (m_probe_matches_ready && m_join_type == JoinType::INNER) {
          const auto &match = m_probe_matches[row.probe_row_idx];
          build_columns[i] = match.columns;
          build_rows[i] = static_cast<uint32_t>(match.local_row);
        } else {
          size_t local = row.build_row_idx;
          build_columns[i] = &BuildColumns(&local);
          build_rows[i] = static_cast<uint32_t>(local);
        }
      }
    }

    for (size_t ci = 0; ci < col_chunks.size(); ++ci) {
      if (!col_chunks[ci].valid()) continue;

      const auto &mapping = m_chunk_map[ci];
      if (mapping.source_columns == nullptr || mapping.source_col_idx >= mapping.source_columns->size()) return false;

      const size_t src_idx = mapping.source_col_idx;

      if (mapping.source_columns == &m_build_columns) {
        const bool fallback = m_spilled || m_parallel_build != nullptr || any_null;
        if (fallback) {
          if (!m_spilled && max_build <= UINT32_MAX &&
              GatherBuildColumn(col_chunks[ci], src_idx, build_columns, build_rows, count, m_stats.bytes_copied))
            continue;

          for (size_t i = 0; i < count; ++i) {
            const OutputRow &out = pending[i];
            if (out.is_null_complemented) {
              if (!col_chunks[ci].add(nullptr, 0, true)) return false;
              continue;
            }

            const auto *src_cols =
                m_spilled ? &m_merge_build_row : (m_parallel_build ? build_columns[i] : &m_build_columns);
            const size_t src_row = m_spilled ? 0 : (m_parallel_build ? build_rows[i] : out.build_row_idx);
            if (src_idx >= src_cols->size()) return false;
            const ColumnChunk &src = (*src_cols)[src_idx];
            if (src_row >= src.size() || !col_chunks[ci].append_from(src, src_row)) return false;
            if (!src.nullable_fast(src_row)) m_stats.bytes_copied += src.width();
          }
          continue;
        }

        if (src_idx >= m_build_columns.size()) return false;
        const ColumnChunk &src = m_build_columns[src_idx];
        if (max_build >= src.size() || max_build > UINT32_MAX ||
            !col_chunks[ci].append_rows_from(src, build_rows, count))
          return false;

        m_stats.bytes_copied += src.width() * count;
      } else {
        const std::pmr::vector<ColumnChunk> *src_cols = m_spilled ? &m_merge_probe_row : &m_probe_columns;
        if (src_idx >= src_cols->size()) return false;

        const ColumnChunk &src = (*src_cols)[src_idx];
        if (m_spilled) {
          for (size_t i = 0; i < count; ++i) {
            if (!col_chunks[ci].append_from(src, 0)) return false;
            if (!src.nullable_fast(0)) m_stats.bytes_copied += src.width();
          }
        } else {
          if (max_probe >= src.size() || max_probe > UINT32_MAX) return false;
          if (dense_probe && src.source_field() == col_chunks[ci].source_field()) {
            if (!col_chunks[ci].append_range_from(src, probe_rows[0], count)) return false;
          } else if (!col_chunks[ci].append_rows_from(src, probe_rows, count)) {
            return false;
          }

          m_stats.bytes_copied += src.width() * count;
        }
      }
    }

    produced += count;
    pending_count = 0;
    return true;
  };

  while (produced + pending_count < capacity) {
    if (m_state == State::END_OF_ROWS) break;

    OutputRow out;
    if (m_spilled) {
      bool have_row{false};
      bool null_complemented{false};
      if (NextMergedOutput(&have_row, &null_complemented, /*materialize=*/false) != 0) return 1;
      if (!have_row) {
        m_state = State::END_OF_ROWS;
        break;
      }
      out = {0, 0, null_complemented};
      pending[pending_count++] = out;
      if (!flush_pending()) return 1;
      continue;
    }

    if (m_probe_cursor_row >= m_curr_probe_size) {
      if (!flush_pending()) return 1;
      if (produced + pending_count >= capacity) break;
      const int result = ReadProbeBatch();
      if (result != 0) {
        if (result != -1) return result;
        m_state = State::END_OF_ROWS;
        break;
      }
    }

    // A row read may have paused after emitting its match. Let the
    // regular cursor finish that row before batching untouched probes.
    if (singleton && !m_probe_cursor_key_ready) {
      if (CheckCancelled()) return 1;
      const size_t count = std::min(
          {kGatherRows - pending_count, capacity - produced - pending_count, m_curr_probe_size - m_probe_cursor_row});
      for (size_t i = 0; i < count; ++i)
        pending[pending_count++] = {m_hash_slots.front().build_row_idx, m_probe_cursor_row++, false};
      m_stats.probe_rows += count;
      m_stats.output_rows += count;
      if (pending_count == kGatherRows && !flush_pending()) return 1;
      continue;
    }

    // Drain a prepared selection directly into the gather buffer. Leave
    // the cursor on the first unconsumed probe for a subsequent row read.
    if (m_probe_matches_ready && (!m_bloom_active || m_probe_batch_filtered)) {
      if (CheckCancelled()) return 1;
      const size_t room = std::min(kGatherRows, capacity - produced);
      const size_t first = m_probe_cursor_row;
      const size_t previous = pending_count;
      while (m_probe_output_pos < m_probe_selection.size() && m_probe_selection[m_probe_output_pos] < first)
        ++m_probe_output_pos;
      while (m_probe_output_pos < m_probe_selection.size() && pending_count < room) {
        const size_t row = m_probe_selection[m_probe_output_pos++];
        const size_t match = m_probe_matches[row].global_row;
        const bool missing = match == kInvalidHashSlot;
        pending[pending_count++] = {missing ? 0 : match, row, missing};
        m_probe_cursor_row = row + 1;
      }
      if (m_probe_output_pos == m_probe_selection.size()) m_probe_cursor_row = m_curr_probe_size;
      m_stats.probe_rows += m_probe_cursor_row - first;
      m_stats.output_rows += pending_count - previous;
      if (pending_count == kGatherRows && !flush_pending()) return 1;
      continue;
    }

    const int result = NextProbeOutput(&out);
    if (result == -1) {
      m_curr_probe_size = 0;
      continue;
    }
    if (result != 0) return result;
    pending[pending_count++] = out;
    if (pending_count == kGatherRows && !flush_pending()) return 1;
  }
  if (!flush_pending()) return 1;

  rows_read = produced;
  if (produced == 0 && m_state == State::END_OF_ROWS) {
    m_cardinality.Finish(thd(), "hash_join", m_stats.output_rows);
    return HA_ERR_END_OF_FILE;
  }
  return 0;
}

bool VectorizedHashJoinIterator::PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row,
                                                   size_t total_rows) {
  return PushbackBatchTailImpl(chunks, from_row, total_rows);
}

bool VectorizedHashJoinIterator::PushbackBatchTailImpl(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row,
                                                       size_t total_rows) {
  ut_a(from_row <= total_rows);
  if (from_row < total_rows) m_cardinality.Invalidate();

  return PushbackBatchTailShared(chunks, from_row, total_rows, &m_lookahead_chunks, &m_lookahead_start,
                                 &m_lookahead_count, &m_stats.bytes_copied, &m_aux_memory);
}

// A build barrier precedes publication. Only worker-local probe/output buffers
// change after publication; workers never drive either SQL child iterator.
VectorizedHashJoinIterator::HashJoinProbeSource::HashJoinProbeSource(VectorizedHashJoinIterator &join,
                                                                     ResMgmt::BoundedMemoryResource *memory)
    : join(join),
      output_fields(memory),
      probe_fields(memory),
      key_fields(memory),
      key_parts(memory),
      buffered_key_parts(memory) {
  DBUG_EXECUTE_IF("rapid_parallel_join_budget", { m_test_budget_refusal = true; });
}

size_t VectorizedHashJoinIterator::HashJoinProbeSource::MaxThreads() const { return child->MaxThreads(); }

size_t VectorizedHashJoinIterator::HashJoinProbeSource::LocalStateBytes() const {
  const size_t descriptors = (output_fields.size() + probe_fields.size()) *
                             (sizeof(ColumnChunk) + sizeof(bit_array_t) + sizeof(size_t) + sizeof(bool));
  size_t bytes = child->LocalStateBytes() + descriptors +
                 kCapacityGrowthFactor * Parallel::ParallelSource::kBatchRows * (sizeof(uint64_t) + sizeof(uint32_t)) +
                 key_fields.size() * (sizeof(size_t) + kCapacityGrowthFactor * (sizeof(uint8_t) + sizeof(int64_t)));
  for (auto *field : output_fields)
    bytes += kCapacityGrowthFactor * Parallel::ParallelSource::kBatchRows *
             (Utils::Util::normalized_length(field) + sizeof(uint8_t));
  for (auto *field : probe_fields)
    bytes += kCapacityGrowthFactor * Parallel::ParallelSource::kBatchRows *
             (Utils::Util::normalized_length(field) + sizeof(uint8_t));
  if (buffered_key) {
    for (size_t k = 0; k < buffered_key_parts.size(); ++k) {
      const BufferedJoinKeyPart &part = buffered_key_parts[k];
      if (!part.is_string) {
        bytes += kCapacityGrowthFactor * kDirectJoinKeyCanonicalBytes;
        continue;
      }
      const DictionaryJoinKeyCache *cache = join.m_probe_string_key_caches[k].get();
      if (cache != nullptr) bytes += kCapacityGrowthFactor * (sizeof(uint32_t) + cache->max_length());
    }
  }
  return bytes;
}

void VectorizedHashJoinIterator::HashJoinProbeSource::CommitStats() {
  child->CommitStats();
  auto &stats = join.m_stats;
  stats.probe_rows += pending_stats.probe_rows;
  stats.probe_batches += pending_stats.probe_batches;
  stats.output_rows += pending_stats.output_rows;
  stats.bytes_copied += pending_stats.bytes_copied;
  stats.direct_join_key_rows += pending_stats.direct_join_key_rows;
  stats.buffered_join_key_rows += pending_stats.buffered_join_key_rows;
  stats.hash_slots_visited += pending_stats.hash_slots_visited;
  stats.hash_key_mismatches += pending_stats.hash_key_mismatches;
  join.m_cardinality.Finish(join.thd(), "hash_join", stats.output_rows);
  if (join.thd()->opt_trace.is_started()) {
    Opt_trace_object wrapper(&join.thd()->opt_trace);
    Opt_trace_object observation(&join.thd()->opt_trace, "rapid_parallel_join_statistics");
    observation.add("probe_rows", static_cast<ulonglong>(stats.probe_rows))
        .add("probe_batches", static_cast<ulonglong>(stats.probe_batches))
        .add("output_rows", static_cast<ulonglong>(stats.output_rows))
        .add("bytes_copied", static_cast<ulonglong>(stats.bytes_copied))
        .add("hash_probes", static_cast<ulonglong>(stats.hash_slots_visited))
        .add("row_materializations", static_cast<ulonglong>(stats.output_row_materializations));
  }
}

class VectorizedHashJoinIterator::HashJoinProbeSource::LocalState final : public Parallel::LocalSourceState {
 public:
  friend class HashJoinProbeSource;

  LocalState(HashJoinProbeSource *source, Parallel::ExecutionContext &context)
      : m_source(source),
        m_join(source->join),
        m_probe(context.memory),
        m_key(context.memory),
        m_key_columns(context.memory),
        m_output_columns(context.memory),
        m_from_build(context.memory) {}

  bool Prepare() {
    // Map every requested output field to a probe column or a build column.
    for (auto *field : m_source->output_fields) {
      auto it = std::find(m_source->probe_fields.begin(), m_source->probe_fields.end(), field);
      if (it != m_source->probe_fields.end()) {
        m_from_build.push_back(false);
        m_output_columns.push_back(it - m_source->probe_fields.begin());
      } else {
        m_from_build.push_back(true);
        size_t col{0};
        while (col < m_join.m_build_columns.size() && m_join.m_build_columns[col].source_field() != field) ++col;
        if (col == m_join.m_build_columns.size()) return false;
        m_output_columns.push_back(col);
      }
    }

    // Join keys must be probe-side fields.
    for (auto *field : m_source->key_fields) {
      auto it = std::find(m_source->probe_fields.begin(), m_source->probe_fields.end(), field);
      if (it == m_source->probe_fields.end()) return false;
      m_key_columns.push_back(it - m_source->probe_fields.begin());
    }
    if ((m_source->buffered_key ? m_source->buffered_key_parts.size() : m_source->key_parts.size()) !=
        m_key_columns.size())
      return false;

    size_t key_capacity{0};
    if (m_source->buffered_key) {
      for (size_t k = 0; k < m_source->buffered_key_parts.size(); ++k) {
        const BufferedJoinKeyPart &part = m_source->buffered_key_parts[k];
        if (!part.is_string) {
          key_capacity += kDirectJoinKeyCanonicalBytes;
          continue;
        }
        const DictionaryJoinKeyCache *cache = m_join.m_probe_string_key_caches[k].get();
        if (cache == nullptr) return false;

        key_capacity += sizeof(uint32_t) + cache->max_length();
      }
    } else {
      key_capacity = m_source->key_parts.size() * kDirectJoinKeyCanonicalBytes;
    }
    return ShannonBase::Utils::Reserve(m_key, key_capacity);
  }

  bool CopyCell(ColumnChunk &dst, const ColumnChunk &src, size_t input_row) {
    const bool is_null = src.nullable_fast(input_row);
    if (dst.varlen_capable()) {
      if (is_null) return dst.add_varlen(nullptr, 0, true);

      const uchar *payload{nullptr};
      size_t length{0};
      if (!src.varlen_value(input_row, &payload, &length)) return false;
      if (!dst.add_varlen(payload, length, false)) return false;

      m_local_stats.bytes_copied += length;
      return true;
    }

    if (!dst.add(is_null ? nullptr : src.data_fast(input_row), is_null ? 0 : src.width(), is_null)) return false;
    if (!is_null) m_local_stats.bytes_copied += src.width();
    return true;
  }

  bool EmitNullComplement(DataChunk &chunk, size_t row, uint64_t id) {
    for (size_t col = 0; col < chunk.columns.size(); ++col) {
      if (m_from_build[col]) {
        const bool ok = chunk.columns[col].varlen_capable() ? chunk.columns[col].add_varlen(nullptr, 0, true)
                                                            : chunk.columns[col].add(nullptr, 0, true);
        if (!ok) return false;
        continue;
      }
      if (!CopyCell(chunk.columns[col], m_probe.columns[m_output_columns[col]], row)) return false;
    }
    chunk.ordinals.push_back(id);
    ++m_local_stats.output_rows;
    return true;
  }

  bool StartProbeRow() {
    const size_t count = m_probe.selection.empty() ? m_probe.rows : m_probe.selection.size();
    if (m_pos >= count) return false;
    if (m_direct_slot_key && m_key_columns.size() == 1) {
      const auto &chunk = m_probe.columns[m_key_columns.front()];
      const auto &part = m_source->key_parts.front();
      const bool emit_unmatched = m_join.m_join_type == JoinType::OUTER || m_join.m_join_type == JoinType::ANTI;
      // Adjacent probe rows often share a foreign key. A definite miss
      // stays a miss for this immutable build and key layout.
      uint64_t rejected = 0;
      bool have_rejected = false;
      // Skip definite misses in the input batch before initializing the
      // resumable match cursor. Overflow chains still need an exact check.
      for (; m_pos < count; ++m_pos) {
        const size_t row = m_probe.selection.empty() ? m_pos : m_probe.selection[m_pos];
        if (row >= chunk.size()) return false;
        uint64_t value{0};
        const auto status = DecodeJoinSlot(chunk, row, part, &value);
        if (status == DirectJoinKeyStatus::ERROR) return false;
        m_row_null = status == DirectJoinKeyStatus::NULL_KEY;
        m_mask = 0;
        m_overflow = kInvalidHashSlot;
        if (!m_row_null) {
          ++m_local_stats.direct_join_key_rows;
          if (have_rejected && value == rejected) continue;
          if (!m_join.m_hash_buckets.empty()) {
            m_hash = HashSingleDirectKey(part, value);
            m_bucket_index = m_hash & (m_join.m_hash_table_size - 1);
            const Bucket &bucket = m_join.m_hash_buckets[m_bucket_index];
            m_mask = BucketTagMask(bucket, BucketTag(m_hash));
            m_overflow = bucket.Overflow(m_hash);
          }
        }
        if (!emit_unmatched && !m_mask && m_overflow == kInvalidHashSlot) {
          if (!m_row_null) {
            rejected = value;
            have_rejected = true;
          }
          continue;
        }
        m_direct_key = DirectJoinKeyBits(part, value);
        m_row = row;
        m_base_id = m_probe.ordinals[row] * m_source->ordinal_stride;
        m_row_matched = false;
        m_row_active = true;
        break;
      }
      return true;
    }
    const size_t row = m_probe.selection.empty() ? m_pos : m_probe.selection[m_pos];
    m_row = row;
    m_base_id = m_probe.ordinals[row] * m_source->ordinal_stride;
    m_key.clear();
    m_row_null = false;
    m_direct_key = 0;
    m_row_matched = false;
    m_hash = 0;
    m_mask = 0;
    m_overflow = kInvalidHashSlot;
    m_row_active = true;

    const auto &chunks = m_probe.columns;
    if (m_source->buffered_key) {
      for (size_t k = 0; k < m_key_columns.size(); ++k) {
        const BufferedJoinKeyPart &part = m_source->buffered_key_parts[k];
        const auto &chunk = chunks[m_key_columns[k]];
        if (!part.is_string) {
          uint64_t value{0};
          const DirectJoinKeyStatus status = DecodeDirectJoinKeyValue(chunk, row, part.direct, &value);
          if (status == DirectJoinKeyStatus::ERROR) return false;
          if (status == DirectJoinKeyStatus::NULL_KEY) {
            m_row_null = true;
            break;
          }
          uint8_t canonical[kDirectJoinKeyCanonicalBytes];
          const size_t length = EncodeDirectJoinKeyCanonical(part.direct, value, canonical);
          m_key.append(reinterpret_cast<const char *>(canonical), length);
          continue;
        }

        if (chunk.width() != sizeof(uint32_t)) return false;
        if (chunk.nullable_fast(row)) {
          m_row_null = true;
          break;
        }

        uint32_t code{0};
        std::memcpy(&code, chunk.data_fast(row), sizeof(code));
        uint32_t offset{0}, length{0};
        const DictionaryJoinKeyCache *cache = m_join.m_probe_string_key_caches[k].get();
        if (cache == nullptr || !cache->Lookup(code, &offset, &length)) return false;

        m_key.append(reinterpret_cast<const char *>(&length), sizeof(length));
        if (length != 0) m_key.append(reinterpret_cast<const char *>(cache->bytes(offset)), length);
      }
    } else {
      for (size_t k = 0; k < m_key_columns.size(); ++k) {
        const auto &chunk = chunks[m_key_columns[k]];
        uint64_t value{0};
        const auto &part = m_source->key_parts[k];
        if (row >= chunk.size() || !DirectJoinKeyChunkCompatible(chunk, part)) return false;
        const DirectJoinKeyStatus status = DecodeJoinSlot(chunk, row, part, &value);
        if (status == DirectJoinKeyStatus::ERROR) return false;
        if (status == DirectJoinKeyStatus::NULL_KEY) {
          m_row_null = true;
          break;
        }
        uint8_t canonical[kDirectJoinKeyCanonicalBytes];
        const size_t length = EncodeDirectJoinKeyCanonical(m_source->key_parts[k], value, canonical);
        m_key.append(reinterpret_cast<const char *>(canonical), length);
        if (m_direct_slot_key) {
          const uint64_t bits = DirectJoinKeyBits(m_source->key_parts[k], value);
          m_direct_key = k == 0 ? bits : ((m_direct_key << (m_source->key_parts[k].width * 8)) | bits);
        }
      }
    }
    if (m_row_null) return true;

    if (m_source->buffered_key)
      ++m_local_stats.buffered_join_key_rows;
    else
      ++m_local_stats.direct_join_key_rows;
    if (m_join.m_hash_buckets.empty()) return true;

    m_hash = m_direct_slot_key
                 ? HashCanonicalDirectJoinKey(reinterpret_cast<const uint8_t *>(m_key.data()), m_key.size())
                 : XXH64(m_key.data(), m_key.size(), 0);
    m_bucket_index = m_hash & (m_join.m_hash_table_size - 1);
    const Bucket &bucket = m_join.m_hash_buckets[m_bucket_index];
    m_mask = BucketTagMask(bucket, BucketTag(m_hash));
    m_overflow = bucket.Overflow(m_hash);
    return true;
  }

  void MergeStats() {
    if (m_stats_merged) return;
    m_stats_merged = true;
    std::lock_guard lock(m_source->stats_mutex);
    m_source->pending_stats.probe_rows += m_local_stats.probe_rows;
    m_source->pending_stats.probe_batches += m_local_stats.probe_batches;
    m_source->pending_stats.output_rows += m_local_stats.output_rows;
    m_source->pending_stats.bytes_copied += m_local_stats.bytes_copied;
    m_source->pending_stats.direct_join_key_rows += m_local_stats.direct_join_key_rows;
    m_source->pending_stats.buffered_join_key_rows += m_local_stats.buffered_join_key_rows;
    m_source->pending_stats.hash_slots_visited += m_local_stats.hash_slots_visited;
    m_source->pending_stats.hash_key_mismatches += m_local_stats.hash_key_mismatches;
  }

  static Parallel::ParallelResultType Emit(DataChunk &chunk) {
    chunk.rows = chunk.ordinals.size();
    chunk.selection.clear();
    return Parallel::ParallelResultType::kHaveMoreOutput;
  }

  Parallel::ParallelResultType GetData(Parallel::ExecutionContext &context, DataChunk &chunk) override {
    if (context.Cancelled()) return Parallel::ParallelResultType::kFinished;
    if (!chunk.Prepare(m_source->output_fields, Parallel::ParallelSource::kBatchRows)) {
      context.Fail();
      return Parallel::ParallelResultType::kFinished;
    }
    if (m_child_finished) {
      MergeStats();
      return Parallel::ParallelResultType::kFinished;
    }

    constexpr size_t capacity{Parallel::ParallelSource::kBatchRows};
    const JoinType join_type = m_join.m_join_type;
    // For fixed-width builds, gather both sides by match index
    // while their buffers are live. Drain before fetching another probe
    // batch or yielding a full output, including mid-chain resumes.
    const bool gather = std::none_of(chunk.columns.begin(), chunk.columns.end(),
                                     [](const ColumnChunk &col) { return col.varlen_capable(); });
    constexpr size_t kGatherRows = 256;
    const std::pmr::vector<ColumnChunk> *blocks[kGatherRows];
    uint32_t probe_rows[kGatherRows], build_rows[kGatherRows];
    size_t pending = 0;
    bool complements = false;
    const auto flush = [&]() {
      if (!pending) return true;
      for (size_t col = 0; col < chunk.columns.size(); ++col) {
        const bool build = m_from_build[col];
        auto &out = chunk.columns[col];
        if (build && (m_join.m_parallel_build || complements)) {
          const size_t src = m_output_columns[col];
          if (GatherBuildColumn(out, src, blocks, build_rows, pending, m_local_stats.bytes_copied)) continue;
          for (size_t i = 0; i < pending; ++i) {
            if (blocks[i] ? !CopyCell(out, (*blocks[i])[src], build_rows[i]) : !out.add(nullptr, 0, true)) {
              context.Fail();
              return false;
            }
          }
          continue;
        }
        const auto &input = (build ? m_join.m_build_columns : m_probe.columns)[m_output_columns[col]];
        const size_t start = out.size();
        if (!out.append_rows_from(input, build ? build_rows : probe_rows, pending)) {
          context.Fail();
          return false;
        }
        m_local_stats.bytes_copied += out.count_non_null(start, pending) * out.width();
      }
      pending = 0;
      complements = false;
      return true;
    };
    const auto queue = [&](size_t build_row, bool complement) {
      probe_rows[pending] = static_cast<uint32_t>(m_row);
      blocks[pending] = complement ? nullptr : &m_join.BuildColumns(&build_row);
      complements |= complement;
      build_rows[pending++] = static_cast<uint32_t>(build_row);
      return (pending < kGatherRows && chunk.ordinals.size() + 1 < capacity) || flush();
    };
    const auto emit_unmatched = [&]() {
      const uint64_t id = m_base_id + (join_type == JoinType::OUTER ? m_source->ordinal_stride - 1 : 0);
      if (!gather || m_row > UINT32_MAX) return flush() && EmitNullComplement(chunk, m_row, id);
      if (!queue(0, true)) return false;
      chunk.ordinals.push_back(id);
      ++m_local_stats.output_rows;
      return true;
    };
    for (;;) {
      if (context.Cancelled()) return Parallel::ParallelResultType::kFinished;
      if (!m_probe_loaded) {
        const Parallel::ParallelResultType result = m_child->GetData(context, m_probe);
        if (result != Parallel::ParallelResultType::kHaveMoreOutput) {
          if (!context.Ok() || result == Parallel::ParallelResultType::kBlocked) return result;
          m_child_finished = true;
          if (!chunk.ordinals.empty()) return Emit(chunk);
          MergeStats();
          return Parallel::ParallelResultType::kFinished;
        }
        // Key layout is stable until the next child batch, including
        // resumes in the middle of a duplicate chain.
        m_direct_slot_key = !m_source->buffered_key && m_join.m_direct_key;
        if (m_direct_slot_key && m_key_columns.size() == 1 &&
            (m_key_columns.front() >= m_probe.columns.size() ||
             !DirectJoinKeyChunkCompatible(m_probe.columns[m_key_columns.front()], m_source->key_parts.front()))) {
          context.Fail();
          return Parallel::ParallelResultType::kFinished;
        }
        m_probe_loaded = true;
        m_pos = 0;
        m_row_active = false;
        const size_t count = m_probe.selection.empty() ? m_probe.rows : m_probe.selection.size();
        m_local_stats.probe_rows += count;
        ++m_local_stats.probe_batches;
      }
      if (!m_row_active) {
        const size_t count = m_probe.selection.empty() ? m_probe.rows : m_probe.selection.size();
        if (m_pos >= count) {
          if (!flush()) return Parallel::ParallelResultType::kFinished;
          m_probe_loaded = false;
          continue;
        }
        if (!StartProbeRow()) {
          context.Fail();
          return Parallel::ParallelResultType::kFinished;
        }
        if (!m_row_active) continue;  // Skipped the rest of this batch.
        if (m_row_null) {
          if ((join_type == JoinType::OUTER || join_type == JoinType::ANTI) && !emit_unmatched()) {
            context.Fail();
            return Parallel::ParallelResultType::kFinished;
          }
          m_row_active = false;
          ++m_pos;
          if (chunk.ordinals.size() == capacity) return Emit(chunk);
          continue;
        }
      }

      while (m_mask != 0 || m_overflow != kInvalidHashSlot) {
        if (context.Cancelled()) return Parallel::ParallelResultType::kFinished;
        size_t slot_idx;
        if (m_mask != 0) {
          const size_t bit = std::countr_zero(m_mask);
          m_mask &= m_mask - 1;
          slot_idx = m_join.m_hash_buckets[m_bucket_index].slot[bit] - 1;
        } else {
          slot_idx = m_overflow;
          m_overflow = m_join.m_hash_slots[slot_idx].Next();
        }
        const auto &slot = m_join.m_hash_slots[slot_idx];
        ++m_local_stats.hash_slots_visited;
        const bool same_key =
            slot.hash == m_hash && (m_direct_slot_key ? slot.key_offset == m_direct_key
                                                      : m_join.BufferedKeyEquals(slot, m_key.data(), m_key.size()));
        if (!same_key) {
          ++m_local_stats.hash_key_mismatches;
          continue;
        }
        m_row_matched = true;
        if (join_type == JoinType::ANTI) {
          m_mask = 0;
          m_overflow = kInvalidHashSlot;
          break;
        }
        if (gather && m_row <= UINT32_MAX) {
          if (!queue(slot.build_row_idx, false)) return Parallel::ParallelResultType::kFinished;
        } else {
          if (!flush()) return Parallel::ParallelResultType::kFinished;
          for (size_t col = 0; col < chunk.columns.size(); ++col) {
            size_t input_row = m_from_build[col] ? slot.build_row_idx : m_row;
            const auto &input = m_from_build[col] ? m_join.BuildColumns(&input_row)[m_output_columns[col]]
                                                  : m_probe.columns[m_output_columns[col]];
            if (!CopyCell(chunk.columns[col], input, input_row)) {
              context.Fail();
              return Parallel::ParallelResultType::kFinished;
            }
          }
        }
        // Duplicate keys are linked in insertion order. Number only the
        // matches, retaining the next ordinal across output batch boundaries.
        chunk.ordinals.push_back(m_base_id++);
        ++m_local_stats.output_rows;
        if (join_type == JoinType::SEMI) {
          m_mask = 0;
          m_overflow = kInvalidHashSlot;
        }
        if (chunk.ordinals.size() == capacity) return Emit(chunk);
      }

      if (!m_row_matched && (join_type == JoinType::OUTER || join_type == JoinType::ANTI) && !emit_unmatched()) {
        context.Fail();
        return Parallel::ParallelResultType::kFinished;
      }
      m_row_active = false;
      ++m_pos;
      if (chunk.ordinals.size() == capacity) return Emit(chunk);
    }
  }

 private:
  HashJoinProbeSource *m_source;
  VectorizedHashJoinIterator &m_join;
  DataChunk m_probe;
  std::pmr::string m_key;
  std::pmr::vector<size_t> m_key_columns, m_output_columns;
  std::pmr::vector<bool> m_from_build;
  std::unique_ptr<Parallel::LocalSourceState> m_child;
  PerformanceStats m_local_stats;

  bool m_probe_loaded{false};
  bool m_row_active{false};
  bool m_row_null{false};
  bool m_row_matched{false};
  bool m_child_finished{false};
  bool m_stats_merged{false};
  size_t m_pos{0};
  size_t m_row{0};
  uint64_t m_base_id{0};
  uint64_t m_hash{0};
  uint64_t m_direct_key{0};
  uint64_t m_mask{0};
  size_t m_overflow{kInvalidHashSlot};
  size_t m_bucket_index{0};
  bool m_direct_slot_key{false};
};

std::unique_ptr<Parallel::LocalSourceState> VectorizedHashJoinIterator::HashJoinProbeSource::CreateLocalState(
    Parallel::ExecutionContext &context) {
  auto child_state = child->CreateLocalState(context);
  if (!child_state) {
    if (context.Ok()) context.Fail();
    return nullptr;
  }
  auto state = std::make_unique<LocalState>(this, context);
  if (!state->Prepare()) {
    context.Fail();
    return nullptr;
  }
  state->m_child = std::move(child_state);
  return state;
}

std::unique_ptr<Parallel::ParallelSource> VectorizedHashJoinIterator::CreateParallelSource(
    ResMgmt::BoundedMemoryResource *memory, const std::pmr::vector<Field *> &fields) {
  const auto isolation = ResMgmt::work_governor().mode();
  if (!Parallel::WorkersAllowed(isolation)) return {};
  if (!m_probe_batch_input || m_build_row_image || m_probe_row_image || m_extra_condition ||
      m_join_conditions.empty() || m_stats.probe_rows != 0 || m_spilled || m_lookahead_count != 0)
    return {};

  // TABLE itself carries no map; the pseudo-table does.
  const auto field_map = [](const Field *field) -> table_map {
    return (field->table != nullptr && field->table->pos_in_table_list != nullptr)
               ? field->table->pos_in_table_list->map()
               : 0;
  };

  auto source = std::make_unique<HashJoinProbeSource>(*this, memory);
  source->output_fields.assign(fields.begin(), fields.end());
  for (auto *field : fields) {
    if (field_map(field) & m_probe_input_tables.tables_bitmap())
      source->probe_fields.push_back(field);
    else {
      bool found{false};
      for (const auto &col : m_build_columns) {
        if (col.source_field() == field) found = true;
      }
      if (!found || m_join_type == JoinType::SEMI) return {};
    }
  }

  if (m_direct_key) {
    if (m_direct_key_parts_count != m_join_conditions.size()) return {};

    for (size_t i = 0; i < m_direct_key_parts_count; ++i) {
      const DirectJoinKeyPart &part = m_direct_key_parts[i];
      Field *field = part.probe_chunk != nullptr ? part.probe_chunk->source_field() : nullptr;
      if (field == nullptr) return {};

      source->key_fields.push_back(field);
      source->key_parts.push_back(part);
      if (std::find(source->probe_fields.begin(), source->probe_fields.end(), field) == source->probe_fields.end())
        source->probe_fields.push_back(field);
    }
  } else {
    if (!m_buffered_key || m_buffered_key_parts_count != m_join_conditions.size()) return {};
    source->buffered_key = true;
    for (size_t i = 0; i < m_buffered_key_parts_count; ++i) {
      const BufferedJoinKeyPart &buffered = m_buffered_key_parts[i];
      Field *field{nullptr};
      if (buffered.is_string) {
        const DictionaryStringJoinKeyPart &part = buffered.string_part;
        field = part.probe_chunk != nullptr ? part.probe_chunk->source_field() : nullptr;
        if (field == nullptr || !part.probe_dictionary || !m_probe_string_key_caches[i]) return {};

        DictionaryJoinKeyCache &cache = *m_probe_string_key_caches[i];
        cache.Clear();
        const Compress::Dictionary &dictionary = *part.probe_dictionary;
        for (uint32_t code = 0; code < dictionary.size(); ++code) {
          uint32_t offset{0}, length{0};
          if (!cache.Resolve(code, dictionary, part.collation, part.max_character_length, part.use_padding, &offset,
                             &length))
            return {};
        }
      } else {
        field = buffered.direct.probe_chunk != nullptr ? buffered.direct.probe_chunk->source_field() : nullptr;
      }
      if (field == nullptr) return {};

      source->key_fields.push_back(field);
      source->buffered_key_parts.push_back(buffered);
      if (std::find(source->probe_fields.begin(), source->probe_fields.end(), field) == source->probe_fields.end())
        source->probe_fields.push_back(field);
    }
  }

  source->child = m_probe_batch_input->CreateParallelSource(memory, source->probe_fields);

  if (!source->child) return {};

  if (m_state == State::BUILDING_HASH_TABLE) {
    if (BuildHashTable()) return {};
    // Preserve the established ordered spill protocol when the build cannot be
    // retained. The serial adapter can continue from its fully prepared output.
    if (m_spilled && RunSpilledJoin() != 0) return {};

    m_state = State::PROBING_HASH_TABLE;
    m_curr_probe_size = 0;
    ResetProbeCursor();
  }

  if (m_spilled) return {};
  if (m_join_type == JoinType::INNER || m_join_type == JoinType::OUTER) {
    uint64_t rows{1};
    for (const auto &column : m_build_columns) rows = std::max<uint64_t>(rows, column.size());

    if (m_parallel_build) rows = std::max<uint64_t>(rows, m_hash_slots.size());

    // An unmatched outer row replaces the matches, never follows them.
    // If the full build bound overflows in a deep join, bound fanout by
    // bucket occupancy instead. This also works without a declared key.
    uint64_t stride = rows;
    const uint64_t last = source->child->MaxOrdinal();
    if (last > (UINT64_MAX - stride) / stride) {
      stride = 1;
      for (const Bucket &bucket : m_hash_buckets) {
        // Split and multi-head chains are reserved for proven unique keys.
        if (bucket.split || bucket.chained) continue;

        uint64_t count = std::popcount(bucket.used_mask);
        for (size_t slot = bucket.Overflow(0); slot != kInvalidHashSlot; slot = m_hash_slots[slot].Next()) ++count;

        stride = std::max(stride, count);
        if (last > (UINT64_MAX - stride) / stride) return {};
      }
    }
    source->ordinal_stride = stride;
  } else {
    source->ordinal_stride = 1;
  }
  return source;
}
}  // namespace Executor
}  // namespace ShannonBase
