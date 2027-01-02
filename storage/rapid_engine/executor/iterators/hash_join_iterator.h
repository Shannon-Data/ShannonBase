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
#ifndef __SHANNONBASE_HASH_JOIN_ITERATOR_H__
#define __SHANNONBASE_HASH_JOIN_ITERATOR_H__

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <optional>
#include <vector>

#include "my_dbug.h"
#include "mysqld_error.h"
#include "sql-common/my_decimal.h"
#include "sql/iterators/basic_row_iterators.h"
#include "sql/iterators/hash_join_buffer.h"
#include "sql/iterators/hash_join_chunk.h"
#include "sql/iterators/hash_join_iterator.h"
#include "sql/join_type.h"  //JoinType
#include "sql/pack_rows.h"
#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/executor/iterators/join_key.h"
#include "storage/rapid_engine/executor/iterators/runtime_join_key_set.h"
#include "storage/rapid_engine/include/rapid_arch_inf.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/resource_management/io_scheduler.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"

class Item_eq_base;

namespace ShannonBase {
namespace Executor {
// Snapshot-based policy: no hot-loop locks and no new resource reservation.
// Active/queued AP and propagation work are Rapid's workload pressure signal.
struct RuntimeBloomPolicy {
  size_t max_bytes{0};
  unsigned min_reject_percent{12};

  // Placement hysteresis: compaction needs stronger filtering than probing.
  // Resume after a selective window instead of trusting the initial sample
  // for the entire query. Division avoids overflow for arbitrary counts.
  static bool scan_pushdown_after_sample(bool active, size_t checks, size_t rejects) noexcept {
    if (checks == 0) return active;
    const size_t required = active ? checks / 2 + checks % 2 : checks - checks / 4;
    return rejects >= required;
  }

  static RuntimeBloomPolicy choose(size_t operator_limit, size_t operator_used, size_t pool_capacity, size_t pool_used,
                                   size_t pool_reserved, size_t active, bool waiting) noexcept {
    if (operator_used >= operator_limit || pool_used >= pool_capacity) return {};
    const size_t headroom = pool_capacity - std::max(pool_used, std::min(pool_reserved, pool_capacity));
    const bool pressure = waiting || headroom < pool_capacity / 4;
    const size_t share = std::clamp<size_t>(active, 1, 64);
    const size_t cap = (1024 * 1024 / share) / (pressure ? 4 : 1);
    return {std::min({operator_limit - operator_used, operator_limit / 32, headroom / 32, cap}),
            pressure || active > 1 ? 50U : 12U};
  }
};

// Query-local blocked Bloom filter. Hashes must come from the exact same
// canonical key as the hash join. A positive always needs exact comparison.
// Each lookup touches one 256-bit block; portable scalar implementation.
class RuntimeBloomFilter {
 public:
  explicit RuntimeBloomFilter(std::pmr::memory_resource *resource) : m_blocks(resource) {}

  RuntimeBloomFilter(const RuntimeBloomFilter &) = delete;
  RuntimeBloomFilter &operator=(const RuntimeBloomFilter &) = delete;

  void reset() noexcept { decltype(m_blocks)(m_blocks.get_allocator()).swap(m_blocks); }

  bool prepare(size_t keys, size_t max_bytes) noexcept {
    reset();
    if (!keys || keys > std::numeric_limits<size_t>::max() / 2) return false;

    // At least 16 bits per key. Round up to whole blocks, without overflow.
    const size_t blocks = keys / 16 + (keys % 16 != 0);
    if (blocks > std::numeric_limits<uint32_t>::max() || blocks > max_bytes / sizeof(Block)) return false;

    try {
      m_blocks.resize(blocks, Block{});
    } catch (const std::bad_alloc &) {
      reset();
      return false;
    }
    return true;
  }

  void insert(uint64_t hash) noexcept {
    if (m_blocks.empty()) return;
    auto &block = m_blocks[block_index(hash)];
    const uint32_t key = static_cast<uint32_t>(hash);
    for (size_t i = 0; i < block.size(); ++i) block[i] |= mask(key, i);
  }

  bool may_contain(uint64_t hash) const noexcept {
    if (m_blocks.empty()) return true;  // disabled filters never reject

    const auto &block = m_blocks[block_index(hash)];
    const uint32_t key = static_cast<uint32_t>(hash);
    // Blocked Bloom bit test: unroll the fixed 8 lanes instead of indexing
    // the salt table through a loop on every scanned row.
    if ((block[0] & mask(key, 0)) == 0 || (block[1] & mask(key, 1)) == 0 || (block[2] & mask(key, 2)) == 0 ||
        (block[3] & mask(key, 3)) == 0 || (block[4] & mask(key, 4)) == 0 || (block[5] & mask(key, 5)) == 0 ||
        (block[6] & mask(key, 6)) == 0 || (block[7] & mask(key, 7)) == 0)
      return false;
    return true;
  }

  size_t bytes() const noexcept { return m_blocks.capacity() * sizeof(Block); }

 private:
  using Block = std::array<uint32_t, 8>;

  size_t block_index(uint64_t hash) const noexcept {
    return ((hash >> 32) * static_cast<uint64_t>(m_blocks.size())) >> 32;
  }

  static uint32_t mask(uint32_t key, size_t lane) noexcept {
    constexpr uint32_t salts[] = {0x47b6137bU, 0x44974d91U, 0x8824ad5bU, 0xa2b7289dU,
                                  0x705495c7U, 0x2df1424bU, 0x9efc4947U, 0x5c6bfb31U};
    return uint32_t{1} << ((key * salts[lane]) >> 27);
  }

  std::pmr::vector<Block> m_blocks;
};

struct HashJoinGrowth {
  bool fits{false};
  size_t slots{0};
  size_t key_bytes{0};
  size_t peak_bytes{0};
};

// Plan the two sequential reserve() calls, including old/new overlap. Existing
// capacity costs nothing extra. Optional spare capacity must not force a spill.
inline HashJoinGrowth PlanHashJoinGrowth(size_t used, size_t limit, size_t slot_capacity, size_t key_capacity,
                                         size_t required_slots, size_t required_keys, size_t slot_width) {
  const size_t max = std::numeric_limits<size_t>::max();
  if (slot_width == 0 || used > limit || slot_capacity > max / slot_width) return {};

  const size_t old_slots = slot_capacity * slot_width;
  if (old_slots > used || key_capacity > used - old_slots) return {};

  const auto grow = [max](size_t current, size_t required) {
    constexpr size_t kInitialCapacity{64};
    constexpr size_t kGrowthFactor{2};
    if (required <= current) return current;
    size_t result = std::max<size_t>(kInitialCapacity, current);
    while (result < required) {
      if (result > max / kGrowthFactor) return required;
      result *= kGrowthFactor;
    }
    return result;
  };

  const auto attempt = [&](size_t slots, size_t keys) -> HashJoinGrowth {
    if (slots > max / slot_width) return {};
    size_t retained = used;
    size_t peak = used;
    if (slots > slot_capacity) {
      const size_t bytes = slots * slot_width;
      if (bytes > limit - retained) return {};
      peak = retained + bytes;
      retained += bytes - old_slots;
    }
    if (keys > key_capacity) {
      if (keys > limit - retained) return {};
      peak = std::max(peak, retained + keys);
    }
    return {true, slots, keys, peak};
  };

  auto plan = attempt(grow(slot_capacity, required_slots), grow(key_capacity, required_keys));
  if (plan.fits) return plan;

  return attempt(std::max(slot_capacity, required_slots), std::max(key_capacity, required_keys));
}

// this vectorized version of HashJoinIterator. The More Hash Iterator, refere to HashJoinIterator.
namespace detail {
// Policy choices and grant arithmetic for the vectorized hash join. Stored-data sizes are derived from their types.
class HashJoinParams final {
 public:
  static constexpr size_t kCapacityGrowthFactor{2};
  static constexpr size_t kAntiProbeLimit{256};
  static constexpr size_t kInitialAppendCapacity{64};  // initial vector element count, not bytes
  static constexpr size_t kAuxiliaryGrantDivisor{8};
  static constexpr size_t kSmallGrantAuxiliaryDivisor{4};
  static constexpr size_t kSpillGrantDivisor{8};

  // A partition pair and its output runs open one spill file each; a refused
  // file turns a spill into an error, so the workspace keeps a floor.
  static constexpr size_t kMinimumSpillWorkspace{256 * SHANNON_KB};
  static constexpr size_t kInputWorkspaceDivisor{8};
  static constexpr size_t kGrowthHeadroomDivisor{4};

  // One batch must be able to reach the grant it needs; a single doubling leaves
  // a large build spilling while the pool still has room.
  static constexpr size_t kMaxGrowthSteps{4};
  static constexpr size_t kMinimumJoinGrant{4 * SHANNON_MB};
  static constexpr size_t kBucketBudgetDivisor{4};
  static constexpr size_t kFinalizeCacheDivisor{4};  // leave L2 for source tuples and other operators
  static constexpr size_t kMinimumParallelWorkers{2};
  static constexpr size_t kBloomMinimumBuildRows{128};
  static constexpr double kBloomMinimumProbeRatio{2.0};
  static constexpr size_t kBloomFirstSampleRows{4 * SHANNON_KB};
  static constexpr size_t kBloomResampleRows{64 * SHANNON_KB};
  static constexpr size_t kAllocatorOverheadAllowance{CACHE_LINE_SIZE};

  // The decimal text bound also bounds its binary encoding. Include the
  // multi-column length/type byte and the NULL-safe-equality byte.
  static constexpr size_t kScalarJoinKeyBufferBytes{DECIMAL_MAX_STR_LENGTH + 2 * sizeof(uint8_t)};
  static constexpr size_t kStringJoinKeyTagsBytes{sizeof(uint32_t) + sizeof(uint8_t)};

  static size_t AntiBitmapBytes(size_t available);
  static size_t CeilDivide(size_t value, size_t divisor);
  static size_t SaturatingMultiply(size_t left, size_t right);
  static size_t InitialJoinBatchRows(const pack_rows::TableCollection &build, const pack_rows::TableCollection &probe,
                                     size_t grant, size_t lanes, bool batch_probes);
  // Keep allocation refusal local: iterator callers use status returns, and a
  // budget refusal must not escape into the SQL executor as a C++ exception.
  template <class Allocate>
  static bool AllocateJoinAux(Allocate allocate) {
    bool injected_failure{false};

    DBUG_EXECUTE_IF("rapid_join_aux_bad_alloc", { injected_failure = true; });

    if (!injected_failure && ShannonBase::Utils::Allocation(allocate)) return false;

    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash join auxiliary memory exhausted");
    return true;
  }

  // The build keeps three quarters of the grant at scale: an eighth for
  // auxiliary buffers and an eighth for spill workspace, the latter never below
  // its floor. Whatever the caller does not ask for stays in the workspace.
  struct GrantSplit {
    size_t build{0};
    size_t auxiliary{0};
    size_t spill{0};
  };
  static GrantSplit SplitJoinGrant(size_t requested, size_t grant);

  static size_t RetainedBuildLimit(size_t requested, size_t grant);
  static size_t AuxiliaryGrantFor(size_t grant);
  static size_t SpillGrantFor(size_t requested, size_t grant);
  static size_t ColumnChunkStorageBytes(const ColumnChunk &chunk, size_t capacity);
  static size_t GrowthCapacity(size_t current, size_t required);
};

// Dynamic claims can give one worker most of the input. Share the budget
// across batches, keeping the row loop and the worker scratch independent.
struct BatchMemory final : std::pmr::memory_resource {
  explicit BatchMemory(size_t limit) : budget(limit) {}

  void *do_allocate(size_t bytes, size_t alignment) override;
  void do_deallocate(void *ptr, size_t bytes, size_t alignment) override;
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
  LocalBatch(BatchMemory *memory, size_t column_bytes);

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
bool VisitFixedKeys(const LocalBatch &batch, const std::pmr::vector<ParallelKeyPart> &key_parts, Visit visit);

struct LocalBuild {
  explicit LocalBuild(BatchMemory *memory) : batches(memory) {}

  std::pmr::list<LocalBatch> batches;
  size_t input_rows{0};
};

struct RowRef {
  const LocalRow *row;
  const LocalBatch *batch;
};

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
}  // namespace detail

class VectorizedHashJoinIterator final : public RowIterator, public BatchReadable, public ResMgmt::Evictable {
  // Declared first so the reservation outlives all retained buffers.
  ResMgmt::MemoryBudget::Reservation m_memory_reservation;
  // A sub-budget of the operator grant, not another claim on global headroom.
  // It must outlive the spill files whose leases refer to it.
  ResMgmt::MemoryBudget m_spill_memory;
  // Auxiliary vectors charge capacity and simultaneous old/new allocations.
  // This resource outlives every container that uses it.
  ResMgmt::BoundedMemoryResource m_aux_memory;
  ResMgmt::BoundedMemoryResource m_build_memory;

 public:
  VectorizedHashJoinIterator(THD *thd, unique_ptr_destroy_only<RowIterator> build_input,
                             const Prealloced_array<TABLE *, 4> &build_input_tables, double estimated_build_rows,
                             unique_ptr_destroy_only<RowIterator> probe_input,
                             const Prealloced_array<TABLE *, 4> &probe_input_tables, bool store_rowids,
                             table_map tables_to_get_rowid_for, size_t max_memory_available,
                             const std::vector<HashJoinCondition> &join_conditions, bool allow_spill_to_disk,
                             JoinType join_type, const Mem_root_array<Item *> &extra_conditions,
                             HashJoinInput first_input, bool probe_input_batch_mode, uint64_t *hash_table_generation,
                             double estimated_probe_rows, double estimated_output_rows = -1.0,
                             bool preserve_probe_order = false, RuntimeJoinKeySet *key_set = nullptr,
                             Field *key_set_capture_field = nullptr);

  ~VectorizedHashJoinIterator() override;

  // Shared with the planner. A tight execution grant may reduce the bucket count.
  static constexpr size_t SlotBytes() { return sizeof(HashSlot); }
  static size_t PreferredBucketBytes(size_t rows);
  static size_t ParallelRowOverhead(bool direct_key, bool unique_build = false);
  bool Init() override;
  int Read() override;
  void SetNullRowFlag(bool is_null_row) override;
  void UnlockRow() override;

  // Memory arbitration: an operator that outgrows its floor asks the pool for
  // more before switching to the external join (grow_query_memory), and other
  // operators of the query can ask this one to free bytes. Reclaiming inside
  // the build is not safe from another frame, so Evict() only arms the flag and
  // the build loop spills at its next capacity check.
  size_t Evict(size_t target) override;
  void EndPSIBatchModeIfStarted() override;

  struct PerformanceStats {
    size_t bloom_bytes{0};
    size_t bloom_checks{0};
    size_t bloom_rejects{0};
    size_t bloom_scan_rejects{0};
    bool bloom_adaptively_disabled{false};
    size_t build_rows{0};
    size_t probe_rows{0};
    size_t build_batches{0};
    size_t probe_batches{0};
    size_t parallel_probe_batches{0};
    size_t output_rows{0};
    size_t output_row_materializations{0};
    size_t hash_slots_visited{0};
    size_t hash_key_mismatches{0};
    size_t extra_condition_row_materializations{0};
    size_t extra_condition_vector_rows{0};
    size_t join_key_row_materializations{0};
    size_t direct_join_key_rows{0};
    size_t buffered_join_key_rows{0};
    size_t key_bytes{0};
    size_t bytes_copied{0};
    size_t build_memory_limit_bytes{0};
    size_t build_memory_peak_bytes{0};
    size_t build_memory_limit_hits{0};
  };

  const PerformanceStats &GetPerformanceStats() const { return m_stats; }

  // Publish build-side join key values for a probe aggregate's key filter.
  void CaptureJoinBuildKeySet(size_t build_rows);

  VectorizedOperatorStats GetOperatorStats() const {
    VectorizedOperatorStats stats;
    stats.rows_in = m_stats.build_rows + m_stats.probe_rows;
    stats.rows_out = m_stats.output_rows;
    stats.batches = m_stats.build_batches + m_stats.probe_batches;
    stats.row_materializations = m_stats.output_row_materializations + m_stats.extra_condition_row_materializations +
                                 m_stats.join_key_row_materializations;
    stats.bytes_copied = m_stats.bytes_copied;
    stats.hash_probes = m_stats.hash_slots_visited;
    stats.hash_collisions = m_stats.hash_key_mismatches;
    // VectorizedOperatorStats already carries spill fields; fill them in rather
    // than exporting a separate counter.
    stats.spill_rows = m_spill_rows;
    stats.spill_bytes = m_spill_bytes;
    stats.scalar_fallback_rows = m_stats.extra_condition_row_materializations + m_stats.join_key_row_materializations;
    return stats;
  }

  // BatchReadable interface
  // Parents cache this decision in their own Init(), i.e. before this operator
  // has read a single row, so it cannot depend on whether the build side later
  // spills: ReadBatch() serves the ordered-merge output too.
  bool SupportsBatchRead() const override;
  std::shared_ptr<Compress::Dictionary> Dictionary(const Field *field) const override;
  int ReadBatch(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity, size_t &rows_read) override;
  bool ParallelSource() const override { return true; }
  bool IsSingletonOuter() const {
    return !m_spilled && m_join_type == JoinType::OUTER && m_join_conditions.empty() && !m_extra_condition &&
           m_hash_slots.size() == 1;
  }

  std::unique_ptr<Parallel::ParallelSource> CreateParallelSource(ResMgmt::BoundedMemoryResource *memory,
                                                                 const std::pmr::vector<Field *> &fields) override;
  bool PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row, size_t total_rows) override;

 private:
  // Parallel source adapter that lets workers probe this join's published hash state.
  // A build barrier precedes publication: only worker-local probe/output
  // buffers change afterwards, and workers never drive either SQL child
  // iterator. The definitions live in hash_join_iterator.cpp.
  class HashJoinProbeSource final : public Parallel::ParallelSource {
   public:
    HashJoinProbeSource(VectorizedHashJoinIterator &owner, ResMgmt::BoundedMemoryResource *memory);

    // Parallel::ParallelSource interface
    size_t MaxThreads() const override;

    uint64_t MaxOrdinal() const override { return child->MaxOrdinal() * ordinal_stride + ordinal_stride - 1; }

    size_t LocalStateBytes() const override;
    void CommitStats() override;
    std::unique_ptr<Parallel::LocalSourceState> CreateLocalState(Parallel::ExecutionContext &context) override;

    // Explicit borrowed-owner handle: the iterator tree that created this
    // source keeps `join` alive until every worker has joined; the source never
    // outlives its owner (the reference makes the non-null contract explicit).
    VectorizedHashJoinIterator &join;
    std::unique_ptr<Parallel::ParallelSource> child;
    uint64_t ordinal_stride{1};
    std::pmr::vector<Field *> output_fields, probe_fields, key_fields;
    std::pmr::vector<DirectJoinKeyPart> key_parts;
    std::pmr::vector<BufferedJoinKeyPart> buffered_key_parts;
    bool buffered_key{false};
    std::mutex stats_mutex;
    PerformanceStats pending_stats;

   private:
    class LocalState;
  };

  CardinalityObservation m_cardinality;
  enum class State { BUILDING_HASH_TABLE = 0, PROBING_HASH_TABLE, END_OF_ROWS };

  struct OutputRow {
    size_t build_row_idx{0};
    size_t probe_row_idx{0};
    bool is_null_complemented{false};
  };

  int ReadImpl();
  int ReadBatchImpl(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity, size_t &rows_read);
  bool PushbackBatchTailImpl(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row, size_t total_rows);

  // Build hash table from build input
  bool BuildHashTable();
  // -1: untouched input, use the serial/spilling builder; 0: published; 1: error.
  int BuildParallelHashTable();
  // Parallel build phases. Every phase has the worker-pool signature plus its
  // own context; BuildParallelHashTable schedules them by function pointer.
  bool ProcessParallelBuildBatch(void *context, const DataChunk &batch);

  const char *BuildScanPhase(THD *thd, void *context, size_t worker, const std::atomic<bool> &cancelled);
  const char *CountPhase(THD *thd, void *context, size_t worker, const std::atomic<bool> &cancelled);
  const char *ScatterPhase(THD *thd, void *context, size_t worker, const std::atomic<bool> &cancelled);
  const char *FinalizePhase(THD *thd, void *context, size_t worker, const std::atomic<bool> &cancelled);

  int BuildParallelSpill();
  int BuildAntiSummary();
  struct ParallelBuildState;
  std::unique_ptr<ParallelBuildState> m_parallel_build;
  // Resolve a canonical build row into its exclusively built column partition.
  const std::pmr::vector<ColumnChunk> &BuildColumns(size_t *row) const;
  RuntimeJoinKeySet *m_join_key_set{nullptr};
  Field *m_join_key_set_capture_field{nullptr};
  void BuildRuntimeFilter();
  void PublishBloomStats();
  RuntimeBloomPolicy RuntimeFilterPolicy() const;
  void ReassessRuntimeFilter();
  bool RejectRuntimeHash(uint64_t hash);
  bool CanPushRuntimeFilter() const;
  static int FilterScanRow(void *owner, const std::pmr::vector<ColumnChunk> &columns, size_t row);
  static int FilterScanBatch(void *owner, const std::pmr::vector<ColumnChunk> &columns, size_t rows,
                             std::pmr::vector<uint32_t> &selection);

  // Emit at most one joined row and retain the exact match position so a high
  // fanout probe row never needs a materialized output vector.
  int NextProbeOutput(OutputRow *out);
  void ResetProbeCursor();
  void AdvanceProbeRow();

  // Read batches from input iterators
  bool ReadBuildBatch(size_t anti_column, std::pmr::vector<uint8_t> &seen);
  int ReadProbeBatch();

  // Extract data from table record buffers to column chunks
  bool ExtractRowToColumnChunks(const pack_rows::TableCollection &tables, std::pmr::vector<ColumnChunk> &chunks);

  // Load data from column chunks back to table record buffers
  bool LoadRowFromColumnChunks(const std::pmr::vector<ColumnChunk> &chunks, size_t row_idx,
                               const pack_rows::TableCollection &tables);

  enum class JoinKeyResult { OK = 0, NULL_KEY, ERROR };
  JoinKeyResult BuildJoinKey(const std::pmr::vector<ColumnChunk> &columns, size_t row_idx,
                             const pack_rows::TableCollection &tables);
  bool BuildDirectJoinKey(const std::pmr::vector<ColumnChunk> &columns, size_t row_idx, JoinKeyResult *result);
  uint64_t HashJoinKeyBuffer() const;

  enum class DirectKeyResult { OK = 0, NULL_KEY, ERROR };
  using DirectKeyPart = DirectJoinKeyPart;
  bool ResolveDirectKey();
  DirectKeyResult ReadDirectKey(bool build, size_t row, uint64_t *key, uint64_t *hash) const;
  bool HashDirectKey(const std::pmr::vector<ColumnChunk> &columns, size_t row, uint64_t *hash,
                     JoinKeyResult *result) const;
  mutable const void *m_filter_columns_owner{nullptr};
  mutable size_t m_filter_columns_count{0};
  mutable bool m_filter_direct_valid{false};
  mutable std::array<const ColumnChunk *, kMaxDirectJoinKeyParts> m_filter_direct_chunks{};
  bool m_direct_key{false};
  size_t m_direct_key_parts_count{0};
  std::array<DirectKeyPart, kMaxDirectJoinKeyParts> m_direct_key_parts{};
  uint64_t m_probe_cursor_direct_key{0};
  void PrepareProbeDirectKeys();
  std::pmr::vector<uint64_t> m_probe_direct_keys{&m_aux_memory};
  std::pmr::vector<uint64_t> m_probe_direct_hashes{&m_aux_memory};
  std::pmr::vector<uint8_t> m_probe_direct_states{&m_aux_memory};
  bool m_probe_direct_prepared{false};
  int ProbeDirectBatch();
  // Scalar reads need the global build row. Batch output also uses the
  // partition-local address resolved by the worker while the slot is hot.
  struct ProbeMatch {
    size_t global_row;
    size_t local_row;
    const std::pmr::vector<ColumnChunk> *columns;
  };
  std::pmr::vector<ProbeMatch> m_probe_matches{&m_aux_memory};
  bool m_probe_matches_ready{false}, m_probe_fanout{false};
  size_t m_probe_output_pos{0};

  bool ResolveBufferedKey();
  JoinKeyResult BuildBufferedKey(bool build, const std::pmr::vector<ColumnChunk> &columns, size_t row_idx);
  void ClearBufferedKey();
  bool m_buffered_key{false};
  size_t m_buffered_key_parts_count{0};
  std::array<BufferedJoinKeyPart, kMaxBufferedJoinKeyParts> m_buffered_key_parts{};
  std::array<std::unique_ptr<DictionaryJoinKeyCache>, kMaxBufferedJoinKeyParts> m_build_string_key_caches;
  std::array<std::unique_ptr<DictionaryJoinKeyCache>, kMaxBufferedJoinKeyParts> m_probe_string_key_caches;

  // Extra condition evaluation
  bool EvaluateExtraConditions();
  void CompileExtraConditionExpression();
  bool EvaluateExtraConditionsVectorized(const std::pmr::vector<ColumnChunk> &build_columns, size_t build_row,
                                         size_t probe_row, bool *result);
  struct ExtraConditionField {
    Field *field{nullptr};
    bool from_build{false};
    size_t column_index{0};
  };
  std::unique_ptr<VectorizedExpression> m_extra_expression;
  std::pmr::vector<ExtraConditionField> m_extra_condition_fields{&m_aux_memory};
  std::pmr::vector<ColumnChunk> m_extra_condition_chunks{&m_aux_memory};

  // Initialize column chunks based on table schema
  // `row_image` selects the element width of the produced chunks: true stores a
  // full MySQL record image (Field::pack_length()), false stores IMCS
  // normalized column bytes (Util::normalized_length()). They differ for
  // VARCHAR/CHAR, so the retained build/probe columns must be built with the
  // width matching whichever input path actually fills them.
  bool InitializeColumnChunks(const pack_rows::TableCollection &tables, std::pmr::vector<ColumnChunk> &chunks,
                              size_t capacity, bool input_layout, bool row_image);
  bool SupportsDirectBatchInput(const pack_rows::TableCollection &tables, BatchReadable *source) const;
  // Batch interface of one child, or nullptr when the child serves whole rows.
  BatchReadable *ResolveBatchInput(unique_ptr_destroy_only<RowIterator> &input,
                                   const pack_rows::TableCollection &tables) const;
  bool RestoreColumn(const ColumnChunk &chunk, size_t row, bool row_image);
  bool CopyBatchColumns(std::pmr::vector<ColumnChunk> &source, size_t rows, std::pmr::vector<ColumnChunk> &destination,
                        const std::pmr::vector<uint32_t> &selection);
  bool EnsureBuildCapacity(size_t required_rows);

  // The Rapid hash join is deliberately no-spill when probe ordering is part of the physical contract. Keep all
  // build-side retained state inside the join-buffer budget and fail the operator instead of silently falling back to a
  // different join algorithm/ordering when that budget is exhausted.
  size_t CurrentBuildMemoryUsage() const;
  bool BuildMemoryWouldExceed(size_t additional_bytes) const;
  bool ReportBuildMemoryLimit();
  // Records "the build buffer cannot grow" without failing the query, so the caller can spill instead.
  bool SignalBuildOverflow();
  bool m_build_capacity_exceeded{false};
  // Grows the operator grant (doubling) and re-derives the build/aux budgets,
  // so a lone join is not pinned to join_buffer_size-derived floor. Returns
  // true when the grant actually grew.
  bool GrowBuildBudget();
  void TrimBuildBudget();
  // Called between build batches: grows proactively while the build still fits.
  void MaybeGrowBuildBudget();

  bool m_in_build_loop{false};
  bool m_evict_requested{false};
  bool m_build_growth_exhausted{false};

  // Ordered external spill (grace hash + ordinal merge)
  // Reached when the build side outgrows join_buff_size on the preserves_probe_order path -- previously a hard error
  // (TPC-H q18's ER 3877). Build and probe rows are partitioned to disk by join-key hash; each partition is then joined
  // in memory and its results written to a run tagged with the probe row's ordinal. Because probe rows enter their
  // partition in probe order, every run is already ordinal-sorted, so a k-way merge over the runs restores exact probe
  // order -- which is the whole reason this path cannot use an ordinary unordered spill.
  struct SpillFile {
    SpillFile(THD *query, ResMgmt::MemoryBudget::Reservation grant, size_t buffer_bytes)
        : thd(query), memory(std::move(grant)), file("rpdhj", query, buffer_bytes) {}
    SpillFile(const SpillFile &) = delete;
    SpillFile &operator=(const SpillFile &) = delete;

    bool valid() const { return file.valid(); }

    bool RewindForRead();
    THD *thd;

    // The file owns its IO_CACHE buffer; CreateSpillFile() charges it.
    ResMgmt::MemoryBudget::Reservation memory;
    ResMgmt::TempFile file;
    uint64_t records{0};
    size_t bytes_written{0};
  };

  // Merge cursor: one pending record per run, smallest ordinal wins.
  struct MergeHead {
    bool valid{false};
    uint64_t ordinal{0};
    bool null_complemented{false};
    SpillFile *run{nullptr};
  };

  // Poll cancellation once per 256 rows/slots without division in hot loops.
  static constexpr size_t kCancellationCheckInterval{256};
  static constexpr size_t kCancellationCheckMask = kCancellationCheckInterval - 1;
  static_assert((kCancellationCheckInterval & kCancellationCheckMask) == 0);
  // Low hash bits address buckets; spill partitions use independent high bits.
  static constexpr unsigned kSpillHashBitOffset{32};
  static constexpr unsigned kSpillPartitionBits{4};
  static constexpr size_t kSpillFanout = size_t{1} << kSpillPartitionBits;
  size_t m_initial_spill_fanout{kSpillFanout};
  unsigned m_initial_spill_bits{kSpillPartitionBits};
  static constexpr size_t kMaxSpillDepth{6};
  static constexpr uint64_t kSpillHashSeed{0x9E3779B97F4A7C15ULL};

  // Rows are fixed-width per column, so a serialized row is just, per column,
  // one null byte followed by chunk.width() payload bytes. No length prefix is
  // needed and the layout is recovered from the chunk vector itself.
  static size_t SerializedRowBytes(const std::pmr::vector<ColumnChunk> &chunks);
  bool AppendSerializedRow(const std::pmr::vector<ColumnChunk> &chunks, size_t row_idx, size_t *offset,
                           bool force_null = false);
  bool BuildSpillZeroBuildRow();
  bool EnsureSpillBuffer(size_t needed);

  void ClearExtraConditionExpression();
  bool CheckCancelled();
  // Workspace share of one spill file's IO_CACHE buffer.
  size_t SpillFileBufferBytes() const;
  std::unique_ptr<SpillFile> CreateSpillFile();
  // Returns the spill file in `slot`, creating it on demand; nullptr on failure.
  SpillFile *EnsureSpillFile(std::unique_ptr<SpillFile> *slot);
  bool PrepareInputWorkspace();
  bool WriteSpillRaw(SpillFile *file, const void *data, size_t length);
  bool WriteSpillRow(SpillFile *file, const std::pmr::vector<ColumnChunk> &chunks, size_t row_idx);
  bool WriteSpillProbeRecord(SpillFile *file, uint64_t ordinal, bool null_complemented,
                             const std::pmr::vector<ColumnChunk> &chunks, size_t row_idx);
  bool ReadSpillRaw(SpillFile *file, void *data, size_t length, size_t *read);
  bool ReadSpillRow(SpillFile *file, std::pmr::vector<ColumnChunk> &chunks, bool *eof);

  bool ResetHashTable(double expected_rows);
  /// Grow the buckets and re-link when the build side outgrew the estimate.
  /// Best-effort: a memory refusal keeps the smaller table, correct but
  /// slower. Build-time only -- m_hash_bucket_tails is freed afterwards.
  void GrowHashTableIfNeeded();
  bool IndexBuildRow(size_t row_idx, bool *overflowed, uint64_t *out_hash);

  size_t SpillPartitionIndex(uint64_t hash, size_t depth) const;
  bool SpillBuildRange(size_t first_row, size_t row_count);
  bool BeginBuildSpill(size_t buffered_rows);
  bool PartitionProbeInput();
  SpillFile *NewOutputRun();
  int ProcessPartitionPair(SpillFile *build_file, SpillFile *probe_file, size_t depth);
  // Reads up to m_batch_size rows of a probe partition into m_probe_columns
  // and their ordinals into m_probe_ordinals, setting m_curr_probe_size.
  bool ReadProbePartitionBatch(SpillFile *probe_file);
  // One merge record: ordinal, null-complement marker, probe image, build
  // image (zero-filled when null-complemented).
  int WriteOutputRecord(SpillFile *output, uint64_t ordinal, bool null_complemented, size_t probe_row_idx,
                        size_t build_row_idx);
  // Joins the probe partition against the build rows currently resident in the hash table, into a run of its own.
  //
  // `in_flags`/`out_flags` carry the blockwise fallback's cross-block state: one byte per probe row of the partition,
  // in partition order, saying whether that row has matched in any block so far. Both are null for an ordinary
  // single-pass join, which needs no such state because one pass sees the whole build side. `logical_type` is the
  // join's real type, which the blockwise caller cannot leave in m_join_type -- see ProcessPartitionPairBlockwise().
  int StreamProbePartition(SpillFile *probe_file, SpillFile *in_flags = nullptr, SpillFile *out_flags = nullptr,
                           JoinType logical_type = JoinType::INNER);
  // Emits the null-complemented output OUTER/ANTI owe to probe rows that
  // matched in no block at all.
  int EmitUnmatchedProbeRows(SpillFile *probe_file, SpillFile *flags);
  // Last resort when re-splitting can no longer break a partition up.
  int ProcessPartitionPairBlockwise(SpillFile *build_file, SpillFile *probe_file);
  int RepartitionAndProcess(SpillFile *build_file, SpillFile *probe_file, size_t depth);
  int ProcessSpilledPartitions();
  // Runs the whole on-disk phase (probe partitioning, per-partition joins and
  // the ordered merge) and publishes the spill profile. Shared by Read() and
  // ReadBatch(), which both enter it from BUILDING_HASH_TABLE.
  int RunSpilledJoin();
  bool RefillMergeHead(MergeHead *head);
  // `null_complemented`, when non-null, receives whether the emitted row is an  OUTER/ANTI null-complement, which a
  // batch consumer needs in order to append NULLs for the build columns instead of reading the zero-filled image.
  // `materialize` loads the row into the table record buffers, which only a Read() caller needs; a batch caller copies
  // straight out of the merge scratch chunks, exactly as the non-spilled batch path copies out of
  // m_build_columns/m_probe_columns without touching a record buffer.
  int NextMergedOutput(bool *have_row, bool *null_complemented = nullptr, bool materialize = true);
  int NextUnorderedOutput(bool *have_row, bool *null_complemented, bool materialize);

  bool m_spilled{false};
  size_t m_spill_rows{0};
  size_t m_spill_bytes{0};
  bool m_spill_output_ready{false};
  uint64_t m_probe_ordinal_counter{0};
  std::array<std::unique_ptr<SpillFile>, kSpillFanout> m_build_partitions;
  std::array<std::unique_ptr<SpillFile>, kSpillFanout> m_probe_partitions;
  // One run per joined partition pair, including every child produced by recursive re-splitting. It is deliberately NOT
  // indexed by partition: a child's results must land in a run of their own, because the merge's whole correctness
  // argument is that each run is ordinal-ascending. Appending a child's output to its parent's run would concatenate
  // two ascending sequences into one that is not, and the merge would then emit whole runs in order instead of
  // interleaving them.
  std::pmr::vector<std::unique_ptr<SpillFile>> m_output_runs{&m_aux_memory};
  // Probe rows whose join key is NULL never match; for OUTER/ANTI they still
  // have to appear, null-complemented, at their own ordinal. They are written
  // here in probe order and merged like any other run.
  std::unique_ptr<SpillFile> m_unmatched_run;
  // Ordinal of each row currently held in m_probe_columns, so an output can be
  // tagged with the position the row had in the original probe stream.
  std::pmr::vector<uint64_t> m_probe_ordinals{&m_aux_memory};
  // Scratch single-row chunks used to rehydrate a merged output record.
  std::pmr::vector<ColumnChunk> m_merge_build_row{&m_aux_memory};
  std::pmr::vector<ColumnChunk> m_merge_probe_row{&m_aux_memory};
  std::pmr::vector<MergeHead> m_merge_heads{&m_aux_memory};
  std::pmr::vector<uchar> m_spill_zero_build{&m_aux_memory};
  // Per-probe-row scratch for one batch of a blockwise pass: the flags read
  // from the previous block, and what matched in this one.
  std::pmr::vector<uint8_t> m_block_prev_flags{&m_aux_memory};
  std::pmr::vector<uint8_t> m_block_matched{&m_aux_memory};
  // Reusable scratch for one column's payload while reading a spilled row.
  std::pmr::vector<uchar> m_spill_row_buffer{&m_aux_memory};
  void UpdateBuildMemoryPeak();
  bool EnsureHashCapacity(size_t required_slots, size_t required_keys, bool *overflowed);

 private:
  unique_ptr_destroy_only<RowIterator> m_build_input;
  unique_ptr_destroy_only<RowIterator> m_probe_input;
  BatchReadable *m_build_batch_input{nullptr};
  BatchReadable *m_probe_batch_input{nullptr};

  // Table collections for managing input tables
  pack_rows::TableCollection m_build_input_tables;
  pack_rows::TableCollection m_probe_input_tables;

  std::pmr::vector<HashJoinCondition> m_join_conditions{&m_aux_memory};
  bool m_aux_initialization_failed{false};
  JoinType m_join_type{JoinType::INNER};
  size_t m_max_memory_available{0};
  size_t m_batch_size{0};
  bool m_allow_spill_to_disk{false};
  bool m_preserve_probe_order{false};
  bool m_unordered_spill{false};
  size_t m_unordered_run_index{0};
  SpillFile *m_unordered_run{nullptr};
  bool m_probe_input_batch_mode{false};
  table_map m_tables_to_get_rowid_for;
  HashJoinInput m_first_input;

  State m_state;
  PerformanceStats m_stats;

  // Use ColumnChunk for vectorized data storage
  std::pmr::vector<ColumnChunk> m_build_columns{&m_build_memory};
  std::pmr::vector<ColumnChunk> m_probe_columns{&m_aux_memory};
  std::pmr::vector<uint64_t> m_anti_summary{&m_build_memory};
  size_t m_anti_key{0}, m_anti_value{0};
  std::pmr::vector<ColumnChunk> m_build_batch_columns{&m_aux_memory};
  std::pmr::vector<ColumnChunk> m_probe_batch_columns{&m_aux_memory};
  std::pmr::vector<uint32_t> m_build_selection{&m_aux_memory}, m_probe_selection{&m_aux_memory};
  size_t m_pending_build_rows{0};

  // Cache-friendly hash table: one bucket holds a full SIMD compare of 16-bit
  // hash tags, the slot each tag refers to, and an overflow chain for the rare
  // bucket that outgrows its inline slots. Keys live in one byte arena.
  static constexpr size_t kInvalidHashSlot = std::numeric_limits<size_t>::max();

#if defined(SHANNON_VECTORIZE_SUPPORT) && defined(SHANNON_VECTOR_WIDTH)
  // One 16-bit tag per vector lane, so probing compares the whole bucket once.
  static constexpr size_t kBucketSlots = SHANNON_VECTOR_WIDTH / (8 * sizeof(uint16_t));
#else
  // No vector to compare with: fill one cache line with 8-byte alignment units.
  static constexpr size_t kBucketSlots = CACHE_LINE_SIZE / sizeof(uint64_t);
#endif
  static_assert(kBucketSlots >= 4 && (kBucketSlots & (kBucketSlots - 1)) == 0,
                "Rapid join bucket tags must fill whole vectors");

  struct SHANNON_ALIGNAS Bucket {
    uint16_t tag[kBucketSlots]{};
    uint32_t slot[kBucketSlots]{};
    uint32_t overflow{0};
    uint32_t overflow_tail{0};
    uint16_t used_mask{0};  // bits set for occupied inline slots
    bool split{false};
    bool chained{false};

    static size_t Chain(uint64_t hash) { return (hash >> 32) & (kBucketSlots - 1); }

    // Unique builds can use the tail word as a second chain head.
    size_t Overflow(uint64_t hash) const {
      const uint32_t head = chained ? slot[Chain(hash)] : (split && (hash >> 63) ? overflow_tail : overflow);
      return head ? head - 1 : kInvalidHashSlot;
    }
  };

  // Direct keys occupy the offset word. Only buffered keys need a length,
  // stored immediately before the bytes in the in-memory key arena.
  struct HashSlot {
    uint64_t hash{0};
    uint64_t key_offset{0};
    uint32_t build_row_idx{0};
    uint32_t next{UINT32_MAX};

    size_t Next() const { return next == UINT32_MAX ? kInvalidHashSlot : next; }
  };
  static_assert(sizeof(HashSlot) == 24);

  bool BufferedKeyEquals(const HashSlot &slot, const void *key, size_t length) const;

  std::pmr::vector<Bucket> m_hash_buckets{&m_build_memory};
  std::pmr::vector<HashSlot> m_hash_slots{&m_build_memory};
  std::pmr::vector<uchar> m_hash_key_arena{&m_build_memory};
  RuntimeBloomFilter m_bloom{&m_build_memory};

  std::vector<std::unique_ptr<Imcs::Predicate>> m_probe_range;
  bool m_bloom_active{false};
  bool m_probe_batch_filtered{false};
  bool m_bloom_pushdown_disabled{false};
  size_t m_pushdown_checks{0}, m_pushdown_rejects{0};
  size_t m_bloom_sample_checks{0}, m_bloom_sample_rejects{0};
  size_t m_hash_table_size{0};      // Number of buckets, power-of-two.
  size_t m_build_row_footprint{0};  // Bytes per indexed build row, fixed at Init().

  // Three quarters full cuts bucket memory by a third while the SIMD tag mask
  // still keeps probe compares selective; a tighter build budget degrades
  // further instead of spilling.
  static constexpr size_t kPreferredLoadFactor = (kBucketSlots * 3) / 4;
  static constexpr size_t kMaxLoadFactor{kBucketSlots};
  static constexpr size_t kMinHashBuckets{1024};

  // ResetHashTable()'s ceiling, repeated so growth cannot step past it.
  static constexpr size_t kMaxHashBuckets = 1ULL << 28;

  // Indexed bytes per build row: slot, one machine word of key, and the column
  // values the join retains for output.
  size_t BuildRowFootprint() const { return m_build_row_footprint; }

  // Bucket count for the rows indexed so far, honouring the build grant.
  size_t BucketCountFor(size_t rows) const;

  // 16-bit tag from the high hash bits; odd, so an empty slot's zero never matches.
  static uint16_t BucketTag(uint64_t hash) { return static_cast<uint16_t>((hash >> 48) | 1u); }

  // Bit i is set when inline slot i carries the tag, one vector compare per bucket.
  static uint64_t BucketTagMask(const Bucket &bucket, uint16_t tag) {
#if defined(SHANNON_X86_PLATFORM) && (defined(__SSE2__) || defined(_M_X64))
    // A fixed eight-lane bucket needs no per-row ISA dispatch or tail loop.
    if constexpr (kBucketSlots == 8) return Utils::SIMD::bucket_tag_mask_sse2(bucket.tag, tag);
#endif
    return Utils::SIMD::bucket_tag_mask(bucket.tag, kBucketSlots, tag);
  }

  // Links one indexed slot into its bucket, inline while a slot is free.
  static void LinkSlot(Bucket *buckets, HashSlot *slots, size_t bucket_idx, size_t slot_idx, uint64_t hash,
                       bool unique = false);

  // Resumable probe cursor.  Retained state is O(1) regardless of join
  // fanout; m_join_key_buffer remains stable until the current probe row is
  // fully consumed.
  size_t m_probe_cursor_row{0};
  // The row-mode child's continuation state lives in TABLE::record buffers.
  // Output materialization can overwrite them before the next batch refill.
  size_t m_probe_resume_row{kInvalidHashSlot};
  size_t m_probe_cursor_slot{kInvalidHashSlot};
  // Inline bucket candidates still to test for the current probe row.
  uint64_t m_probe_cursor_mask{0};
  size_t m_probe_cursor_bucket{kInvalidHashSlot};
  uint64_t m_probe_cursor_hash{0};
  bool m_probe_cursor_key_ready{false};
  bool m_probe_cursor_found_match{false};

  // Batch processing state
  size_t m_curr_build_size{0};
  size_t m_curr_probe_size{0};
  // Set when ReadBuildBatch()/ExtractRowToColumnChunks() hits a real error (e.g. ColumnChunk capacity exceeded because
  // m_estimated_build_rows under-estimated the build side).  Distinguishes "real error" from  "clean EOF" so
  // BuildHashTable() doesn't silently proceed with a partially-built hash table.
  bool m_build_error{false};
  // Extra conditions
  Item *m_extra_condition;
  // Buffer for join key construction
  std::pmr::vector<char> m_join_key_storage{&m_aux_memory};
  std::pmr::vector<char> m_dictionary_decode{&m_aux_memory};
  const Field *m_restore_field{nullptr};
  std::shared_ptr<Compress::Dictionary> m_restore_dictionary;
  String m_join_key_buffer;
  // Hash table generation for optimization
  uint64_t *m_hash_table_gen{nullptr};
  uint64_t m_last_hash_table_gen{0};

  // Estimated build row count (from optimizer), used for dynamic bucket sizing.
  double m_estimated_build_rows{0.0};
  double m_estimated_probe_rows{0.0};

  // True when m_build_columns/m_probe_columns store MySQL record images because the corresponding input is row-mode.
  // Such chunks cannot be handed to a ReadBatch() caller that sized its own chunks by Util::normalized_length().
  bool m_columns_hold_row_images{false};
  bool m_build_row_image{false};
  bool m_probe_row_image{false};

  // BatchReadable lookahead buffer
  // When PushbackBatchTail pushes rows back, they are stored here so the
  // next ReadBatch() drains them first.
  std::pmr::vector<ColumnChunk> m_lookahead_chunks{&m_aux_memory};
  size_t m_lookahead_count{0};
  size_t m_lookahead_start{0};

  // Pre-built index mapping: col_chunks[i] → (source vector, column index). Built once per ReadBatch call (when the
  // caller-supplied chunk layout changes) and reused across rows.
  struct ChunkMapping {
    const std::pmr::vector<ColumnChunk> *source_columns;  // &m_build_columns or &m_probe_columns
    size_t source_col_idx;                                // index within source_columns
  };

  std::pmr::vector<ChunkMapping> m_chunk_map{&m_aux_memory};  // indexed by col_chunks position
};
}  // namespace Executor
}  // namespace ShannonBase
#endif  // __SHANNONBASE_HASH_JOIN_ITERATOR_H__
