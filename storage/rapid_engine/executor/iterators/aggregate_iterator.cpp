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

#include "storage/rapid_engine/executor/iterators/aggregate_iterator.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>

#include <xxhash.h>

#include "include/my_base.h"

#include "sql/dd/cache/dictionary_client.h"
#include "sql/debug_sync.h"
#include "sql/iterators/timing_iterator.h"  // NewIterator
#include "sql/sql_class.h"
#include "sql/sql_executor.h"
#include "sql/sql_optimizer.h"
#include "sql/sql_tmp_table.h"  // create_ondisk_from_heap, instantiate_tmp_table
#include "sql/table.h"          // empty_record

#include "storage/innobase/include/dict0dd.h"
#include "storage/rapid_engine/dpu/operator.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/optimizer/optimizer.h"
#include "storage/rapid_engine/resource_management/io_scheduler.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
namespace {
// COUNT only inspects the NULL bitmap, so a byte view of the first `rows`
// bytes is sufficient even when the underlying SQL values are wider.
Dpu::Status DeviceCount(const ColumnChunk &chunk, size_t rows, size_t &answer, ResMgmt::BoundedMemoryResource &memory) {
  if (!rows || !chunk.valid() || !chunk.get_null_mask()) return Dpu::Status::UNCLAIMED;

  Dpu::ColumnView column{chunk.data_fast(0), chunk.get_null_mask()->data, rows, 1, Dpu::ElementType::UINT8};
  Dpu::KernelRequest request;
  request.kernel = Dpu::KernelId::COUNT_NON_NULL;
  request.inputs = &column;
  request.input_count = 1;
  request.result_type = Dpu::ElementType::UINT64;
  uint64_t result = 0;
  const auto status = Dpu::ExecuteWithBudget(request, {&result, sizeof(result)}, memory);

  if (status == Dpu::Status::OK) answer = result;

  if (status == Dpu::Status::ERROR) my_error(ER_INTERNAL_ERROR, MYF(0), "Rapid device COUNT failed");
  return status;
}

template <class T>
Dpu::Status DeviceMinMax(const ColumnChunk &chunk, size_t rows, bool minimum, T &answer,
                         ResMgmt::BoundedMemoryResource &memory) {
  // Unsigned fields and all SQL encodings other than raw LONG/LONGLONG retain
  // their existing host conversion and comparison path.
  if (!rows || !chunk.valid() || !chunk.source_field() || chunk.source_field()->is_unsigned() ||
      chunk.width() != sizeof(T))
    return Dpu::Status::UNCLAIMED;

  Dpu::ColumnView column{chunk.data_fast(0), chunk.get_null_mask() ? chunk.get_null_mask()->data : nullptr, rows,
                         sizeof(T), sizeof(T) == 4 ? Dpu::ElementType::INT32 : Dpu::ElementType::INT64};
  Dpu::KernelRequest request;

  request.kernel = minimum ? Dpu::KernelId::MIN : Dpu::KernelId::MAX;
  request.inputs = &column;
  request.input_count = 1;
  request.result_type = column.type;

  const auto status = Dpu::ExecuteWithBudget(request, {&answer, sizeof(answer)}, memory);
  if (status == Dpu::Status::ERROR) my_error(ER_INTERNAL_ERROR, MYF(0), "Rapid device MIN/MAX failed");
  return status;
}

inline bool IsHashGroupSortKeyType(enum_field_types type) {
  // CHAR/VARCHAR and the temporal family both have a shared definition in Utils;
  // nothing here needs a local list any more.
  return Utils::Util::is_string(type) || Utils::Util::is_datetime(type);
}

// Upper bound on what Field::make_sort_key() writes for `field`. For a string
// that is the collation's transform length, which may exceed the stored width;
// for everything else the packed width, which is the bound filesort uses.
inline size_t HashGroupSortKeyLength(const Field *field) {
  const CHARSET_INFO *cs = field->charset();
  if (cs != nullptr && field->result_type() == STRING_RESULT) return cs->coll->strnxfrmlen(cs, field->field_length);
  return field->pack_length();
}

// Types whose packed image is a canonical fixed-width encoding of the value:
// two equal values of the same field always pack to identical bytes, so the
// bytes serve directly as an equality key. Without this a DECIMAL key costs a
// my_decimal2string() per row, and a temporal key a make_sort_key().
inline bool IsRawBytesGroupKeyType(enum_field_types type) {
  return type == MYSQL_TYPE_NEWDECIMAL || Utils::Util::is_datetime(type);
}

inline bool IsBatchGroupKeyFieldType(enum_field_types type) {
  // Integers encode straight from the chunk. DECIMAL and the temporal types go
  // through the raw-bytes path, which is why NEWDECIMAL is not listed here: it
  // is already part of IsRawBytesGroupKeyType().
  //
  // The temporal types are fixed-width and non-string, so the batch path encodes
  // them from the chunk like any other packed value. Excluding them dropped the
  // whole aggregate to ROW input on a DATE key.
  return Utils::Util::is_integer(type) || IsRawBytesGroupKeyType(type);
}

inline void AppendGroupKeyNullMarker(std::pmr::string *key, bool is_null) {
  const char null_marker = is_null ? 1 : 0;
  key->append(&null_marker, sizeof(null_marker));
}

inline void AppendGroupKeyTypeTag(std::pmr::string *key, enum_field_types type) {
  const auto tag = static_cast<uint8_t>(type);
  key->append(pointer_cast<const char *>(&tag), sizeof(tag));
}

inline void AppendGroupKeyRawBytes(std::pmr::string *key, enum_field_types type, const uchar *data, size_t width) {
  AppendGroupKeyTypeTag(key, type);
  const uint32_t length = static_cast<uint32_t>(width);
  key->append(pointer_cast<const char *>(&length), sizeof(length));
  key->append(pointer_cast<const char *>(data), width);
}

inline void AppendGroupKeyInt(std::pmr::string *key, longlong value) {
  key->append(pointer_cast<const char *>(&value), sizeof(value));
}

inline void AppendGroupKeyDouble(std::pmr::string *key, double value) {
  if (value == 0.0) value = 0.0;
  if (std::isnan(value)) value = std::numeric_limits<double>::quiet_NaN();
  key->append(pointer_cast<const char *>(&value), sizeof(value));
}

inline bool AppendGroupKeySortKey(std::pmr::string *key, Field *field) {
  if (!IsHashGroupSortKeyType(field->type())) return true;

  const size_t bytes = HashGroupSortKeyLength(field);
  if (bytes == 0) return true;

  const size_t offset = key->size();
  key->append(sizeof(uint32_t) + bytes, '\0');
  const size_t written = field->make_sort_key(pointer_cast<uchar *>(key->data()) + offset + sizeof(uint32_t), bytes);
  if (written > bytes) return true;

  const uint32_t length = static_cast<uint32_t>(written);
  std::memcpy(key->data() + offset, &length, sizeof(length));
  key->resize(offset + sizeof(uint32_t) + written);
  return false;
}

bool AppendGroupKeyValue(std::pmr::string *key, Field *field) {
  const enum_field_types type = field->type();
  // Must stay byte-identical to the batch encoder: a spill/rebuild pass mixes keys built by both.
  if (IsRawBytesGroupKeyType(type)) {
    AppendGroupKeyRawBytes(key, type, field->data_ptr(), field->pack_length());
    return false;
  }

  AppendGroupKeyTypeTag(key, type);
  if (Utils::Util::is_integer(type)) {
    AppendGroupKeyInt(key, field->val_int());
    return false;
  }
  // Float keys only: DECIMAL is encoded from its packed bytes above, and
  // routing it through val_real() here would both lose precision and emit bytes
  // the batch encoder never produces (see the byte-identical requirement).
  if (Utils::Util::is_binary_float(type)) {
    AppendGroupKeyDouble(key, field->val_real());
    return false;
  }
  return AppendGroupKeySortKey(key, field);
}
}  // namespace

bool IsHashGroupKeyFieldType(enum_field_types type) {
  // Integers and DECIMAL are encoded directly. FLOAT/DOUBLE are encodable but
  // stay out: grouping on a binary float is not a shape worth routing here, and
  // excluding it keeps this list equal to what the optimizer used to allow plus
  // the sort-key types.
  if (Utils::Util::is_integer(type) || type == MYSQL_TYPE_NEWDECIMAL) return true;
  return IsHashGroupSortKeyType(type);
}

VectorizedAggregateIterator::HashSpillFile::HashSpillFile(const void *query,
                                                          ResMgmt::BoundedMemoryResource::Reservation charge)
    : storage(std::move(charge)), file("rpdagg", query) {
  if (file && setvbuf(file, buffer.data(), _IOFBF, buffer.size())) {
    file.close();
  }
}

bool VectorizedAggregateIterator::HashSpillFile::RewindForRead() {
  if (file == nullptr) return true;
  // fseek() is also the required synchronization point when switching an update stream from writes to reads;
  // unlike fflush(), it is valid here even when the same spill file has just been consumed by a previous merge pass.
  std::clearerr(file);
  return std::fseek(file, 0, SEEK_SET) != 0;
}

size_t VectorizedAggregateIterator::HashGroupFixedBytes(size_t aggregate_count) {
  // The unordered index retains a hash, group index, link and bucket share.
  return sizeof(HashGroupState) + aggregate_count * sizeof(HashAggregateState) +
         sizeof(std::pair<const uint64_t, size_t>) + kHashIndexNodePointers * sizeof(void *);
}

VectorizedAggregateIterator::VectorizedAggregateIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source,
                                                         JOIN *join, pack_rows::TableCollection tables, bool rollup,
                                                         AggregateStrategy strategy, ORDER *hash_output_order,
                                                         double expected_rows, size_t hash_memory_limit)
    : RowIterator(thd),
      m_memory_reservation(ResMgmt::reserve_query_memory(thd, ResMgmt::QueryMemoryOperator::kHashAggregate,
                                                         std::max<size_t>(hash_memory_limit, 4 * 1024 * 1024))),
      m_aux_memory(m_memory_reservation.bytes() - std::min(hash_memory_limit, m_memory_reservation.bytes() / 2)),
      m_source(std::move(source)),
      m_join(join),
      m_rollup(rollup),
      m_tables(std::move(tables)),
      m_strategy(strategy),
      m_hash_output_order(hash_output_order),
      m_state(READING_FIRST_ROW),
      m_seen_eof(false),
      m_save_nullinfo(0),
      m_last_unchanged_grp_item_idx(0),
      m_current_rollup_pos(-1),
      m_output_slice(-1) {
  m_hash_memory_limit = std::min(hash_memory_limit, m_memory_reservation.bytes() / 2);
  m_expected_hash_groups = expected_rows;

  // Calculate optimal batch size based on expected data
  if (expected_rows > 0) {
    size_t est_batch_size = static_cast<size_t>(std::min(expected_rows / 10.0, 2048.0));
    m_vectorizer.opt_batch_size = std::clamp(est_batch_size, m_min_batch_size, m_max_batch_size);
  }

  InitializeVectorization();
  ResMgmt::register_evictable(thd, ResMgmt::QueryMemoryOperator::kHashAggregate, this);
}

VectorizedAggregateIterator::HashStatsReportGuard::~HashStatsReportGuard() {
  if (*arena != nullptr)
    stats->hash_memory_peak_bytes = std::max(stats->hash_memory_peak_bytes, (*arena)->memory.peak_bytes());

  RapidMonitor::rapid_counter_vectorized_aggregate_hash_stats(
      stats->hash_batch_input_rows, stats->hash_row_materializations, stats->dict_code_cache_hits,
      stats->dict_code_cache_misses, stats->hash_memory_peak_bytes);
  RAPID_COUNT(query_vectorized_aggregate_scaled_values_total, stats->hash_scaled_values);
  RAPID_COUNT(query_vectorized_aggregate_scalar_decimal_values_total, stats->hash_scalar_decimal_values);
}

VectorizedAggregateIterator::~VectorizedAggregateIterator() { ResMgmt::unregister_evictable(this); }

void VectorizedAggregateIterator::GrowHashBudget() {
  if (m_hash_spilled || m_hash_growth_exhausted || m_evict_requested || m_hash_arena == nullptr ||
      m_hash_memory_limit == 0)
    return;

  const size_t used = m_hash_arena->memory.used_bytes();
  // Grow at half, not three quarters: a single new group inserts its index node,
  // key and state in one step, and a container doubling can ask for more than the
  // remaining quarter. Growing early keeps growth off the bad_alloc path, where
  // the update has already been partially applied and can only be rolled back.
  if (used < m_hash_memory_limit / 2) return;

  const size_t current = m_memory_reservation.bytes();
  if (current == 0) {
    m_hash_growth_exhausted = true;
    return;
  }

  const size_t want = current > SIZE_MAX / 2 ? current : current * 2;
  size_t granted = current;
  // The governor may allocate STL metadata while collecting eviction victims.
  // Preserve any partial grant obtained before that metadata allocation failed.
  if (!ShannonBase::Utils::TryAllocation([&] {
        granted =
            ResMgmt::grow_query_memory(m_memory_reservation, ResMgmt::QueryMemoryOperator::kHashAggregate, want, this);
      })) {
    granted = m_memory_reservation.bytes();
  }

  if (granted <= current) {
    m_hash_growth_exhausted = true;
    return;
  }
  // The constructor splits the grant in half: hash arena, then everything else
  // (row images, spill buffers). Keep that split as the grant grows.
  m_hash_memory_limit = granted / 2;
  m_aux_memory.set_limit(std::max<size_t>(granted - m_hash_memory_limit, m_aux_memory.used()));
  if (m_hash_arena != nullptr) m_hash_arena->memory.set_limit_bytes(m_hash_memory_limit);
  m_stats.hash_memory_limit_bytes = m_hash_memory_limit;
}

size_t VectorizedAggregateIterator::Evict(size_t target) {
  // Groups are live from the first update until the merge pass finishes, and
  // Flushing is only safe in the input loop. Record the requested reduction;
  // the next row/batch boundary spills existing states and returns the grant.
  if (m_strategy != AggregateStrategy::HASH) return SHANNON_SUCCESS;

  m_evict_requested = true;
  m_evict_target = std::max(m_evict_target, target);
  if (m_hash_groups_built) {
    // Output is already built: the only safe immediate reclamation is unused
    // reservation. Lowering its limits does not move any live group or row.
    const size_t before = m_memory_reservation.bytes();
    ReclaimHashBudget();
    return before - m_memory_reservation.bytes();
  }

  return SHANNON_SUCCESS;
}

void VectorizedAggregateIterator::ReclaimHashBudget() {
  const size_t current = m_memory_reservation.bytes();
  // Keep both a minimum rebuild arena and room beyond the currently live
  // auxiliary buffers for spill records and file state.
  constexpr size_t slack = 64 * SHANNON_KB;
  const size_t aux = m_aux_memory.used();
  const size_t hash = m_hash_arena != nullptr ? m_hash_arena->memory.used_bytes() : 0;
  const size_t live = std::max(aux, hash);
  const size_t minimum = live > (SIZE_MAX / 2 - slack) ? current : (live + slack) * 2;
  const size_t retained = std::min(current, std::max({ResMgmt::system_memory_limits().operation, minimum, 2 * slack}));
  const size_t released = std::min(m_evict_target, current - retained);

  if (released != 0) {
    const size_t next = current - released;
    m_hash_memory_limit = std::min(m_hash_memory_limit, next / 2);
    m_aux_memory.set_limit(next - m_hash_memory_limit);
    if (m_hash_arena != nullptr) m_hash_arena->memory.set_limit_bytes(m_hash_memory_limit);
    m_stats.hash_memory_limit_bytes = m_hash_memory_limit;
    m_memory_reservation.release_bytes(released);
    DBUG_SIGNAL_WAIT_FOR(thd(), "rapid_pause_hash_after_reclaim", "rapid_hash_after_reclaim_ready",
                         "rapid_hash_after_reclaim_continue");
  }
  m_evict_requested = false;
  m_evict_target = 0;
}

int VectorizedAggregateIterator::HandleHashMemoryPressure(size_t packed_row_capacity) {
  DBUG_EXECUTE_IF("rapid_test_hash_reclaim", {
    if (!m_hash_spilled && !m_evict_requested && m_hash_arena != nullptr && !m_hash_arena->groups.empty() &&
        m_memory_reservation.bytes() > ResMgmt::system_memory_limits().operation)
      Evict(SIZE_MAX);
  });

  if (!m_evict_requested) return SHANNON_SUCCESS;

  if (m_hash_spilled) {
    // Between input batches there is no live rebuild arena; a later pressure
    // request can still recover unused grant after the initial spill.
    if (m_hash_arena == nullptr) ReclaimHashBudget();
    return SHANNON_SUCCESS;
  }

  if (m_hash_arena == nullptr) return SHANNON_SUCCESS;

  DBUG_SIGNAL_WAIT_FOR(thd(), "rapid_pause_hash_before_reclaim", "rapid_hash_before_reclaim_ready",
                       "rapid_hash_before_reclaim_continue");

  if (!m_hash_arena->groups.empty()) return BeginHashSpill(packed_row_capacity, false);
  ReclaimHashBudget();
  return SHANNON_SUCCESS;
}

std::unique_ptr<VectorizedAggregateIterator::HashArena> VectorizedAggregateIterator::CreateHashArena() {
  ResMgmt::BoundedMemoryResource::Reservation charge;
  if (!charge.try_acquire(&m_aux_memory, sizeof(HashArena))) return nullptr;

  return std::unique_ptr<HashArena>(new (std::nothrow) HashArena(m_hash_memory_limit, std::move(charge)));
}

bool VectorizedAggregateIterator::SaveNextGroupRow() {
  // Init() pre-sized the buffer, so this only fails if the row image no longer
  // fits; callers must then abort instead of consuming a stale image.
  if (!PrepareBudgetedString(&m_first_row_next_grp, &m_first_row_next_storage, ComputeRowSizeUpperBound(m_tables)) ||
      StoreFromTableBuffers(m_tables, &m_first_row_next_grp)) {
    m_first_row_next_grp.length(0);
    return AllocationError("Rapid aggregate next group row allocation failed");
  }

  return false;
}

bool VectorizedAggregateIterator::Init() { return InitImpl(); }

bool VectorizedAggregateIterator::InitImpl() {
  m_parallel_output = m_parallel_attempted = false;
  m_evict_requested = false;
  m_evict_target = 0;
  m_hash_growth_exhausted = false;
  m_scaled_aggregate = true;

  DBUG_EXECUTE_IF("rapid_disable_scaled_aggregate", { m_scaled_aggregate = false; });

  if (!m_memory_reservation) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid query memory reservation exhausted");
    return true;
  }

  DBUG_EXECUTE_IF("rapid_iterator_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid iterator allocation failure");
    return true;
  });

  // Identical initialization to original AggregateIterator
  ut_a(!m_join->tmp_table_param.precomputed_group_by);

  // Closing the prior execution publishes its counters, including when the
  // parent stopped reading before EOF.
  m_hash_stats_guard.reset();

  m_current_rollup_pos = -1;
  SetRollupLevel(INT_MAX);

  // Restore table buffers if re-executing (e.g. correlated subquery)
  if (!m_first_row_next_grp.is_empty()) {
    LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_next_grp.ptr()));
    m_first_row_next_grp.length(0);
  }

  if (!PrepareBudgetedString(&m_first_row_this_grp, &m_first_row_this_storage, ComputeRowSizeUpperBound(m_tables)) ||
      !PrepareBudgetedString(&m_first_row_next_grp, &m_first_row_next_storage, ComputeRowSizeUpperBound(m_tables)))
    return AllocationError("Rapid aggregate representative row buffers allocation failed");

  if (m_source->Init()) return true;

  // Probe : does the source implement BatchReadable?
  m_batch_source = dynamic_cast<BatchReadable *>(m_source.get());
  if (m_batch_source == nullptr) m_batch_source = dynamic_cast<BatchReadable *>(m_source->real_iterator());
  // Implementing BatchReadable is not the same as being able to serve a batch
  // in this execution; see BatchReadable::SupportsBatchRead().
  if (m_batch_source != nullptr && !m_batch_source->SupportsBatchRead()) m_batch_source = nullptr;
  m_source_supports_batch = (m_batch_source != nullptr);

  // Set output slice for HAVING evaluation
  if (!(m_join->implicit_grouping || m_join->group_optimized_away) && !thd()->lex->using_hypergraph_optimizer()) {
    m_output_slice = m_join->get_ref_item_slice();
  }

  // Initialize state
  m_seen_eof = false;
  m_save_nullinfo = 0;
  m_last_unchanged_grp_item_idx = 0;
  m_state = READING_FIRST_ROW;

  // Reset vectorization state
  m_vectorizer.reset();
  m_vectorizer.analysis_complete = false;
  m_batch_chunks_initialized = false;
  m_expression_chunk_scratch.clear();
  m_source_batch_columns = 0;
  m_streaming_batch_pos = m_streaming_batch_rows = 0;
  m_streaming_batch_eof = false;
  m_streaming_group_chunks.clear();
  m_field_to_batch_chunk_idx.clear();
  m_batch_dictionaries.clear();
  m_group_key_fields.clear();
  m_group_key_fields_resolved = false;

  m_hash_groups_built = false;
  m_dict_code_cache_disabled = false;
  m_hash_group_output_idx = 0;
  m_hash_spilled = false;
  m_hash_spill_output_read = 0;

  for (auto &partition : m_hash_spill_partitions) partition.reset();
  m_hash_spill_output.reset();

  // Destroy the previous execution's arena wholesale. This releases every
  // retained key/group/index allocation and also resets the memory counter.
  m_hash_arena.reset();
  m_hash_key_scratch.clear();

  if (m_strategy == AggregateStrategy::HASH) {
    if (m_join->group_fields.is_empty() || m_rollup) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash aggregate received an incompatible physical input plan");
      return true;
    }

    /*
     * HASH is the physical aggregation algorithm. BatchReadable is only a
     * transport capability of the child iterator edge. Keep HASH semantics in
     * both cases and choose the ingestion path from the concrete child at
     * runtime. Never fall back from HASH to STREAMING merely because the child
     * is row-only.
     */
    m_hash_input_mode = m_source_supports_batch ? HashInputMode::BATCH : HashInputMode::ROW;
    DBUG_EXECUTE_IF("rapid_hash_aggregate_row_input", m_hash_input_mode = HashInputMode::ROW;);

    m_vectorizer.can_vectorize_curr_grp = AnalyzeAggregatesForVectorization();
    m_vectorizer.analysis_complete = true;
    if (thd()->is_error()) return true;

    if (!ValidateHashAggregatePlan()) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
               "Rapid hash aggregate received unsupported GROUP BY or aggregate expressions");
      return true;
    }

    if (m_hash_memory_limit == 0) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash aggregate memory limit is zero");
      return true;
    }

    /*
     * Construct a fresh arena for every execution. This is deliberately done
     * after source Init()/plan validation but before any group state is built.
     * std::make_unique only allocates the small fixed HashArena object itself;
     * every cardinality-dependent allocation made by index/groups and their
     * nested buffers is routed through HashMemoryResource.
     */
    m_hash_arena = CreateHashArena();
    if (!m_hash_arena) return AllocationError("Rapid aggregate hash arena allocation failed");

    // Batch chunks are needed only by the batch ingestion path. A row-only
    // child already materializes the current row in TABLE::record/Field.
    if (m_hash_input_mode == HashInputMode::BATCH) {
      if (SetupBatchChunks()) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash aggregate auxiliary memory exhausted");
        return true;
      }
      if (!CanMaterializeBatchRows() || !CanBuildHashGroupKeyFromBatch() ||
          (HasExpressionAggregate() && !CanEvaluateExpressionsFromBatch()))
        m_hash_input_mode = HashInputMode::ROW;
    }
  }

  // Clear stats
  m_stats = VectorizationStats{};
  m_hash_next_ordinal = 0;
  if (m_strategy == AggregateStrategy::HASH) {
    m_stats.hash_memory_limit_bytes = m_hash_memory_limit;
    m_hash_stats_guard.emplace(&m_stats, &m_hash_arena);
  }

  return false;
}

int VectorizedAggregateIterator::Read() { return ReadImpl(); }

int VectorizedAggregateIterator::ReadImpl() {
  DBUG_EXECUTE_IF("rapid_aggregate_aux_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid aggregate auxiliary memory exhausted");
    return 1;
  });

  if (!m_parallel_attempted && m_strategy != AggregateStrategy::HASH && m_join->group_fields.is_empty()) {
    m_parallel_attempted = true;
    const int parallel = TryBuildParallelGroups();
    if (parallel == 1) return 1;
    if (parallel == SHANNON_SUCCESS) {
      m_parallel_output = m_hash_groups_built = true;
      SortHashGroupsForOutput();
    }
  }

  if (m_strategy == AggregateStrategy::HASH || m_parallel_output) {
    const int result = ReadHashAggregate();
    if (result != 0) m_hash_stats_guard.reset();
    return result;
  }

  switch (m_state) {
    case READING_FIRST_ROW: {
      int err = m_source->Read();
      if (err == SHANNON_EOF) {
        m_seen_eof = true;
        m_state = DONE_OUTPUTTING_ROWS;

        if (m_join->grouped || m_join->group_optimized_away) {
          SetRollupLevel(m_join->send_group_parts);
          return SHANNON_EOF;
        }

        // No GROUP BY — output a single row with aggregate results for zero input rows
        for (Item *item : *m_join->get_current_fields()) {
          if (!item->hidden || (item->type() == Item::SUM_FUNC_ITEM &&
                                down_cast<Item_sum *>(item)->aggr_query_block == m_join->query_block)) {
            item->no_rows_in_result();
          }
        }
        if (m_join->clear_fields(&m_save_nullinfo)) return 1;
        for (Item_sum **item = m_join->sum_funcs; *item != nullptr; ++item) (*item)->clear();
        if (m_output_slice != -1) m_join->set_ref_item_slice(m_output_slice);
        return SHANNON_SUCCESS;
      }

      if (err != 0) return err;

      (void)update_item_cache_if_changed(m_join->group_fields);

      if (SaveNextGroupRow()) return kFatalError;
      m_last_unchanged_grp_item_idx = 0;

      if (!m_vectorizer.analysis_complete) {
        m_vectorizer.can_vectorize_curr_grp = AnalyzeAggregatesForVectorization();
        if (thd()->is_error()) return kFatalError;
        m_vectorizer.analysis_complete = true;
      }

      m_state = PROCESSING_CURRENT_GROUP;
    }
      [[fallthrough]];

    case PROCESSING_CURRENT_GROUP:
    case LAST_ROW_STARTED_NEW_GROUP: {
      SetRollupLevel(m_join->send_group_parts);
      swap(m_first_row_this_grp, m_first_row_next_grp);
      m_first_row_this_storage.swap(m_first_row_next_storage);
      LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_this_grp.ptr()));

      for (Item_sum **item = m_join->sum_funcs; *item != nullptr; ++item) {
        if (m_rollup
                ? down_cast<Item_rollup_sum_switcher *>(*item)->reset_and_add_for_rollup(m_last_unchanged_grp_item_idx)
                : (*item)->reset_and_add())
          return 1;
      }

      const size_t expression_count =
          std::count_if(m_vectorizer.aggregate_infos.begin(), m_vectorizer.aggregate_infos.end(),
                        [](const auto &info) { return info.value_expr != nullptr; });
      m_stats.expression_scalar_rows += expression_count;
      RAPID_COUNT(query_scalar_expression_rows_total, expression_count);

      int result = ProcessCurrentGroupTraditional();
      if (result != 0) return result;
      if (m_output_slice != -1) m_join->set_ref_item_slice(m_output_slice);
      return SHANNON_SUCCESS;
    } break;
    case OUTPUTTING_ROLLUP_ROWS: {
      SetRollupLevel(m_current_rollup_pos - 1);
      if (m_current_rollup_pos <= m_last_unchanged_grp_item_idx) {
        m_state = m_seen_eof ? DONE_OUTPUTTING_ROWS : LAST_ROW_STARTED_NEW_GROUP;
      }
      if (m_output_slice != -1) m_join->set_ref_item_slice(m_output_slice);
      return SHANNON_SUCCESS;
    } break;
    case DONE_OUTPUTTING_ROWS: {
      if (m_save_nullinfo != 0) {
        m_join->restore_fields(m_save_nullinfo);
        m_save_nullinfo = 0;
      }
      SetRollupLevel(INT_MAX);
      return SHANNON_EOF;
    }
  }

  ut_a(false);
  return 1;
}

bool VectorizedAggregateIterator::ValidateHashAggregatePlan() const {
  if (!m_vectorizer.can_vectorize_curr_grp || m_join->group_fields.is_empty()) return false;

  for (const Cached_item &cached : m_join->group_fields) {
    Item *item = cached.get_item();
    if (item == nullptr || item->type() != Item::FIELD_ITEM) return false;
    Field *field = down_cast<Item_field *>(item)->field;
    if (field == nullptr || !IsHashGroupKeyFieldType(field->type())) return false;
  }

  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (!info.vectorizable) return false;
    switch (info.type) {
      case Item_sum::COUNT_FUNC:
      case Item_sum::SUM_FUNC:
      case Item_sum::MIN_FUNC:
      case Item_sum::MAX_FUNC:
        break;
      case Item_sum::AVG_FUNC: {
        // The hash-group finalizer hands Item_sum_avg the accumulated sum and
        // count directly, so every numeric type the accumulator supports is
        // exact -- no finalized average is squeezed back through the source
        // Field. Keep this type set aligned with IsSimpleAggregate().
        const Field *f = info.source_field;
        if (f == nullptr || f->is_flag_set(UNSIGNED_FLAG)) return false;
        if (!Utils::Util::is_numeric(f->type())) return false;
      } break;
      default:
        return false;
    }
  }
  return true;
}

int VectorizedAggregateIterator::ReadHashAggregate() {
  if (!m_hash_groups_built) {
    if (m_hash_arena == nullptr) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash aggregate has no bounded memory arena");
      return 1;
    }

    if (BuildHashGroups() != 0) {
      if (!thd()->is_error())
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash aggregate could not process its input");
      return 1;
    }

    if (!m_hash_spilled) {
      SortHashGroupsForOutput();
      if (m_hash_arena != nullptr)
        m_stats.hash_memory_peak_bytes = std::max(m_stats.hash_memory_peak_bytes, m_hash_arena->memory.peak_bytes());
    }
    m_hash_groups_built = true;
  }

  DBUG_EXECUTE_IF("rapid_test_hash_output_reclaim", {
    if (!m_hash_spilled && m_memory_reservation.bytes() > ResMgmt::system_memory_limits().operation) {
      DBUG_SET("-d,rapid_test_hash_output_reclaim");
      const size_t released = Evict(SIZE_MAX);
      assert(released > 0);
      DBUG_SIGNAL_WAIT_FOR(thd(), "rapid_pause_hash_output_reclaim", "rapid_hash_output_reclaim_ready",
                           "rapid_hash_output_reclaim_continue");
    }
  });

  if (m_hash_spilled) {
    if (m_hash_spill_output == nullptr || m_hash_spill_output_read >= m_hash_spill_output->records) {
      m_seen_eof = true;
      m_state = DONE_OUTPUTTING_ROWS;
      return SHANNON_EOF;
    }

    SpillGroupState group(&m_aux_memory);
    std::pmr::vector<uchar> row(&m_aux_memory);
    HashSpillRecordType type;
    if (ReadHashSpillRecord(m_hash_spill_output.get(), &type, &group, &row) || type != HashSpillRecordType::STATE) {
      return ReportHashSpillError("could not read finalized spill output");
    }
    ++m_hash_spill_output_read;

    if (MaterializeSpillGroup(group) != 0) return 1;
    if (m_output_slice != -1) m_join->set_ref_item_slice(m_output_slice);
    ++m_stats.rows_out;
    return SHANNON_SUCCESS;
  }

  if (m_hash_arena == nullptr) return 1;
  auto &groups = m_hash_arena->groups;
  if (m_hash_group_output_idx >= groups.size()) {
    m_seen_eof = true;
    m_state = DONE_OUTPUTTING_ROWS;
    return SHANNON_EOF;
  }

  if (MaterializeHashGroup(groups[m_hash_group_output_idx++]) != 0) return 1;
  if (m_output_slice != -1) m_join->set_ref_item_slice(m_output_slice);
  ++m_stats.rows_out;
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::HashMemoryLimitExceeded() {
  if (m_hash_arena && m_hash_arena->memory.last_failure() == ResMgmt::AllocationFailure::kPoolExhausted) {
    AllocationError("Rapid aggregate memory pool exhausted");
    return kFatalError;
  }
  ++m_stats.hash_memory_limit_hits;
  if (m_hash_arena != nullptr) {
    m_stats.hash_memory_peak_bytes = std::max(m_stats.hash_memory_peak_bytes, m_hash_arena->memory.peak_bytes());
  }
  return kHashNeedSpill;
}

std::unique_ptr<VectorizedAggregateIterator::HashSpillFile> VectorizedAggregateIterator::CreateHashSpillFile() {
  ResMgmt::BoundedMemoryResource::Reservation charge;
  if (!charge.try_acquire(&m_aux_memory, sizeof(HashSpillFile) + sizeof(FILE) + 1024)) return nullptr;
  auto file = std::unique_ptr<HashSpillFile>(new (std::nothrow) HashSpillFile(thd(), std::move(charge)));
  if (!file || !file->valid()) return nullptr;
  return file;
}

int VectorizedAggregateIterator::ReportHashSpillError(const char *reason) {
  if (thd()->is_error()) return 1;
  const size_t used_bytes = m_hash_arena != nullptr ? m_hash_arena->memory.used_bytes() : 0;
  const size_t requested_bytes = m_hash_arena != nullptr ? m_hash_arena->memory.failed_allocation_bytes() : 0;
  char message[512];
  snprintf(
      message, sizeof(message),
      "Rapid hash aggregate spill failed: %s; limit=%zu bytes, used=%zu bytes, requested=%zu bytes, peak=%zu bytes",
      reason ? reason : "unknown error", m_hash_memory_limit, used_bytes, requested_bytes,
      m_stats.hash_memory_peak_bytes);
  my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), message);
  return 1;
}

bool VectorizedAggregateIterator::WriteHashSpillRaw(HashSpillFile *file, const void *data, size_t length) {
  if (length == 0) return false;
  if (file == nullptr || file->file == nullptr || data == nullptr) return true;

  ResMgmt::SpillIoScope io(thd(), file->file);
  if (!io) return true;
  if (!file->file.append(data, length)) return true;

  file->bytes_written += length;
  m_stats.hash_spill_bytes_written += length;
  return false;
}

bool VectorizedAggregateIterator::ReadHashSpillRaw(HashSpillFile *file, void *data, size_t length) const {
  if (length == 0) return false;
  if (file == nullptr || file->file == nullptr) return true;
  ResMgmt::SpillIoScope io(thd(), file->file);
  if (!io) return true;
  return data == nullptr || std::fread(data, 1, length, file->file) != length;
}

bool VectorizedAggregateIterator::WriteHashSpillBlob(HashSpillFile *file, const uchar *data, size_t length) {
  const uint64_t length64 = static_cast<uint64_t>(length);
  if (WriteHashSpillRaw(file, &length64, sizeof(length64))) return true;
  return length != 0 && WriteHashSpillRaw(file, data, length);
}

bool VectorizedAggregateIterator::ReadHashSpillBlob(HashSpillFile *file, std::pmr::vector<uchar> *data) const {
  if (data == nullptr) return true;

  uint64_t length{0};
  if (ReadHashSpillRaw(file, &length, sizeof(length)) || length > static_cast<uint64_t>(m_hash_memory_limit) ||
      length > static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
    return true;

  if (!ShannonBase::Utils::Reserve(*data, static_cast<size_t>(length)))
    return AllocationError("Rapid aggregate spill blob allocation failed");
  data->resize(static_cast<size_t>(length));
  return length != 0 && ReadHashSpillRaw(file, data->data(), static_cast<size_t>(length));
}

bool VectorizedAggregateIterator::ReadHashSpillString(HashSpillFile *file, std::pmr::string *data) const {
  if (data == nullptr) return true;

  uint64_t length{0};
  if (ReadHashSpillRaw(file, &length, sizeof(length)) || length > static_cast<uint64_t>(m_hash_memory_limit) ||
      length > static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
    return true;

  if (!ShannonBase::Utils::Reserve(*data, static_cast<size_t>(length)))
    return AllocationError("Rapid aggregate spill string allocation failed");
  data->resize(static_cast<size_t>(length));
  return length != 0 && ReadHashSpillRaw(file, data->data(), static_cast<size_t>(length));
}

bool VectorizedAggregateIterator::WriteHashSpillDecimal(HashSpillFile *file, const my_decimal &value) {
  const int32_t intg = value.intg;
  const int32_t frac = value.frac;
  const uint8_t sign = value.sign() ? 1 : 0;
  // DECIMAL_BUFF_LENGTH digit words fully describe the coefficient; `buf` points
  // at those words for a well-formed my_decimal.
  return WriteHashSpillRaw(file, &intg, sizeof(intg)) || WriteHashSpillRaw(file, &frac, sizeof(frac)) ||
         WriteHashSpillRaw(file, &sign, sizeof(sign)) ||
         WriteHashSpillRaw(file, value.buf, DECIMAL_BUFF_LENGTH * sizeof(decimal_digit_t));
}

bool VectorizedAggregateIterator::ReadHashSpillDecimal(HashSpillFile *file, my_decimal *value) const {
  if (value == nullptr) return true;
  int32_t intg{0}, frac{0};
  uint8_t sign{0};
  // *value is a live my_decimal: its `buf` already points at its own internal
  // buffer. Fill that buffer in place and never touch `buf` itself.
  if (ReadHashSpillRaw(file, &intg, sizeof(intg)) || ReadHashSpillRaw(file, &frac, sizeof(frac)) ||
      ReadHashSpillRaw(file, &sign, sizeof(sign)) ||
      ReadHashSpillRaw(file, value->buf, DECIMAL_BUFF_LENGTH * sizeof(decimal_digit_t)))
    return true;

  value->intg = intg;
  value->frac = frac;
  value->len = DECIMAL_BUFF_LENGTH;
  value->decimal_t::sign = (sign != 0);
  return false;
}

bool VectorizedAggregateIterator::WriteHashSpillRow(HashSpillFile *file, std::string_view key, const uchar *row,
                                                    size_t row_length, uint64_t ordinal) {
  const uint8_t record_type = static_cast<uint8_t>(HashSpillRecordType::ROW);
  const uint64_t key_length = static_cast<uint64_t>(key.size());
  if (WriteHashSpillRaw(file, &record_type, sizeof(record_type)) ||
      WriteHashSpillRaw(file, &key_length, sizeof(key_length)) ||
      (key_length != 0 && WriteHashSpillRaw(file, key.data(), key.size())) ||
      WriteHashSpillRaw(file, &ordinal, sizeof(ordinal)) || WriteHashSpillBlob(file, row, row_length))
    return true;

  ++file->records;
  return false;
}

bool VectorizedAggregateIterator::WriteHashSpillState(HashSpillFile *file, const HashGroupState &group) {
  const uint8_t record_type = static_cast<uint8_t>(HashSpillRecordType::STATE);
  const uint64_t key_length = static_cast<uint64_t>(group.key.size());
  const uint32_t aggregate_count = static_cast<uint32_t>(group.aggregates.size());
  const uint32_t order_count = static_cast<uint32_t>(group.order_values.size());

  if (WriteHashSpillRaw(file, &record_type, sizeof(record_type)) ||
      WriteHashSpillRaw(file, &key_length, sizeof(key_length)) ||
      (key_length != 0 && WriteHashSpillRaw(file, group.key.data(), group.key.size())) ||
      WriteHashSpillBlob(file, group.representative_row.data(), group.representative_row.size()) ||
      WriteHashSpillRaw(file, &group.first_ordinal, sizeof(group.first_ordinal)) ||
      WriteHashSpillRaw(file, &aggregate_count, sizeof(aggregate_count)))
    return true;

  for (const HashAggregateState &state : group.aggregates) {
    my_decimal total;
    if (state.decimal_value && state.decimal_sum.Get(&total)) return true;
    const uint8_t has_value = state.has_value ? 1 : 0;
    const uint8_t decimal_value = state.decimal_value ? 1 : 0;
    if (WriteHashSpillRaw(file, &state.count, sizeof(state.count)) ||
        WriteHashSpillRaw(file, &has_value, sizeof(has_value)) ||
        WriteHashSpillRaw(file, &decimal_value, sizeof(decimal_value)) ||
        WriteHashSpillRaw(file, &state.real_sum, sizeof(state.real_sum)) || WriteHashSpillDecimal(file, total) ||
        WriteHashSpillBlob(file, state.extremum.data(), state.extremum.size()))
      return true;
  }

  if (WriteHashSpillRaw(file, &order_count, sizeof(order_count))) return true;
  for (const HashGroupOrderValue &value : group.order_values) {
    const uint8_t is_null = value.is_null ? 1 : 0;
    if (WriteHashSpillRaw(file, &is_null, sizeof(is_null)) ||
        WriteHashSpillBlob(file, value.data.data(), value.data.size()))
      return true;
  }

  ++file->records;
  return false;
}

bool VectorizedAggregateIterator::WriteHashSpillState(HashSpillFile *file, const SpillGroupState &group) {
  const uint8_t record_type = static_cast<uint8_t>(HashSpillRecordType::STATE);
  const uint64_t key_length = static_cast<uint64_t>(group.key.size());
  const uint32_t aggregate_count = static_cast<uint32_t>(group.aggregates.size());
  const uint32_t order_count = static_cast<uint32_t>(group.order_values.size());

  if (WriteHashSpillRaw(file, &record_type, sizeof(record_type)) ||
      WriteHashSpillRaw(file, &key_length, sizeof(key_length)) ||
      (key_length != 0 && WriteHashSpillRaw(file, group.key.data(), group.key.size())) ||
      WriteHashSpillBlob(file, group.representative_row.data(), group.representative_row.size()) ||
      WriteHashSpillRaw(file, &group.first_ordinal, sizeof(group.first_ordinal)) ||
      WriteHashSpillRaw(file, &aggregate_count, sizeof(aggregate_count)))
    return true;

  for (const SpillAggregateState &state : group.aggregates) {
    const uint8_t has_value = state.has_value ? 1 : 0;
    const uint8_t decimal_value = state.decimal_value ? 1 : 0;
    if (WriteHashSpillRaw(file, &state.count, sizeof(state.count)) ||
        WriteHashSpillRaw(file, &has_value, sizeof(has_value)) ||
        WriteHashSpillRaw(file, &decimal_value, sizeof(decimal_value)) ||
        WriteHashSpillRaw(file, &state.real_sum, sizeof(state.real_sum)) ||
        WriteHashSpillDecimal(file, state.decimal_sum) ||
        WriteHashSpillBlob(file, state.extremum.data(), state.extremum.size()))
      return true;
  }

  if (WriteHashSpillRaw(file, &order_count, sizeof(order_count))) return true;
  for (const SpillOrderValue &value : group.order_values) {
    const uint8_t is_null = value.is_null ? 1 : 0;
    if (WriteHashSpillRaw(file, &is_null, sizeof(is_null)) ||
        WriteHashSpillBlob(file, value.data.data(), value.data.size()))
      return true;
  }

  ++file->records;
  return false;
}

bool VectorizedAggregateIterator::ReadHashSpillRecord(HashSpillFile *file, HashSpillRecordType *type,
                                                      SpillGroupState *state, std::pmr::vector<uchar> *row) {
  if (file == nullptr || type == nullptr || state == nullptr || row == nullptr) return true;

  state->clear();
  row->clear();

  uint8_t record_type = 0;
  if (ReadHashSpillRaw(file, &record_type, sizeof(record_type)) ||
      (record_type != static_cast<uint8_t>(HashSpillRecordType::ROW) &&
       record_type != static_cast<uint8_t>(HashSpillRecordType::STATE)))
    return true;
  *type = static_cast<HashSpillRecordType>(record_type);

  if (ReadHashSpillString(file, &state->key)) return true;

  if (*type == HashSpillRecordType::ROW) {
    // The replay keeps the row's scan position so it can still adopt the same
    // representative an in-memory build would have chosen.
    if (ReadHashSpillRaw(file, &state->first_ordinal, sizeof(state->first_ordinal))) return true;
    return ReadHashSpillBlob(file, row);
  }

  if (ReadHashSpillBlob(file, &state->representative_row) ||
      ReadHashSpillRaw(file, &state->first_ordinal, sizeof(state->first_ordinal)))
    return true;

  uint32_t aggregate_count = 0;
  if (ReadHashSpillRaw(file, &aggregate_count, sizeof(aggregate_count)) ||
      aggregate_count != m_vectorizer.aggregate_infos.size())
    return true;

  state->aggregates.clear();
  if (!ShannonBase::Utils::Reserve(state->aggregates, aggregate_count))
    return AllocationError("Rapid aggregate spill aggregates allocation failed");
  for (size_t i = 0; i < aggregate_count; ++i) state->aggregates.emplace_back(state->memory);

  for (SpillAggregateState &aggregate : state->aggregates) {
    uint8_t has_value = 0;
    uint8_t decimal_value = 0;
    if (ReadHashSpillRaw(file, &aggregate.count, sizeof(aggregate.count)) ||
        ReadHashSpillRaw(file, &has_value, sizeof(has_value)) ||
        ReadHashSpillRaw(file, &decimal_value, sizeof(decimal_value)) ||
        ReadHashSpillRaw(file, &aggregate.real_sum, sizeof(aggregate.real_sum)) ||
        ReadHashSpillDecimal(file, &aggregate.decimal_sum) || ReadHashSpillBlob(file, &aggregate.extremum))
      return true;
    aggregate.has_value = (has_value != 0);
    aggregate.decimal_value = (decimal_value != 0);
  }

  uint32_t expected_order_count = 0;
  for (ORDER *order = m_hash_output_order; order != nullptr; order = order->next) ++expected_order_count;

  uint32_t order_count = 0;
  if (ReadHashSpillRaw(file, &order_count, sizeof(order_count)) || order_count != expected_order_count) return true;
  state->order_values.clear();
  if (!ShannonBase::Utils::Reserve(state->order_values, order_count))
    return AllocationError("Rapid aggregate spill order_values allocation failed");
  for (size_t i = 0; i < order_count; ++i) state->order_values.emplace_back(state->memory);

  for (SpillOrderValue &value : state->order_values) {
    uint8_t is_null = 0;
    if (ReadHashSpillRaw(file, &is_null, sizeof(is_null)) || ReadHashSpillBlob(file, &value.data)) return true;

    value.is_null = (is_null != 0);
    if (value.is_null && !value.data.empty()) return true;
  }

  return false;
}

size_t VectorizedAggregateIterator::HashSpillPartitionForKey(std::string_view key, size_t depth) const {
  static_assert((kHashSpillFanout & (kHashSpillFanout - 1)) == 0, "spill fanout must be a power of two");
  constexpr uint64_t kSeedBase = 0x9E3779B97F4A7C15ULL;
  const uint64_t seed = kSeedBase ^ (static_cast<uint64_t>(depth + 1) * 0xD6E8FEB86659FD93ULL);
  const uint64_t hash = XXH64(key.data(), key.size(), seed);
  const size_t fanout = depth == 0 ? m_initial_spill_fanout : kHashSpillFanout;
  return static_cast<size_t>(hash) & (fanout - 1);
}

int VectorizedAggregateIterator::BeginHashSpill(size_t packed_row_capacity, bool spill_current_row,
                                                uint64_t current_ordinal) {
  if (m_hash_spilled) return spill_current_row ? SpillCurrentInputRow(packed_row_capacity, current_ordinal) : 0;
  if (m_hash_arena == nullptr) return ReportHashSpillError("bounded arena disappeared before spill");

  if (m_hash_arena->groups.empty())
    return ReportHashSpillError("a single hash group cannot fit within the configured memory limit");

  const double groups = static_cast<double>(m_hash_arena->groups.size());
  const double estimated_bytes =
      static_cast<double>(m_hash_arena->memory.used_bytes()) / groups * std::max(m_expected_hash_groups, groups * 2);
  m_initial_spill_fanout = ResMgmt::initial_spill_fanout(estimated_bytes, m_hash_memory_limit);

  for (const HashGroupState &group : m_hash_arena->groups) {
    std::string_view key(group.key.data(), group.key.size());
    const size_t partition_idx = HashSpillPartitionForKey(key, 0);
    if (m_hash_spill_partitions[partition_idx] == nullptr) {
      m_hash_spill_partitions[partition_idx] = CreateHashSpillFile();
      if (m_hash_spill_partitions[partition_idx] == nullptr)
        return ReportHashSpillError("could not create a temporary spill partition");
      ++m_stats.hash_spill_partitions;
    }
    if (WriteHashSpillState(m_hash_spill_partitions[partition_idx].get(), group))
      return ReportHashSpillError("could not write an in-memory aggregate state to spill");

    ++m_stats.hash_spill_groups;
    RapidMonitor::rapid_counter_vectorized_aggregate_spill_row();
  }

  m_hash_spilled = true;
  m_hash_arena.reset();
  if (m_evict_requested) ReclaimHashBudget();
  return spill_current_row ? SpillCurrentInputRow(packed_row_capacity, current_ordinal) : 0;
}

int VectorizedAggregateIterator::SpillCurrentInputRow(size_t packed_row_capacity, uint64_t input_ordinal) {
  std::pmr::string key(&m_aux_memory);
  if (BuildHashGroupKey(&key)) return 1;

  std::pmr::vector<char> packed_storage(&m_aux_memory);
  String packed_row;
  if (!PrepareBudgetedString(&packed_row, &packed_storage,
                             std::max(packed_row_capacity, ComputeRowSizeUpperBound(m_tables))))
    return 1;
  if (StoreFromTableBuffers(m_tables, &packed_row)) return 1;

  const size_t partition_idx = HashSpillPartitionForKey(key, 0);
  if (m_hash_spill_partitions[partition_idx] == nullptr) {
    m_hash_spill_partitions[partition_idx] = CreateHashSpillFile();
    if (m_hash_spill_partitions[partition_idx] == nullptr)
      return ReportHashSpillError("could not create a temporary spill partition");
    ++m_stats.hash_spill_partitions;
  }

  if (WriteHashSpillRow(m_hash_spill_partitions[partition_idx].get(), key,
                        pointer_cast<const uchar *>(packed_row.ptr()), packed_row.length(), input_ordinal))
    return ReportHashSpillError("could not write an input row to spill");

  ++m_stats.hash_spill_rows;
  RapidMonitor::rapid_counter_vectorized_aggregate_spill_row();
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::LoadHashSpillState(const SpillGroupState &state) {
  if (m_hash_arena == nullptr || state.aggregates.size() != m_vectorizer.aggregate_infos.size()) return 1;

  const uint64_t hash = XXH64(state.key.data(), state.key.size(), 0);
  const auto range = m_hash_arena->index.equal_range(hash);
  for (auto it = range.first; it != range.second; ++it) {
    if (it->second >= m_hash_arena->groups.size()) return 1;
    if (HashKeysEqual(m_hash_arena->groups[it->second].key, state.key)) {
      auto &group = m_hash_arena->groups[it->second];
      // Worker partials can have the same key. Serial prefix states cannot.
      if (state.first_ordinal == UINT64_MAX || group.first_ordinal == UINT64_MAX ||
          group.aggregates.size() != state.aggregates.size())
        return ReportHashSpillError("invalid duplicate aggregate state");
      if (state.first_ordinal < group.first_ordinal) {
        if (!ShannonBase::Utils::Reserve(group.representative_row, state.representative_row.size()))
          return HashMemoryLimitExceeded();
        for (size_t j = 0; j < state.order_values.size(); ++j)
          if (!ShannonBase::Utils::Reserve(group.order_values[j].data, state.order_values[j].data.size()))
            return HashMemoryLimitExceeded();
        group.first_ordinal = state.first_ordinal;
        group.representative_row.assign(state.representative_row.begin(), state.representative_row.end());
        for (size_t j = 0; j < state.order_values.size(); ++j) {
          group.order_values[j].is_null = state.order_values[j].is_null;
          group.order_values[j].data.assign(state.order_values[j].data.begin(), state.order_values[j].data.end());
        }
      }
      for (size_t j = 0; j < state.aggregates.size(); ++j) {
        const auto &source = state.aggregates[j];
        auto &target = group.aggregates[j];
        target.count += source.count;
        target.has_value |= source.has_value;
        if (source.decimal_value && target.decimal_sum.Add(source.decimal_sum)) return 1;
      }
      return SHANNON_SUCCESS;
    }
  }

  auto *resource = &m_hash_arena->memory;
  const size_t groups_before = m_hash_arena->groups.size();
  const auto rollback = [&] {
    if (m_hash_arena->groups.size() > groups_before)
      m_hash_arena->groups.erase(m_hash_arena->groups.begin() + groups_before, m_hash_arena->groups.end());
  };
  // Reserve every retained buffer before the group becomes visible, so a
  // refusal spills instead of leaving a half-built group behind.
  if (!ShannonBase::Utils::Grow(m_hash_arena->groups, groups_before + 1)) return HashMemoryLimitExceeded();
  m_hash_arena->groups.emplace_back(resource);
  HashGroupState &group = m_hash_arena->groups.back();
  if (!ShannonBase::Utils::Reserve(group.key, state.key.size()) ||
      !ShannonBase::Utils::Reserve(group.representative_row, state.representative_row.size())) {
    rollback();
    return HashMemoryLimitExceeded();
  }
  group.first_ordinal = state.first_ordinal;
  group.key.assign(state.key.data(), state.key.size());
  group.representative_row.assign(state.representative_row.begin(), state.representative_row.end());

  if (!ShannonBase::Utils::Reserve(group.aggregates, state.aggregates.size())) {
    rollback();
    return HashMemoryLimitExceeded();
  }
  for (const SpillAggregateState &source : state.aggregates) {
    group.aggregates.emplace_back(resource);
    HashAggregateState &target = group.aggregates.back();
    target.count = source.count;
    target.has_value = source.has_value;
    target.decimal_value = source.decimal_value;
    target.real_sum = source.real_sum;
    target.decimal_sum.Set(source.decimal_sum);
    if (!ShannonBase::Utils::Reserve(target.extremum, source.extremum.size())) {
      rollback();
      return HashMemoryLimitExceeded();
    }
    target.extremum.assign(source.extremum.begin(), source.extremum.end());
  }

  if (!ShannonBase::Utils::Reserve(group.order_values, state.order_values.size())) {
    rollback();
    return HashMemoryLimitExceeded();
  }
  for (const SpillOrderValue &source : state.order_values) {
    group.order_values.emplace_back(resource);
    HashGroupOrderValue &target = group.order_values.back();
    target.is_null = source.is_null;
    if (!ShannonBase::Utils::Reserve(target.data, source.data.size())) {
      rollback();
      return HashMemoryLimitExceeded();
    }
    target.data.assign(source.data.begin(), source.data.end());
  }

  if (!ShannonBase::Utils::TryEmplace(m_hash_arena->index, hash, groups_before)) {
    rollback();
    return HashMemoryLimitExceeded();
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::RepartitionHashSpillFile(
    HashSpillFile *source, size_t depth, std::array<std::unique_ptr<HashSpillFile>, kHashSpillFanout> *children) {
  if (source == nullptr || children == nullptr || source->RewindForRead())
    return ReportHashSpillError("could not rewind a spill partition for repartitioning");

  ++m_stats.hash_spill_repartitions;

  for (uint64_t record_idx = 0; record_idx < source->records; ++record_idx) {
    HashSpillRecordType type;
    SpillGroupState state(&m_aux_memory);
    std::pmr::vector<uchar> row(&m_aux_memory);
    if (ReadHashSpillRecord(source, &type, &state, &row))
      return ReportHashSpillError("could not read a spill partition during repartitioning");

    const size_t partition_idx = HashSpillPartitionForKey(state.key, depth);
    if ((*children)[partition_idx] == nullptr) {
      (*children)[partition_idx] = CreateHashSpillFile();
      if ((*children)[partition_idx] == nullptr)
        return ReportHashSpillError("could not create a recursive spill partition");
      ++m_stats.hash_spill_partitions;
    }

    const bool write_error = type == HashSpillRecordType::STATE
                                 ? WriteHashSpillState((*children)[partition_idx].get(), state)
                                 : WriteHashSpillRow((*children)[partition_idx].get(), state.key, row.data(),
                                                     row.size(), state.first_ordinal);
    if (write_error) return ReportHashSpillError("could not write a recursive spill partition");
  }

  return SHANNON_SUCCESS;
}

bool VectorizedAggregateIterator::SpillGroupLess(const SpillGroupState &left, const SpillGroupState &right) const {
  if (!m_hash_output_order && m_parallel_output && left.first_ordinal != right.first_ordinal)
    return left.first_ordinal < right.first_ordinal;
  size_t index = 0;
  for (ORDER *order = m_hash_output_order; order != nullptr; order = order->next, ++index) {
    if (index >= left.order_values.size() || index >= right.order_values.size()) break;

    const SpillOrderValue &lhs = left.order_values[index];
    const SpillOrderValue &rhs = right.order_values[index];
    int cmp = 0;
    if (lhs.is_null != rhs.is_null) {
      cmp = lhs.is_null ? -1 : 1;
    } else if (!lhs.is_null) {
      if (order->item == nullptr || *order->item == nullptr) return false;
      Item *item = (*order->item)->real_item();
      if (item->type() != Item::FIELD_ITEM) return false;
      Field *field = down_cast<Item_field *>(item)->field;
      if (field == nullptr) return false;
      cmp = field->cmp(lhs.data.data(), rhs.data.data());
    }

    if (cmp == 0) continue;
    return order->direction == ORDER_DESC ? cmp > 0 : cmp < 0;
  }

  const size_t common = std::min(left.key.size(), right.key.size());
  const int key_cmp = common == 0 ? 0 : std::memcmp(left.key.data(), right.key.data(), common);
  if (key_cmp != 0) return key_cmp < 0;
  return left.key.size() < right.key.size();
}

int VectorizedAggregateIterator::MergeSortedSpillRuns(std::unique_ptr<HashSpillFile> left,
                                                      std::unique_ptr<HashSpillFile> right,
                                                      std::unique_ptr<HashSpillFile> *merged) {
  if (left == nullptr || right == nullptr || merged == nullptr || left->RewindForRead() || right->RewindForRead())
    return ReportHashSpillError("could not rewind sorted spill runs");

  auto output = CreateHashSpillFile();
  if (output == nullptr) return ReportHashSpillError("could not create a merged spill run");

  SpillGroupState left_group(&m_aux_memory);
  SpillGroupState right_group(&m_aux_memory);
  std::pmr::vector<uchar> row(&m_aux_memory);
  HashSpillRecordType type;
  uint64_t left_read = 0;
  uint64_t right_read = 0;
  bool have_left = false;
  bool have_right = false;

  auto read_left = [&]() -> bool {
    if (left_read >= left->records) {
      have_left = false;
      return false;
    }
    if (ReadHashSpillRecord(left.get(), &type, &left_group, &row) || type != HashSpillRecordType::STATE) return true;
    ++left_read;
    have_left = true;
    return false;
  };

  auto read_right = [&]() -> bool {
    if (right_read >= right->records) {
      have_right = false;
      return false;
    }
    if (ReadHashSpillRecord(right.get(), &type, &right_group, &row) || type != HashSpillRecordType::STATE) return true;
    ++right_read;
    have_right = true;
    return false;
  };

  if (read_left() || read_right()) return ReportHashSpillError("could not read a sorted spill run");

  while (have_left || have_right) {
    const bool take_left = !have_right || (have_left && SpillGroupLess(left_group, right_group));
    const SpillGroupState &next_group = take_left ? left_group : right_group;
    if (WriteHashSpillState(output.get(), next_group))
      return ReportHashSpillError("could not write a merged spill run");
    if (take_left ? read_left() : read_right()) return ReportHashSpillError("could not advance a sorted spill run");
  }

  *merged = std::move(output);
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::AccumulateOrderedSpillRun(std::unique_ptr<HashSpillFile> run,
                                                           std::unique_ptr<HashSpillFile> *ordered_output) {
  if (run == nullptr || ordered_output == nullptr) return 1;

  if (*ordered_output == nullptr) {
    *ordered_output = std::move(run);
    return SHANNON_SUCCESS;
  }

  std::unique_ptr<HashSpillFile> merged;
  if (MergeSortedSpillRuns(std::move(*ordered_output), std::move(run), &merged) != 0) return 1;

  *ordered_output = std::move(merged);
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessHashSpillPartition(std::unique_ptr<HashSpillFile> partition, size_t depth,
                                                           HashSpillFile *unordered_output,
                                                           std::unique_ptr<HashSpillFile> *ordered_output) {
  if (partition == nullptr || partition->records == 0) return SHANNON_SUCCESS;
  if (depth > kHashMaxSpillDepth) return ReportHashSpillError("maximum recursive spill depth exceeded");

  m_hash_arena = CreateHashArena();
  if (m_hash_arena == nullptr) return ReportHashSpillError("could not recreate the bounded hash arena");

  if (partition->RewindForRead()) return ReportHashSpillError("could not rewind a spill partition");

  const size_t packed_row_capacity = ComputeRowSizeUpperBound(m_tables);
  for (uint64_t record_idx = 0; record_idx < partition->records; ++record_idx) {
    HashSpillRecordType type;
    SpillGroupState state(&m_aux_memory);
    std::pmr::vector<uchar> row(&m_aux_memory);
    if (ReadHashSpillRecord(partition.get(), &type, &state, &row))
      return ReportHashSpillError("could not read a spill partition");

    int result{0};
    if (type == HashSpillRecordType::STATE) {
      result = LoadHashSpillState(state);
    } else {
      if (row.empty()) return ReportHashSpillError("encountered an empty packed row in spill");
      LoadIntoTableBuffers(m_tables, row.data());
      result = ConsumeHashRow(packed_row_capacity, state.first_ordinal);
    }

    if (result == kHashNeedSpill) {
      if (depth >= kHashMaxSpillDepth)
        return ReportHashSpillError("one recursive spill partition still exceeds the memory limit");

      // Discard partial work and repartition the original input records. This
      // preserves record order within each key, so floating-point SUM/AVG sees
      // the same per-group addition order as the non-spill path.
      m_hash_arena.reset();
      std::array<std::unique_ptr<HashSpillFile>, kHashSpillFanout> children;
      if (RepartitionHashSpillFile(partition.get(), depth + 1, &children) != 0) return 1;

      for (auto &child : children) {
        if (child != nullptr &&
            ProcessHashSpillPartition(std::move(child), depth + 1, unordered_output, ordered_output) != 0)
          return 1;
      }
      return SHANNON_SUCCESS;
    }

    if (result != 0) return result;
  }

  if (m_hash_arena == nullptr) return 1;
  m_stats.hash_memory_peak_bytes = std::max(m_stats.hash_memory_peak_bytes, m_hash_arena->memory.peak_bytes());

  if (m_hash_output_order != nullptr || m_parallel_output) {
    SortHashGroupsForOutput();
    auto run = CreateHashSpillFile();
    if (run == nullptr) return ReportHashSpillError("could not create a sorted spill output run");
    for (const HashGroupState &group : m_hash_arena->groups) {
      if (WriteHashSpillState(run.get(), group))
        return ReportHashSpillError("could not write a sorted spill output run");
    }
    m_hash_arena.reset();
    return AccumulateOrderedSpillRun(std::move(run), ordered_output);
  }

  if (unordered_output == nullptr) return 1;
  for (const HashGroupState &group : m_hash_arena->groups) {
    if (WriteHashSpillState(unordered_output, group))
      return ReportHashSpillError("could not write finalized spill output");
  }
  m_hash_arena.reset();
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::FinalizeHashSpill() {
  if (!m_hash_spilled) return SHANNON_SUCCESS;

  std::unique_ptr<HashSpillFile> ordered_output;
  std::unique_ptr<HashSpillFile> unordered_output;
  if (m_hash_output_order == nullptr && !m_parallel_output) {
    unordered_output = CreateHashSpillFile();
    if (unordered_output == nullptr) return ReportHashSpillError("could not create finalized spill output");
  }

  for (auto &partition : m_hash_spill_partitions) {
    if (partition == nullptr) continue;
    if (ProcessHashSpillPartition(std::move(partition), 0, unordered_output.get(), &ordered_output) != 0) return 1;
  }

  m_hash_spill_output =
      (m_hash_output_order != nullptr || m_parallel_output) ? std::move(ordered_output) : std::move(unordered_output);
  if (m_hash_spill_output == nullptr) {
    m_hash_spill_output = CreateHashSpillFile();
    if (m_hash_spill_output == nullptr) return ReportHashSpillError("could not create empty spill output");
  }

  if (m_hash_spill_output->RewindForRead()) return ReportHashSpillError("could not rewind finalized spill output");

  m_hash_spill_output_read = 0;
  m_hash_arena.reset();
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::MaterializeSpillGroup(const SpillGroupState &group) {
  if (group.representative_row.empty() || group.aggregates.size() != m_vectorizer.aggregate_infos.size()) return 1;
  LoadIntoTableBuffers(m_tables, group.representative_row.data());
  (void)update_item_cache_if_changed(m_join->group_fields);
  SetRollupLevel(m_join->send_group_parts);

  for (size_t index = 0; index < m_vectorizer.aggregate_infos.size(); ++index) {
    const auto &info = m_vectorizer.aggregate_infos[index];
    const SpillAggregateState &state = group.aggregates[index];
    Item_sum *item = info.item;
    item->clear();

    switch (info.type) {
      case Item_sum::COUNT_FUNC:
        down_cast<Item_sum_count *>(item)->add_value(state.count);
        break;
      case Item_sum::SUM_FUNC: {
        if (!state.has_value) break;
        Item_sum_sum *sum = down_cast<Item_sum_sum *>(item);
        if (state.decimal_value) {
          if (m_vectorizer.Sum(sum, info.source_field, state.decimal_sum)) return 1;
        } else if (m_vectorizer.Sum(sum, info.source_field, state.real_sum)) {
          return 1;
        }
      } break;
      case Item_sum::AVG_FUNC: {
        if (!state.has_value || state.count == 0 || info.source_field == nullptr) break;
        // Hand the accumulated sum and count to Item_sum_avg directly rather
        // than storing a finalized double average back through the source
        // Field. Item_sum_avg performs the division itself (my_decimal_div
        // with prec_increment for DECIMAL_RESULT, sum/m_count for
        // REAL_RESULT), so this is exact for integer and decimal inputs --
        // the Field round-trip truncated those to the source column's scale.
        Item_sum_avg *avg = down_cast<Item_sum_avg *>(item);
        if (state.decimal_value) {
          if (m_vectorizer.Sum(avg, info.source_field, state.decimal_sum)) return 1;
        } else if (m_vectorizer.Sum(avg, info.source_field, state.real_sum)) {
          return 1;
        }
        avg->add_count(state.count);
      } break;
      case Item_sum::MIN_FUNC:
      case Item_sum::MAX_FUNC:
        if (state.has_value) {
          if (info.source_field == nullptr || state.extremum.size() != info.source_field->pack_length()) return 1;
          info.source_field->set_notnull();
          memcpy(info.source_field->field_ptr(), state.extremum.data(), state.extremum.size());
          Item *arg = item->get_arg(0);
          if (arg != nullptr) arg->null_value = false;
          if (item->aggregator_add()) return 1;
        }
        break;
      default:
        return 1;
    }
  }
  return SHANNON_SUCCESS;
}

bool VectorizedAggregateIterator::HashKeysEqual(const std::pmr::string &left, std::string_view right) const {
  return left.size() == right.size() && (left.empty() || std::memcmp(left.data(), right.data(), left.size()) == 0);
}

int VectorizedAggregateIterator::BuildHashGroups() {
  if (m_hash_arena == nullptr) return 1;

  if (!m_parallel_attempted) {
    m_parallel_attempted = true;
    const int parallel = TryBuildParallelGroups();
    if (parallel != -1) return parallel;
  }

  const int result = (m_hash_input_mode == HashInputMode::BATCH) ? BuildHashGroupsBatch() : BuildHashGroupsRow();
  if (result != 0) return result;

  return m_hash_spilled ? FinalizeHashSpill() : 0;
}

int VectorizedAggregateIterator::BuildHashGroupsBatch() {
  if (m_hash_arena == nullptr || m_batch_source == nullptr || !m_batch_chunks_initialized) {
    return 1;
  }

  const size_t packed_row_capacity = ComputeRowSizeUpperBound(m_tables);

  for (;;) {
    if (thd()->killed) {
      thd()->send_kill_message();
      return 1;
    }
    if (HandleHashMemoryPressure(packed_row_capacity) != 0) return 1;
    GrowHashBudget();
    if (!EnsureBatchCapacity(m_vectorizer.opt_batch_size)) return 1;
    for (ColumnChunk &chunk : m_batch_col_chunks) chunk.clear();

    size_t rows = 0;
    const int result = ReadSourceBatch(rows, !HasExpressionAggregate());
    if (result != 0 && result != HA_ERR_END_OF_FILE) {
      if (!thd()->is_error())
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid aggregate could not read its input batch");
      return 1;
    }

    for (size_t logical = 0; logical < rows; ++logical) {
      const size_t row = m_hash_batch_selection.empty() ? logical : m_hash_batch_selection[logical];
      const uint64_t ordinal = m_hash_next_ordinal++;
      if (m_hash_spilled) {
        // Spill format intentionally stays row-compatible so recursive rebuild
        // reuses the exact scalar semantics. Spill is the exceptional path.
        if (RestoreHashBatchRow(row)) return 1;
        ++m_stats.hash_row_materializations;
        if (SpillCurrentInputRow(packed_row_capacity, ordinal) != 0) return 1;
        continue;
      }

      m_in_hash_update = true;
      const int consume_result = ConsumeHashBatchRow(row, packed_row_capacity, ordinal);
      m_in_hash_update = false;
      if (consume_result == kHashNeedSpill) {
        // The failed direct update may not have materialized the whole row.
        // BeginHashSpill() serializes the current input row, so restore it once.
        if (RestoreHashBatchRow(row)) return 1;
        ++m_stats.hash_row_materializations;
        if (BeginHashSpill(packed_row_capacity, true, ordinal) != 0) return 1;
      } else if (consume_result != 0) {
        return consume_result;
      }
    }

    ++m_stats.total_batches_processed;
    m_stats.total_rows_vectorized += rows;
    m_stats.rows_in += rows;
    m_stats.hash_batch_input_rows += rows;
    if (m_hash_arena != nullptr)
      m_stats.hash_memory_peak_bytes = std::max(m_stats.hash_memory_peak_bytes, m_hash_arena->memory.peak_bytes());

    if (result == HA_ERR_END_OF_FILE || rows == 0) break;
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::BuildHashGroupsRow() {
  if (m_hash_arena == nullptr) return 1;

  const size_t packed_row_capacity = ComputeRowSizeUpperBound(m_tables);

  for (;;) {
    if (thd()->killed) {
      thd()->send_kill_message();
      return 1;
    }
    if (HandleHashMemoryPressure(packed_row_capacity) != 0) return 1;
    GrowHashBudget();
    const int result = m_source->Read();
    if (result == -1) break;
    if (result != 0) return result;

    /*
     * RowIterator::Read() has already materialized the child row into the
     * TABLE/Field buffers, so no ColumnChunk restore is required. The hash
     * algorithm below is identical to the batch path.
     */
    const uint64_t ordinal = m_hash_next_ordinal++;
    if (m_hash_spilled) {
      if (SpillCurrentInputRow(packed_row_capacity, ordinal) != 0) return 1;
    } else {
      m_in_hash_update = true;
      const int consume_result = ConsumeHashRow(packed_row_capacity, ordinal);
      m_in_hash_update = false;
      if (consume_result == kHashNeedSpill) {
        if (BeginHashSpill(packed_row_capacity, true, ordinal) != 0) return 1;
      } else if (consume_result != 0) {
        return consume_result;
      }
    }

    ++m_stats.hash_row_input_rows;
    ++m_stats.rows_in;
    if (m_hash_arena != nullptr)
      m_stats.hash_memory_peak_bytes = std::max(m_stats.hash_memory_peak_bytes, m_hash_arena->memory.peak_bytes());
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ConsumeHashRow(size_t packed_row_capacity, uint64_t input_ordinal) {
  if (m_hash_arena == nullptr) return 1;

  // BuildHashGroupKey() charges its one-row scratch to the auxiliary budget. Every retained
  // cardinality-dependent object is copied into the bounded PMR arena below.
  std::pmr::string &key = m_hash_key_scratch;
  if (BuildHashGroupKey(&key)) return 1;
  const uint64_t hash = XXH64(key.data(), key.size(), 0);
  auto *resource = &m_hash_arena->memory;
  const size_t groups_before = m_hash_arena->groups.size();
  bool inserted_group{false}, inserted_index{false};
  decltype(m_hash_arena->index.begin()) index_entry;

  // Every retained buffer is reserved before the group becomes visible; any
  // refusal undoes the partial insertion and lets the caller spill.
  const auto rollback = [&] {
    if (inserted_index) m_hash_arena->index.erase(index_entry);
    if (inserted_group && m_hash_arena->groups.size() > groups_before)
      m_hash_arena->groups.erase(m_hash_arena->groups.begin() + groups_before, m_hash_arena->groups.end());
  };

  size_t group_index = std::numeric_limits<size_t>::max();

  // The index retains only a 64-bit hash. Resolve collisions against the
  // canonical key stored exactly once in HashGroupState.
  const auto range = m_hash_arena->index.equal_range(hash);
  for (auto it = range.first; it != range.second; ++it) {
    ++m_stats.hash_probes;
    if (it->second >= m_hash_arena->groups.size()) return 1;
    if (HashKeysEqual(m_hash_arena->groups[it->second].key, key)) {
      group_index = it->second;
      break;
    }
    ++m_stats.hash_collisions;
  }

  if (group_index == std::numeric_limits<size_t>::max()) {
    group_index = m_hash_arena->groups.size();
    if (!ShannonBase::Utils::Grow(m_hash_arena->groups, group_index + 1)) return HashMemoryLimitExceeded();
    m_hash_arena->groups.emplace_back(resource);
    inserted_group = true;
    HashGroupState &group = m_hash_arena->groups.back();
    if (!ShannonBase::Utils::Reserve(group.key, key.size())) {
      rollback();
      return HashMemoryLimitExceeded();
    }
    group.key.assign(key.data(), key.size());

    String &representative = m_hash_representative_scratch;
    if (!PrepareBudgetedString(&representative, &m_hash_representative_storage,
                               std::max(packed_row_capacity, ComputeRowSizeUpperBound(m_tables)))) {
      rollback();
      return HashMemoryLimitExceeded();
    }
    if (StoreFromTableBuffers(m_tables, &representative)) {
      rollback();
      return 1;
    }
    const auto *begin = pointer_cast<const uchar *>(representative.ptr());
    if (!ShannonBase::Utils::Reserve(group.representative_row, representative.length())) {
      rollback();
      return HashMemoryLimitExceeded();
    }
    group.representative_row.assign(begin, begin + representative.length());
    group.first_ordinal = input_ordinal;

    if (!ShannonBase::Utils::Reserve(group.aggregates, m_vectorizer.aggregate_infos.size())) {
      rollback();
      return HashMemoryLimitExceeded();
    }
    for (size_t i = 0; i < m_vectorizer.aggregate_infos.size(); ++i) {
      group.aggregates.emplace_back(resource);
    }

    if (CaptureHashGroupOrderValues(&group)) {
      rollback();
      return HashMemoryLimitExceeded();
    }

    if (!ShannonBase::Utils::TryEmplaceAt(m_hash_arena->index, &index_entry, hash, group_index)) {
      rollback();
      return HashMemoryLimitExceeded();
    }
    inserted_index = true;
    const int update_result = UpdateHashGroup(&group);
    if (update_result != 0) {
      rollback();
      return update_result;
    }
    return SHANNON_SUCCESS;
  }

  auto &existing = m_hash_arena->groups[group_index];
  if (input_ordinal < existing.first_ordinal) {
    const int adopt_result = AdoptEarlierRepresentative(&existing, input_ordinal);
    if (adopt_result != 0) return adopt_result;
  }
  return UpdateHashGroup(&existing);
}

int VectorizedAggregateIterator::AdoptEarlierRepresentative(HashGroupState *group, uint64_t input_ordinal) {
  if (group == nullptr) return 1;

  // The row image of the current input row is already in the table buffers;
  // only the earliest row may supply a collation-equal group's value.
  String &representative = m_hash_representative_scratch;
  if (!PrepareBudgetedString(&representative, &m_hash_representative_storage,
                             std::max(ComputeRowSizeUpperBound(m_tables), group->representative_row.size())))
    return HashMemoryLimitExceeded();
  if (StoreFromTableBuffers(m_tables, &representative)) return 1;

  const auto *begin = pointer_cast<const uchar *>(representative.ptr());
  if (!ShannonBase::Utils::Reserve(group->representative_row, representative.length()))
    return HashMemoryLimitExceeded();
  group->representative_row.assign(begin, begin + representative.length());
  group->first_ordinal = input_ordinal;
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ConsumeHashBatchRow(size_t row_idx, size_t packed_row_capacity,
                                                     uint64_t input_ordinal) {
  if (m_hash_arena == nullptr) return 1;

  bool have_code{false};
  uint32_t code{0};
  if (m_group_key_fields.size() == 1 && m_group_key_fields[0].encoding == GroupKeyField::Encoding::kDictionary) {
    const ColumnChunk &chunk = m_batch_col_chunks[m_group_key_fields[0].chunk_idx];
    if (!chunk.valid() || row_idx >= chunk.size()) return 1;
    if (!chunk.nullable_fast(row_idx)) {
      std::memcpy(&code, chunk.data_fast(row_idx), sizeof(code));
      have_code = true;
      if (!m_dict_code_cache_disabled) {
        const auto cached = m_hash_arena->code_index.find(code);
        if (cached != m_hash_arena->code_index.end()) {
          if (cached->second >= m_hash_arena->groups.size()) return 1;
          HashGroupState &cached_group = m_hash_arena->groups[cached->second];
          if (input_ordinal < cached_group.first_ordinal) {
            if (RestoreHashBatchRow(row_idx)) return 1;
            const int adopt_result = AdoptEarlierRepresentative(&cached_group, input_ordinal);
            if (adopt_result != 0) return adopt_result;
          }
          ++m_stats.dict_code_cache_hits;
          const int result = UpdateHashGroupFromBatch(&cached_group, row_idx);
          if (result != 0) return result;
          ++m_stats.hash_batch_direct_rows;
          return SHANNON_SUCCESS;
        }
        ++m_stats.dict_code_cache_misses;
        if (m_stats.dict_code_cache_misses >= 1024 &&
            m_stats.dict_code_cache_hits < m_stats.dict_code_cache_misses / 16) {
          // Unique-code columns gain nothing from the cache. Drop it once the
          // sample shows persistent misses; canonical collation keys remain
          // authoritative for all subsequent rows.
          std::pmr::unordered_map<uint32_t, size_t> empty(&m_hash_arena->memory);
          m_hash_arena->code_index.swap(empty);
          m_dict_code_cache_disabled = true;
        }
      }
    }
  }

  std::pmr::string &key = m_hash_key_scratch;
  if (BuildHashGroupKeyFromBatch(row_idx, &key)) return 1;
  const uint64_t hash = XXH64(key.data(), key.size(), 0);
  auto *resource = &m_hash_arena->memory;
  const size_t groups_before = m_hash_arena->groups.size();
  bool inserted_group{false}, inserted_index{false};
  decltype(m_hash_arena->index.begin()) index_entry;

  // Every retained buffer is reserved before the group becomes visible; any
  // refusal undoes the partial insertion and lets the caller spill.
  const auto rollback = [&] {
    if (inserted_index) m_hash_arena->index.erase(index_entry);
    if (inserted_group && m_hash_arena->groups.size() > groups_before)
      m_hash_arena->groups.erase(m_hash_arena->groups.begin() + groups_before, m_hash_arena->groups.end());
  };

  {
    size_t group_index = std::numeric_limits<size_t>::max();
    const auto range = m_hash_arena->index.equal_range(hash);
    for (auto it = range.first; it != range.second; ++it) {
      ++m_stats.hash_probes;
      if (it->second >= m_hash_arena->groups.size()) return 1;
      if (HashKeysEqual(m_hash_arena->groups[it->second].key, key)) {
        group_index = it->second;
        break;
      }
      ++m_stats.hash_collisions;
    }

    if (group_index == std::numeric_limits<size_t>::max()) {
      // Only a new group needs a representative MySQL row image. Existing
      // groups stay entirely in the columnar path.
      if (RestoreHashBatchRow(row_idx, have_code ? m_group_key_fields[0].field : nullptr)) return 1;
      ++m_stats.hash_row_materializations;
      ++m_stats.hash_new_group_materializations;

#ifndef NDEBUG
      {
        std::pmr::string row_built_key(&m_aux_memory);
        const bool row_encoder_failed = BuildHashGroupKey(&row_built_key);
        assert(!row_encoder_failed);
        assert(row_built_key == key);
      }
#endif

      group_index = m_hash_arena->groups.size();
      if (!ShannonBase::Utils::Grow(m_hash_arena->groups, group_index + 1)) return HashMemoryLimitExceeded();
      m_hash_arena->groups.emplace_back(resource);
      inserted_group = true;
      HashGroupState &group = m_hash_arena->groups.back();
      if (!ShannonBase::Utils::Reserve(group.key, key.size())) {
        rollback();
        return HashMemoryLimitExceeded();
      }
      group.key.assign(key.data(), key.size());

      String &representative = m_hash_representative_scratch;
      if (!PrepareBudgetedString(&representative, &m_hash_representative_storage,
                                 std::max(packed_row_capacity, ComputeRowSizeUpperBound(m_tables)))) {
        rollback();
        return HashMemoryLimitExceeded();
      }
      if (StoreFromTableBuffers(m_tables, &representative)) {
        rollback();
        return 1;
      }
      const auto *begin = pointer_cast<const uchar *>(representative.ptr());
      if (!ShannonBase::Utils::Reserve(group.representative_row, representative.length())) {
        rollback();
        return HashMemoryLimitExceeded();
      }
      group.representative_row.assign(begin, begin + representative.length());
      group.first_ordinal = input_ordinal;

      if (!ShannonBase::Utils::Reserve(group.aggregates, m_vectorizer.aggregate_infos.size())) {
        rollback();
        return HashMemoryLimitExceeded();
      }
      for (size_t i = 0; i < m_vectorizer.aggregate_infos.size(); ++i) group.aggregates.emplace_back(resource);
      if (CaptureHashGroupOrderValues(&group)) {
        rollback();
        return HashMemoryLimitExceeded();
      }

      if (!ShannonBase::Utils::TryEmplaceAt(m_hash_arena->index, &index_entry, hash, group_index)) {
        rollback();
        return HashMemoryLimitExceeded();
      }
      inserted_index = true;
      const int update_result = UpdateHashGroupFromBatch(&group, row_idx, group_index,
                                                         have_code && !m_dict_code_cache_disabled ? &code : nullptr);
      if (update_result != 0) {
        rollback();
        return update_result;
      }
      ++m_stats.hash_batch_direct_rows;
      return SHANNON_SUCCESS;
    }

    HashGroupState &existing = m_hash_arena->groups[group_index];
    if (input_ordinal < existing.first_ordinal) {
      if (RestoreHashBatchRow(row_idx)) return 1;
      const int adopt_result = AdoptEarlierRepresentative(&existing, input_ordinal);
      if (adopt_result != 0) return adopt_result;
    }
    const int update_result = UpdateHashGroupFromBatch(&existing, row_idx, group_index,
                                                       have_code && !m_dict_code_cache_disabled ? &code : nullptr);
    if (update_result != 0) return update_result;
    ++m_stats.hash_batch_direct_rows;
  }

  return SHANNON_SUCCESS;
}

bool VectorizedAggregateIterator::RestoreHashBatchRow(size_t row_idx, Field *already_restored) {
  // Restore every projected field, not only GROUP BY and aggregate arguments.
  // MySQL permits non-grouped output fields when functional dependency proves
  // them single-valued (for example, grouping by a primary key); the group's
  // representative row must therefore be captured from the same input row.
  // set_null_row() is sticky and marks every field of the table NULL; clear it
  // first or one null-complemented row leaks into every later row.
  for (const auto &[field, chunk_idx] : m_field_to_batch_chunk_idx) {
    (void)chunk_idx;
    if (field != nullptr && field->table != nullptr && field->table->null_row) field->table->reset_null_row();
  }
  for (const auto &[field, chunk_idx] : m_field_to_batch_chunk_idx) {
    (void)chunk_idx;
    if (field == already_restored) continue;
    if (RestoreBatchField(field, row_idx)) return true;
  }
  ++m_stats.row_materializations;
  return false;
}

bool VectorizedAggregateIterator::RestoreBatchField(Field *field, size_t row_idx) {
  if (field == nullptr || Utils::Util::is_off_page(field)) return true;

  auto it = m_field_to_batch_chunk_idx.find(field);
  if (it == m_field_to_batch_chunk_idx.end() || it->second >= m_batch_col_chunks.size()) return true;

  return RestoreFieldFromChunk(field, m_batch_col_chunks[it->second], row_idx);
}

bool VectorizedAggregateIterator::RestoreFieldFromChunk(Field *field, const ColumnChunk &chunk, size_t row_idx) {
  if (field == nullptr || !chunk.valid() || row_idx >= chunk.size()) return true;
  if (chunk.nullable_fast(row_idx)) {
    if (field->is_nullable()) {
      field->set_null();
    } else if (field->table != nullptr) {
      // set_null() is a no-op on a NOT NULL column, so the field would read
      // back as 0 while the batch key encoded NULL, and the two group keys
      // diverge (assert in ConsumeHashBatchRow). Only an outer/anti join puts
      // a NULL in a NOT NULL column; it lives in the table's null_row flag.
      field->table->set_null_row();
    }
    return false;
  }

  field->set_notnull();
  if (Utils::Util::is_string(field->type())) {
    auto it = m_batch_dictionaries.find(field);
    if (it == m_batch_dictionaries.end() || chunk.width() != sizeof(uint32_t)) return true;

    uint32_t code{0};
    std::memcpy(&code, chunk.data_fast(row_idx), sizeof(code));
    std::pmr::string &decoded = m_dictionary_decode_scratch;
    if (!ShannonBase::Utils::Reserve(decoded, field->field_length + 1))
      return AllocationError("Rapid aggregate dictionary decode allocation failed");
    decoded.resize(field->field_length + 1);
    const auto length = it->second->get(code, decoded.data(), decoded.size());
    if (!length.has_value()) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid could not decode an aggregate column value");
      return true;
    }
    // Field_varstring::store() asserts that its TABLE write bitmap contains
    // this field. Aggregation normally reads the field, so grant the same
    // temporary write access used by the table-scan row adapter.
    Utils::ColumnMapGuard write_guard(field->table, Utils::ColumnMapGuard::TYPE::WRITE);
    field->store(decoded.data(), *length, field->charset());
    m_stats.bytes_copied += sizeof(code);
    return false;
  }

  field->pack(const_cast<uchar *>(field->data_ptr()), chunk.data_fast(row_idx), chunk.width());
  m_stats.bytes_copied += chunk.width();
  return false;
}

bool VectorizedAggregateIterator::CanMaterializeBatchRows() const {
  for (const auto &[field, chunk_idx] : m_field_to_batch_chunk_idx) {
    if (field == nullptr || chunk_idx >= m_batch_col_chunks.size() || Utils::Util::is_off_page(field)) return false;

    if (Utils::Util::is_string(field->type()) && (m_batch_dictionaries.find(field) == m_batch_dictionaries.end() ||
                                                  m_batch_col_chunks[chunk_idx].width() != sizeof(uint32_t)))
      return false;
    if (!m_batch_col_chunks[chunk_idx].valid()) return false;
  }

  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.value_expr != nullptr || info.source_field == nullptr) continue;  // handled by HasExpressionAggregate()
    if (m_field_to_batch_chunk_idx.find(info.source_field) == m_field_to_batch_chunk_idx.end()) return false;
  }
  return true;
}

bool VectorizedAggregateIterator::CanBuildHashGroupKeyFromBatch() const {
  for (const Cached_item &cached : m_join->group_fields) {
    Item *item = cached.get_item();
    if (item == nullptr || item->type() != Item::FIELD_ITEM) return false;

    Field *field = down_cast<Item_field *>(item)->field;
    if (field == nullptr) return false;
    if (!IsBatchGroupKeyFieldType(field->type()) &&
        !(m_join->group_fields.size() == 1 && Utils::Util::is_string(field->type()) &&
          m_batch_dictionaries.find(field) != m_batch_dictionaries.end()))
      return false;

    auto it = m_field_to_batch_chunk_idx.find(field);
    if (it == m_field_to_batch_chunk_idx.end() || it->second >= m_batch_col_chunks.size()) return false;
  }
  return true;
}

bool VectorizedAggregateIterator::CanUseBatchGrouping() const {
  if (!CanMaterializeBatchRows()) return false;
  for (const Cached_item &cached : m_join->group_fields) {
    Item *item = cached.get_item();
    if (item == nullptr || item->type() != Item::FIELD_ITEM) return false;

    Field *field = down_cast<Item_field *>(item)->field;
    if (field == nullptr || Utils::Util::is_string(field->type()) || Utils::Util::is_off_page(field)) return false;
    auto it = m_field_to_batch_chunk_idx.find(field);
    if (it == m_field_to_batch_chunk_idx.end() || it->second >= m_batch_col_chunks.size()) return false;
  }
  return true;
}

bool VectorizedAggregateIterator::ReserveHashGroupKey(std::pmr::string *key) const {
  size_t bytes = 0;
  for (const Cached_item &cached : m_join->group_fields) {
    Field *field = down_cast<Item_field *>(cached.get_item())->field;
    const size_t payload = IsHashGroupSortKeyType(field->type())
                               ? HashGroupSortKeyLength(field)
                               : std::max<size_t>(sizeof(longlong), field->pack_length());
    constexpr size_t overhead = 1 + 1 + sizeof(uint32_t);
    if (payload > key->max_size() - overhead || bytes > key->max_size() - overhead - payload)
      return AllocationError("Rapid aggregate group key size overflow");
    bytes += overhead + payload;
  }
  if (!ShannonBase::Utils::Reserve(*key, bytes))
    return AllocationError("Rapid aggregate group key buffer allocation failed");
  return false;
}

bool VectorizedAggregateIterator::BuildHashGroupKeyFromBatch(size_t row_idx, std::pmr::string *key) {
  if (key == nullptr || ReserveHashGroupKey(key)) return true;
  key->clear();

  // A grouping field that could not be bound to a chunk used to fail the
  // per-row lookup on every row; ResolveGroupKeyFields() detects it once.
  if (!m_group_key_fields_resolved) return true;

  for (const GroupKeyField &gk : m_group_key_fields) {
    const ColumnChunk &chunk = m_batch_col_chunks[gk.chunk_idx];
    if (!chunk.valid() || row_idx >= chunk.size()) return true;

    const bool is_null = chunk.nullable_fast(row_idx);
    AppendGroupKeyNullMarker(key, is_null);
    if (is_null) continue;

    // Fast paths for the dominant AP grouping keys: read the value straight out
    // of the chunk, then hand it to the same layout helpers the row encoder
    // uses, so only where the value came from differs, never its bytes.
    switch (gk.encoding) {
      case GroupKeyField::Encoding::kInt32: {
        int32_t raw;
        std::memcpy(&raw, chunk.data_fast(row_idx), sizeof(raw));
        AppendGroupKeyTypeTag(key, gk.type);
        AppendGroupKeyInt(key, raw);
        continue;
      }
      case GroupKeyField::Encoding::kInt64: {
        int64_t raw;
        std::memcpy(&raw, chunk.data_fast(row_idx), sizeof(raw));
        AppendGroupKeyTypeTag(key, gk.type);
        AppendGroupKeyInt(key, raw);
        continue;
      }
      case GroupKeyField::Encoding::kRawBytes:
        AppendGroupKeyRawBytes(key, gk.type, chunk.data_fast(row_idx), gk.width);
        continue;
      case GroupKeyField::Encoding::kDictionary:
        if (RestoreFieldFromChunk(gk.field, chunk, row_idx) || AppendGroupKeyValue(key, gk.field)) return true;
        continue;
      case GroupKeyField::Encoding::kGeneric:
        break;
    }

    // Less common encodings still materialize only this key Field, never the
    // complete input row, and then run the canonical encoder on it.
    // The chunk is already in hand; RestoreBatchField() would look it up again.
    if (!IsBatchGroupKeyFieldType(gk.type) || RestoreFieldFromChunk(gk.field, chunk, row_idx) ||
        AppendGroupKeyValue(key, gk.field))
      return true;
  }
  return false;
}

bool VectorizedAggregateIterator::BuildHashGroupKey(std::pmr::string *key) const {
  if (ReserveHashGroupKey(key)) return true;
  key->clear();
  for (const Cached_item &cached : m_join->group_fields) {
    Field *field = down_cast<Item_field *>(cached.get_item())->field;
    const bool is_null = field->is_null();
    AppendGroupKeyNullMarker(key, is_null);
    if (is_null) continue;
    if (AppendGroupKeyValue(key, field)) return true;
  }
  return false;
}

bool VectorizedAggregateIterator::CaptureHashGroupOrderValues(HashGroupState *group) const {
  if (m_hash_output_order == nullptr) return false;
  if (group == nullptr || m_hash_arena == nullptr) return true;

  auto *resource = &m_hash_arena->memory;
  for (ORDER *order = m_hash_output_order; order != nullptr; order = order->next) {
    if (order->item == nullptr || *order->item == nullptr) return true;
    Item *item = (*order->item)->real_item();
    if (item->type() != Item::FIELD_ITEM) return true;
    Field *field = down_cast<Item_field *>(item)->field;
    if (field == nullptr) return true;

    if (!ShannonBase::Utils::Grow(group->order_values, group->order_values.size() + 1)) return true;
    group->order_values.emplace_back(resource);
    HashGroupOrderValue &value = group->order_values.back();
    value.is_null = field->is_null();
    if (!value.is_null) {
      if (!ShannonBase::Utils::Reserve(value.data, field->pack_length())) return true;
      value.data.assign(field->field_ptr(), field->field_ptr() + field->pack_length());
    }
  }
  return false;
}

void VectorizedAggregateIterator::SortHashGroupsForOutput() {
  if ((!m_hash_output_order && !m_parallel_output) || m_hash_arena == nullptr || m_hash_arena->groups.size() < 2) {
    return;
  }

  auto &groups = m_hash_arena->groups;

  /*
   * Do not use stable_sort here. libstdc++'s stable_sort may allocate an
   * auxiliary buffer outside HashMemoryResource, which would defeat a hard
   * operator memory boundary. std::sort is an in-place introsort in the
   * supported MySQL toolchain and uses only O(log N) stack state.
   *
   * SQL does not promise an order among ORDER BY ties. We nevertheless use the
   * canonical GROUP BY key as a deterministic final tie breaker; this also
   * keeps result order reproducible for floating-point regression tests.
   */
  std::sort(groups.begin(), groups.end(), [this](const HashGroupState &left, const HashGroupState &right) {
    if (!m_hash_output_order && left.first_ordinal != right.first_ordinal)
      return left.first_ordinal < right.first_ordinal;
    size_t index = 0;
    for (ORDER *order = m_hash_output_order; order != nullptr; order = order->next, ++index) {
      if (index >= left.order_values.size() || index >= right.order_values.size()) {
        break;
      }

      const HashGroupOrderValue &lhs = left.order_values[index];
      const HashGroupOrderValue &rhs = right.order_values[index];
      int cmp = 0;
      if (lhs.is_null != rhs.is_null) {
        cmp = lhs.is_null ? -1 : 1;
      } else if (!lhs.is_null) {
        Field *field = down_cast<Item_field *>((*order->item)->real_item())->field;
        cmp = field->cmp(lhs.data.data(), rhs.data.data());
      }

      if (cmp == 0) continue;
      return order->direction == ORDER_DESC ? cmp > 0 : cmp < 0;
    }

    const size_t common = std::min(left.key.size(), right.key.size());
    const int key_cmp = common == 0 ? 0 : std::memcmp(left.key.data(), right.key.data(), common);
    if (key_cmp != 0) return key_cmp < 0;
    return left.key.size() < right.key.size();
  });
}

int VectorizedAggregateIterator::UpdateHashGroup(HashGroupState *group) {
  // Same contract as AppendCurrentRowToChunks(): the row is in the table
  // buffers, so expression aggregates must be derived before source_field is
  // read below. Spill replay restores the base columns first, so a replayed row
  // re-derives to exactly the same value.
  if (EvaluateExpressionFields()) return kFatalError;
  // Reserve every variable-size state before changing any aggregate. This
  // replaces the per-row AggregateSnapshot: a refusal can spill and replay the
  // row without copying the existing group on every hit.
  for (size_t index = 0; index < m_vectorizer.aggregate_infos.size(); ++index) {
    const auto &info = m_vectorizer.aggregate_infos[index];
    if ((info.type == Item_sum::MIN_FUNC || info.type == Item_sum::MAX_FUNC) && info.source_field != nullptr &&
        !info.source_field->is_null() &&
        !ShannonBase::Utils::Reserve(group->aggregates[index].extremum, info.source_field->pack_length()))
      return HashMemoryLimitExceeded();
  }

  {
    for (size_t index = 0; index < m_vectorizer.aggregate_infos.size(); ++index) {
      const auto &info = m_vectorizer.aggregate_infos[index];
      HashAggregateState &state = group->aggregates[index];
      Field *field = info.source_field;
      const bool is_null = field != nullptr && field->is_null();

      if (info.type == Item_sum::COUNT_FUNC) {
        if (field == nullptr || !is_null) ++state.count;
        continue;
      }
      if (is_null) continue;

      if (info.type == Item_sum::MIN_FUNC || info.type == Item_sum::MAX_FUNC) {
        state.extremum_code = UINT32_MAX;
        if (!state.has_value) {
          state.extremum.assign(field->field_ptr(), field->field_ptr() + field->pack_length());
          state.has_value = true;
        } else {
          const int cmp = field->cmp(field->field_ptr(), state.extremum.data());
          if ((info.type == Item_sum::MIN_FUNC && cmp < 0) || (info.type == Item_sum::MAX_FUNC && cmp > 0))
            state.extremum.assign(field->field_ptr(), field->field_ptr() + field->pack_length());
        }
        continue;
      }

      state.has_value = true;
      ++state.count;
      switch (field->type()) {
        case MYSQL_TYPE_LONG:
        case MYSQL_TYPE_LONGLONG:
        case MYSQL_TYPE_NEWDECIMAL: {
          my_decimal value;
          field->val_decimal(&value);
          if (state.decimal_sum.Add(value)) return 1;
          state.decimal_value = true;
          ++m_stats.hash_scalar_decimal_values;
        } break;
        case MYSQL_TYPE_FLOAT:
        case MYSQL_TYPE_DOUBLE:
          state.real_sum += field->val_real();
          break;
        default:
          return kFatalError;
      }
    }
  }
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::UpdateHashGroupFromBatch(HashGroupState *group, size_t row_idx, size_t group_index,
                                                          const uint32_t *code) {
  if (group == nullptr) return kFatalError;

  for (size_t index = 0; index < m_vectorizer.aggregate_infos.size(); ++index) {
    const auto &info = m_vectorizer.aggregate_infos[index];
    if (info.source_field != nullptr &&
        (info.batch_chunk_idx == static_cast<size_t>(-1) || info.batch_chunk_idx >= m_batch_col_chunks.size() ||
         !m_batch_col_chunks[info.batch_chunk_idx].valid() ||
         row_idx >= m_batch_col_chunks[info.batch_chunk_idx].size()))
      return kFatalError;
    if (info.source_field != nullptr && (info.type == Item_sum::MIN_FUNC || info.type == Item_sum::MAX_FUNC) &&
        !m_batch_col_chunks[info.batch_chunk_idx].nullable_fast(row_idx) &&
        !ShannonBase::Utils::Reserve(group->aggregates[index].extremum, info.source_field->pack_length()))
      return HashMemoryLimitExceeded();
  }
  // Charge the optional code lookup to the bounded arena before touching
  // aggregate state. A refusal can then spill this row once.
  if (code != nullptr && group_index != SIZE_MAX && m_hash_arena->code_index.size() < m_hash_memory_limit / 512 &&
      !ShannonBase::Utils::TryEmplace(m_hash_arena->code_index, *code, group_index)) {
    return HashMemoryLimitExceeded();
  }

  auto add_decimal = [&](HashAggregateState *state, const my_decimal &value) -> bool {
    ++m_stats.hash_scalar_decimal_values;
    state->decimal_value = true;
    return state->decimal_sum.Add(value);
  };

  {
    for (size_t index = 0; index < m_vectorizer.aggregate_infos.size(); ++index) {
      const auto &info = m_vectorizer.aggregate_infos[index];
      HashAggregateState &state = group->aggregates[index];
      Field *field = info.source_field;

      if (field == nullptr) {
        if (info.type == Item_sum::COUNT_FUNC) {
          ++state.count;
          continue;
        }
        return kFatalError;
      }
      if (info.batch_chunk_idx == static_cast<size_t>(-1) || info.batch_chunk_idx >= m_batch_col_chunks.size())
        return kFatalError;
      const ColumnChunk &chunk = m_batch_col_chunks[info.batch_chunk_idx];
      if (!chunk.valid() || row_idx >= chunk.size()) return kFatalError;
      const bool is_null = chunk.nullable_fast(row_idx);

      if (info.type == Item_sum::COUNT_FUNC) {
        if (!is_null) ++state.count;
        continue;
      }
      if (is_null) continue;

      if (info.type == Item_sum::MIN_FUNC || info.type == Item_sum::MAX_FUNC) {
        uint32_t dict_code = UINT32_MAX;
        if (info.dictionary_order && chunk.width() == sizeof(uint32_t)) {
          std::memcpy(&dict_code, chunk.data_fast(row_idx), sizeof(dict_code));
          const auto &ranks = info.dictionary_order->ranks;
          if (dict_code >= ranks.size() || ranks[dict_code] == UINT32_MAX) dict_code = UINT32_MAX;
          if (dict_code != UINT32_MAX && state.has_value && state.extremum_code < ranks.size() &&
              ranks[state.extremum_code] != UINT32_MAX) {
            RAPID_COUNT(query_vectorized_dictionary_minmax_rows_total, 1);
            const bool better = info.type == Item_sum::MIN_FUNC ? ranks[dict_code] < ranks[state.extremum_code]
                                                                : ranks[dict_code] > ranks[state.extremum_code];
            if (!better) continue;
          }
        }
        // ColumnChunk contains IMCS normalized bytes, not a generic MySQL Field
        // image. Convert this one aggregate field through Field::pack() before
        // using Field::cmp(), while keeping the rest of the row columnar.
        if (RestoreBatchField(field, row_idx)) return kFatalError;
        const size_t bytes = field->pack_length();
        const uchar *value = field->field_ptr();
        if (!state.has_value) {
          state.extremum.assign(value, value + bytes);
          state.extremum_code = dict_code;
          state.has_value = true;
        } else {
          const int cmp = field->cmp(value, state.extremum.data());
          if ((info.type == Item_sum::MIN_FUNC && cmp < 0) || (info.type == Item_sum::MAX_FUNC && cmp > 0)) {
            state.extremum.assign(value, value + bytes);
            state.extremum_code = dict_code;
          }
        }
        continue;
      }

      state.has_value = true;
      ++state.count;

      // AVG accumulates exactly like SUM -- the count is tracked separately just
      // above and handed to Item_sum_avg together with the exact sum. Integer
      // and decimal values stay scaled until a wide value or overflow requires
      // arbitrary precision. Floating-point association order is unchanged.

      switch (field->type()) {
        case MYSQL_TYPE_LONG: {
          if (field->is_unsigned() || chunk.width() != sizeof(int32_t)) return 1;
          int32_t value;
          std::memcpy(&value, chunk.data_fast(row_idx), sizeof(value));
          if (m_scaled_aggregate && state.decimal_sum.scaled()) {
            if (state.decimal_sum.AddScaled(value, 0)) return 1;
            state.decimal_value = true;
            ++m_stats.hash_scaled_values;
            break;
          }
          my_decimal decimal;
          longlong2decimal(static_cast<longlong>(value), &decimal);
          if (add_decimal(&state, decimal)) return 1;
        } break;
        case MYSQL_TYPE_LONGLONG: {
          if (field->is_unsigned() || chunk.width() != sizeof(int64_t)) return 1;
          int64_t value;
          std::memcpy(&value, chunk.data_fast(row_idx), sizeof(value));
          if (m_scaled_aggregate && state.decimal_sum.scaled()) {
            if (state.decimal_sum.AddScaled(value, 0)) return 1;
            state.decimal_value = true;
            ++m_stats.hash_scaled_values;
            break;
          }
          my_decimal decimal;
          longlong2decimal(static_cast<longlong>(value), &decimal);
          if (add_decimal(&state, decimal)) return 1;
        } break;
        case MYSQL_TYPE_NEWDECIMAL: {
          const auto *decimal_field = static_cast<const Field_new_decimal *>(field);
          int128_t scaled;
          if (m_scaled_aggregate && state.decimal_sum.scaled() &&
              Utils::DecodePackedDecimal128(chunk.data_fast(row_idx), chunk.width(), decimal_field->precision,
                                            field->decimals(), &scaled)) {
            if (state.decimal_sum.AddScaled(scaled, field->decimals())) return 1;
            state.decimal_value = true;
            ++m_stats.hash_scaled_values;
            break;
          }
          // Expression fields are synthetic and have no entry in the table
          // field map. Their aggregate chunk is already resolved above.
          if (RestoreFieldFromChunk(field, chunk, row_idx)) return 1;
          my_decimal value;
          field->val_decimal(&value);
          if (add_decimal(&state, value)) return 1;
        } break;
        case MYSQL_TYPE_FLOAT: {
          if (chunk.width() != sizeof(float)) return 1;
          float value;
          std::memcpy(&value, chunk.data_fast(row_idx), sizeof(value));
          state.real_sum += static_cast<double>(value);
        } break;
        case MYSQL_TYPE_DOUBLE: {
          if (chunk.width() != sizeof(double)) return 1;
          double value;
          std::memcpy(&value, chunk.data_fast(row_idx), sizeof(value));
          state.real_sum += value;
        } break;
        default:
          return 1;
      }
    }
  }
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::MaterializeHashGroup(const HashGroupState &group) {
  if (group.representative_row.empty()) return kFatalError;
  LoadIntoTableBuffers(m_tables, group.representative_row.data());
  (void)update_item_cache_if_changed(m_join->group_fields);
  SetRollupLevel(m_join->send_group_parts);

  for (size_t index = 0; index < m_vectorizer.aggregate_infos.size(); ++index) {
    const auto &info = m_vectorizer.aggregate_infos[index];
    const HashAggregateState &state = group.aggregates[index];
    my_decimal total;
    if (state.decimal_value && state.decimal_sum.Get(&total)) return kFatalError;
    Item_sum *item = info.item;
    item->clear();

    switch (info.type) {
      case Item_sum::COUNT_FUNC:
        down_cast<Item_sum_count *>(item)->add_value(state.count);
        break;
      case Item_sum::SUM_FUNC: {
        if (!state.has_value) break;
        Item_sum_sum *sum = down_cast<Item_sum_sum *>(item);
        if (state.decimal_value) {
          if (m_vectorizer.Sum(sum, info.source_field, total)) return kFatalError;
        } else if (m_vectorizer.Sum(sum, info.source_field, state.real_sum)) {
          return kFatalError;
        }
      } break;
      case Item_sum::AVG_FUNC: {
        if (!state.has_value || state.count == 0 || info.source_field == nullptr) break;
        // Hand the accumulated sum and count to Item_sum_avg directly rather
        // than storing a finalized double average back through the source
        // Field. Item_sum_avg performs the division itself (my_decimal_div
        // with prec_increment for DECIMAL_RESULT, sum/m_count for
        // REAL_RESULT), so this is exact for integer and decimal inputs --
        // the Field round-trip truncated those to the source column's scale.
        Item_sum_avg *avg = down_cast<Item_sum_avg *>(item);
        if (state.decimal_value) {
          if (m_vectorizer.Sum(avg, info.source_field, total)) return kFatalError;
        } else if (m_vectorizer.Sum(avg, info.source_field, state.real_sum)) {
          return kFatalError;
        }
        avg->add_count(state.count);
      } break;
      case Item_sum::MIN_FUNC:
      case Item_sum::MAX_FUNC:
        if (state.has_value) {
          info.source_field->set_notnull();
          memcpy(info.source_field->field_ptr(), state.extremum.data(), state.extremum.size());
          Item *arg = item->get_arg(0);
          if (arg != nullptr) arg->null_value = false;
          if (item->aggregator_add()) return 1;
        }
        break;
      default:
        return kFatalError;
    }
  }
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessCurrentGroupTraditional() {
  if (m_vectorization_enabled && m_vectorizer.can_vectorize_curr_grp && !m_rollup) return ProcessGroupVectorized();
  return ProcessGroupScalar();
}

int VectorizedAggregateIterator::ProcessGroupVectorized() {
  // Batch path: ReadBatch() fills schema-wide m_batch_col_chunks in one call.
  //             GROUP BY detection is post-hoc (iterate rows from chunks).
  // Row-by-row: m_source->Read() fills table->field, then AppendCurrentRowToChunks()
  //             copies aggregate columns into m_vectorizer.current_batch.column_chunks.
  //             GROUP BY detection is inline (check after each Read).
  const bool do_group_by = !m_join->group_fields.is_empty();
  if (!m_batch_chunks_initialized && SetupBatchChunks()) return 1;
  // STREAMING GROUP BY is batch-capable too. The old `&& !do_group_by`
  // condition made the boundary-detection branch below permanently
  // unreachable. Only use it when every representative Field can be safely
  // reconstructed from the IMCS fixed-width batch representation.
  const bool use_batch =
      m_batch_source != nullptr && (!do_group_by || CanUseBatchGrouping()) && CanEvaluateExpressionsFromBatch();
  // reset_and_add() has already consumed the first row of this group.
  ++m_stats.rows_in;

  for (;;) {
    size_t rows_read{0};
    bool is_eof = false;
    // Row-by-row only: true when the current row in table->field belongs
    // to the NEXT group (not appended to the current batch).
    bool next_group_row_in_table = false;

    if (use_batch) {
      if (m_streaming_batch_pos == m_streaming_batch_rows && !m_streaming_batch_eof) {
        if (!EnsureBatchCapacity(m_vectorizer.opt_batch_size)) return kFatalError;
        for (auto &c : m_batch_col_chunks) c.clear();
        m_streaming_batch_pos = m_streaming_batch_rows = 0;
        const int err = ReadSourceBatch(m_streaming_batch_rows, false);
        m_streaming_batch_eof = (err == HA_ERR_END_OF_FILE);
        if (err != 0 && !m_streaming_batch_eof) return kFatalError;
        // This status counts batch ingestion for both hash and streaming
        // aggregation. Count only newly read rows, not buffered group tails.
        RAPID_COUNT(query_vectorized_aggregate_batch_rows_total, m_streaming_batch_rows);
      }
      rows_read = m_streaming_batch_rows - m_streaming_batch_pos;
      is_eof = m_streaming_batch_eof;
    } else {
      m_vectorizer.current_batch.clear();

      for (;;) {
        int err = m_source->Read();
        if (err == SHANNON_EOF) {
          is_eof = true;
          break;
        }
        if (err == 1) return kFatalError;

        // Check GROUP BY on the row just read (still in table->field).
        if (do_group_by && update_item_cache_if_changed(m_join->group_fields) >= 0) {
          next_group_row_in_table = true;
          if (SaveNextGroupRow()) return kFatalError;
          break;  // current row → next group; do NOT append
        }

        if (AppendCurrentRowToChunks()) return kFatalError;
        ++rows_read;

        if (m_vectorizer.current_batch.full()) break;
      }
    }

    // Row-by-row only: the row that starts the next group is already read into
    // table->field. It must be snapshotted now, before ProcessVectorizedAggregates()
    // below flushes the group just finished -- that flush replays the finished
    // group's rows through RestoreRowFromBatch(), which overwrites the very same
    // aggregate-source Field buffers (via aggregator_add()) with the last replayed
    // row's value, clobbering the next-group row still sitting in table->field.
    if (!use_batch && next_group_row_in_table && SaveNextGroupRow()) return kFatalError;

    if (rows_read == 0) {
      if (is_eof) {
        m_seen_eof = true;
        SaveNextGroupRow();
        LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_this_grp.ptr()));
        SetRollupLevel(m_join->send_group_parts);
        m_state = DONE_OUTPUTTING_ROWS;
        ++m_stats.rows_out;
        break;
      }
      if (next_group_row_in_table) {
        LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_this_grp.ptr()));
        m_last_unchanged_grp_item_idx = 0;
        m_state = LAST_ROW_STARTED_NEW_GROUP;
        return SHANNON_SUCCESS;
      }
      continue;  // shouldn't normally happen; retry
    }

    size_t boundary = rows_read;  // default: all rows → current group
    if (use_batch && do_group_by) {
      for (size_t r = 0; r < rows_read; ++r) {
        if (RestoreGroupKeyField(m_streaming_batch_pos + r)) return kFatalError;
        if (update_item_cache_if_changed(m_join->group_fields) >= 0) {
          boundary = r;
          break;
        }
      }
    }

    if (boundary > 0) {
      const auto batch_started = std::chrono::steady_clock::now();
      int ret;
      if (use_batch && m_streaming_batch_pos != 0) {
        // Copy only this group's rows, once, into a reusable prefix for the
        // reduction kernels. Keep the unread tail in the original batch.
        if (m_streaming_group_chunks.empty()) {
          if (!ShannonBase::Utils::Reserve(m_streaming_group_chunks, m_batch_col_chunks.size())) {
            AllocationError("Rapid aggregate streaming descriptors allocation failed");
            return kFatalError;
          }
          for (const auto &chunk : m_batch_col_chunks)
            m_streaming_group_chunks.emplace_back(chunk.valid() ? chunk.source_field() : nullptr,
                                                  chunk.valid() ? boundary : 0, chunk.valid() ? chunk.width() : 0,
                                                  &m_aux_memory);
        }
        for (size_t col = 0; col < m_batch_col_chunks.size(); ++col) {
          const auto &source = m_batch_col_chunks[col];
          if (!source.valid()) continue;
          auto &target = m_streaming_group_chunks[col];
          if (target.failed()) {
            AllocationError("Rapid aggregate streaming column allocation failed");
            return kFatalError;
          }
          target.clear();
          if (target.capacity() < boundary && !target.grow(std::max(boundary, target.capacity() * 2)))
            return kFatalError;
          if (!target.append_range_from(source, m_streaming_batch_pos, boundary)) return kFatalError;
          m_stats.bytes_copied += source.count_non_null(m_streaming_batch_pos, boundary) * source.width();
        }
        ret = ProcessVectorizedAggregates(m_streaming_group_chunks, boundary);
      } else {
        ret = use_batch ? ProcessVectorizedAggregates(m_batch_col_chunks, boundary) : ProcessVectorizedAggregates();
      }
      if (ret != 0) return kFatalError;

      m_stats.total_batches_processed++;
      m_stats.total_rows_vectorized += boundary;
      m_stats.rows_in += boundary;
      const double elapsed_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - batch_started).count();
      m_stats.total_vectorized_time_ms += elapsed_ms;
      m_stats.avg_batch_processing_time_ms =
          m_stats.total_vectorized_time_ms / static_cast<double>(m_stats.total_batches_processed);
      UpdateBatchSizeFromPerformance(elapsed_ms);
    }

    const bool group_changed = use_batch ? (boundary < rows_read) : next_group_row_in_table;
    if (group_changed) {
      if (use_batch) {
        const size_t boundary_row = m_streaming_batch_pos + boundary;
        if (RestoreBoundaryRowToTableFields(boundary_row)) return kFatalError;
        if (SaveNextGroupRow()) return kFatalError;
        m_streaming_batch_pos = boundary_row + 1;
      }
      // else (!use_batch): already captured into m_first_row_next_grp right after
      // it was detected, before ProcessVectorizedAggregates() could reuse the
      // aggregate source fields as scratch space and clobber table->field.

      LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_this_grp.ptr()));
      m_last_unchanged_grp_item_idx = 0;
      m_state = LAST_ROW_STARTED_NEW_GROUP;
      ++m_stats.rows_out;
      return SHANNON_SUCCESS;
    }

    if (use_batch) m_streaming_batch_pos = m_streaming_batch_rows;
    if (is_eof) {
      m_seen_eof = true;
      if (SaveNextGroupRow()) return kFatalError;
      LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_this_grp.ptr()));
      SetRollupLevel(m_join->send_group_parts);
      m_state = DONE_OUTPUTTING_ROWS;
      ++m_stats.rows_out;
      break;
    }
  }
  return SHANNON_SUCCESS;
}

bool VectorizedAggregateIterator::RestoreBoundaryRowToTableFields(size_t boundary) {
  for (const auto &[field, chunk_idx] : m_field_to_batch_chunk_idx) {
    (void)chunk_idx;
    if (RestoreBatchField(field, boundary)) return true;
  }
  ++m_stats.row_materializations;
  return false;
}

int VectorizedAggregateIterator::ProcessGroupScalar() {
  for (;;) {
    int err = m_source->Read();
    if (err == 1) return kFatalError;

    if (err == SHANNON_EOF) {
      m_seen_eof = true;
      if (SaveNextGroupRow()) return kFatalError;
      LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_this_grp.ptr()));
      SetRollupLevel(m_join->send_group_parts);
      if (m_rollup && m_join->send_group_parts > 0) {
        m_last_unchanged_grp_item_idx = 0;
        m_state = OUTPUTTING_ROLLUP_ROWS;
      } else {
        m_state = DONE_OUTPUTTING_ROWS;
      }
      break;
    }

    int first_changed_idx = -1;
    first_changed_idx = update_item_cache_if_changed(m_join->group_fields);

    if (first_changed_idx >= 0) {
      if (SaveNextGroupRow()) return kFatalError;
      LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_this_grp.ptr()));
      if (m_rollup) {
        m_last_unchanged_grp_item_idx = first_changed_idx + 1;
        m_state = (static_cast<unsigned>(first_changed_idx) < m_join->send_group_parts - 1)
                      ? OUTPUTTING_ROLLUP_ROWS
                      : LAST_ROW_STARTED_NEW_GROUP;
        SetRollupLevel(m_join->send_group_parts);
      } else {
        m_last_unchanged_grp_item_idx = 0;
        m_state = LAST_ROW_STARTED_NEW_GROUP;
      }
      break;
    }

    for (Item_sum **item = m_join->sum_funcs; *item != nullptr; ++item) {
      if (m_rollup ? down_cast<Item_rollup_sum_switcher *>(*item)->aggregator_add_all() : (*item)->aggregator_add())
        return kFatalError;
    }
  }
  return SHANNON_SUCCESS;
}

void VectorizedAggregateIterator::InitializeVectorization() { m_vectorization_enabled = true; }

int VectorizedAggregateIterator::ProcessVectorizedAggregates() {
  if (m_vectorizer.current_batch.row_count == 0) return SHANNON_SUCCESS;

  std::pmr::vector<size_t> count_indices(&m_aux_memory), sum_indices(&m_aux_memory), minmax_indices(&m_aux_memory),
      avg_indices(&m_aux_memory);
  const size_t count = m_vectorizer.aggregate_infos.size();
  if (!ShannonBase::Utils::Reserve(count_indices, count) || !ShannonBase::Utils::Reserve(sum_indices, count) ||
      !ShannonBase::Utils::Reserve(minmax_indices, count) || !ShannonBase::Utils::Reserve(avg_indices, count)) {
    AllocationError("Rapid aggregate reduction index allocation failed");
    return kFatalError;
  }

  for (size_t i = 0; i < m_vectorizer.aggregate_infos.size(); ++i) {
    const auto &info = m_vectorizer.aggregate_infos[i];
    if (!info.vectorizable) continue;
    switch (info.type) {
      case Item_sum::COUNT_FUNC:
        count_indices.push_back(i);
        break;
      case Item_sum::SUM_FUNC:
        sum_indices.push_back(i);
        break;
      case Item_sum::MIN_FUNC:
      case Item_sum::MAX_FUNC:
        minmax_indices.push_back(i);
        break;
      case Item_sum::AVG_FUNC:
        avg_indices.push_back(i);
        break;
      default:
        // Unknown aggregate type: fall back row-by-row for this item only.
        for (size_t row = 0; row < m_vectorizer.current_batch.row_count; ++row) {
          RestoreRowFromBatch(row, i);
          if (info.item->aggregator_add()) return kFatalError;
        }
        break;
    }
  }

  if (!count_indices.empty() && ProcessCountAggregates(count_indices) != 0) return kFatalError;
  if (!sum_indices.empty() && ProcessSumAggregates(sum_indices) != 0) return kFatalError;
  if (!minmax_indices.empty() && ProcessMinMaxAggregates(minmax_indices) != 0) return kFatalError;
  if (!avg_indices.empty() && ProcessAvgAggregates(avg_indices) != 0) return kFatalError;

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessVectorizedAggregates(const std::pmr::vector<ColumnChunk> &col_chunks,
                                                             size_t row_count) {
  if (row_count == 0) return SHANNON_SUCCESS;

  for (size_t i = 0; i < m_vectorizer.aggregate_infos.size(); ++i) {
    const auto &info = m_vectorizer.aggregate_infos[i];
    if (!info.vectorizable) continue;
    // COUNT(*)/COUNT(1): source_field == nullptr
    if (!info.source_field) {
      if (info.type == Item_sum::COUNT_FUNC) down_cast<Item_sum_count *>(info.item)->add_value(row_count);
      continue;  // the other source_field cannot vectorized, skip.
    }

    if (info.batch_chunk_idx == static_cast<size_t>(-1) || info.batch_chunk_idx >= col_chunks.size() ||
        !col_chunks[info.batch_chunk_idx].valid())
      continue;
    const ColumnChunk &chunk = col_chunks[info.batch_chunk_idx];
    // The producer reduced the column in storage instead of materialising it.
    if (chunk.has_reduction()) {
      if (AddReducedBatch(chunk.reduction(), info) != SHANNON_SUCCESS) return kFatalError;
      continue;
    }
    size_t non_null = 0;
    const auto device_count = DeviceCount(chunk, row_count, non_null, m_aux_memory);
    if (device_count == Dpu::Status::ERROR) return kFatalError;
    if (device_count == Dpu::Status::UNCLAIMED) non_null = ColumnChunkOper::CountNonNull(chunk, row_count);

    switch (info.type) {
      case Item_sum::COUNT_FUNC:
        down_cast<Item_sum_count *>(info.item)->add_value(non_null);
        break;
      case Item_sum::SUM_FUNC: {
        Item_sum_sum *sum_item = down_cast<Item_sum_sum *>(info.item);
        auto add_scalar_rows = [&]() -> int {
          for (size_t row = 0; row < row_count; ++row) {
            if (chunk.nullable_fast(row)) {
              info.source_field->set_null();
            } else {
              info.source_field->set_notnull();
              info.source_field->pack(const_cast<uchar *>(info.source_field->data_ptr()), chunk.data_fast(row),
                                      chunk.width());
              m_stats.bytes_copied += chunk.width();
            }
            if (info.item->aggregator_add()) return kFatalError;
          }
          m_stats.scalar_fallback_rows += row_count;
          return SHANNON_SUCCESS;
        };

        switch (info.source_field->type()) {
          case MYSQL_TYPE_LONGLONG: {
            if (non_null == 0) break;
            my_decimal delta = ColumnChunkOper::Sum<my_decimal>(chunk, row_count);
            if (m_vectorizer.Sum(sum_item, info.source_field, delta)) return kFatalError;
          } break;
          case MYSQL_TYPE_LONG: {
            if (non_null == 0) break;
            my_decimal delta = ColumnChunkOper::Sum<my_decimal>(chunk, row_count);
            if (m_vectorizer.Sum(sum_item, info.source_field, delta)) return kFatalError;
          } break;
          case MYSQL_TYPE_FLOAT:
          case MYSQL_TYPE_DOUBLE:
            if (non_null == 0) break;
            // MySQL's floating SUM is order-sensitive. A horizontal SIMD sum
            // (or even one scalar batch sum followed by add_value()) changes
            // the parenthesization across batch boundaries. Preserve the exact
            // row-wise Item_sum_sum update order.
            if (add_scalar_rows() != 0) return kFatalError;
            break;
          case MYSQL_TYPE_NEWDECIMAL: {
            if (non_null == 0) break;
            my_decimal value = ColumnChunkOper::Sum<my_decimal>(chunk, row_count);
            if (m_vectorizer.Sum(sum_item, info.source_field, value)) return kFatalError;
          } break;
          default:
            if (add_scalar_rows() != 0) return kFatalError;
            break;
        }
        break;
      }
      case Item_sum::MIN_FUNC:
      case Item_sum::MAX_FUNC: {
        if (non_null == 0) break;
        const bool is_min = info.type == Item_sum::MIN_FUNC;
        if (Utils::Util::is_string(info.source_field->type())) {
          size_t best = SIZE_MAX;
          uint32_t best_rank = 0;
          bool ranked = info.dictionary_order && chunk.width() == sizeof(uint32_t);
          if (ranked) {
            const auto &ranks = info.dictionary_order->ranks;
            for (size_t row = 0; row < row_count; ++row) {
              if (chunk.nullable_fast(row)) continue;
              uint32_t code;
              std::memcpy(&code, chunk.data_fast(row), sizeof(code));
              if (code >= ranks.size() || ranks[code] == UINT32_MAX) {
                ranked = false;
                break;
              }
              if (best == SIZE_MAX || (is_min ? ranks[code] < best_rank : ranks[code] > best_rank)) {
                best = row;
                best_rank = ranks[code];
              }
            }
          }
          if (ranked && best != SIZE_MAX) {
            if (RestoreFieldFromChunk(info.source_field, chunk, best) || info.item->aggregator_add())
              return kFatalError;
            RAPID_COUNT(query_vectorized_dictionary_minmax_rows_total, non_null);
          } else {
            for (size_t row = 0; row < row_count; ++row) {
              if (chunk.nullable_fast(row)) continue;
              if (RestoreFieldFromChunk(info.source_field, chunk, row) || info.item->aggregator_add())
                return kFatalError;
            }
          }
          break;
        }
        bool reduced = true;
        bool fixed_width_simd_candidate = false;
        auto store_reduced_value = [&](const auto &store) -> bool {
          TABLE *table = info.source_field->table;
          const uint field_index = info.source_field->field_index();
          const bool restore_write_set =
              table != nullptr && table->write_set != nullptr && !bitmap_is_set(table->write_set, field_index);
          if (restore_write_set) bitmap_set_bit(table->write_set, field_index);
          info.source_field->set_notnull();
          const type_conversion_status status = store();
          if (restore_write_set) bitmap_clear_bit(table->write_set, field_index);
          return status == TYPE_ERR_BAD_VALUE;
        };
        switch (info.source_field->type()) {
          case MYSQL_TYPE_LONG: {
            if (chunk.width() != sizeof(int32_t)) {
              reduced = false;
              break;
            }
            const auto *data = reinterpret_cast<const int32_t *>(chunk.data_fast(0));
            int32_t value = 0;
            const auto status = DeviceMinMax(chunk, row_count, is_min, value, m_aux_memory);
            if (status == Dpu::Status::ERROR) return kFatalError;
            if (status == Dpu::Status::UNCLAIMED)
              value = is_min ? Kernels::Min<int32_t>(data, chunk.get_null_mask()->data, row_count)
                             : Kernels::Max<int32_t>(data, chunk.get_null_mask()->data, row_count);
            if (store_reduced_value([&] { return info.source_field->store(static_cast<longlong>(value), false); }))
              return kFatalError;
            fixed_width_simd_candidate = true;
          } break;
          case MYSQL_TYPE_LONGLONG: {
            if (chunk.width() != sizeof(int64_t)) {
              reduced = false;
              break;
            }
            const auto *data = reinterpret_cast<const int64_t *>(chunk.data_fast(0));
            int64_t value = 0;
            const auto status = DeviceMinMax(chunk, row_count, is_min, value, m_aux_memory);
            if (status == Dpu::Status::ERROR) return kFatalError;
            if (status == Dpu::Status::UNCLAIMED)
              value = is_min ? Kernels::Min<int64_t>(data, chunk.get_null_mask()->data, row_count)
                             : Kernels::Max<int64_t>(data, chunk.get_null_mask()->data, row_count);
            if (store_reduced_value([&] { return info.source_field->store(static_cast<longlong>(value), false); }))
              return kFatalError;
            fixed_width_simd_candidate = true;
          } break;
          case MYSQL_TYPE_NEWDECIMAL: {
            my_decimal value = is_min ? ColumnChunkOper::Min<my_decimal>(chunk, row_count)
                                      : ColumnChunkOper::Max<my_decimal>(chunk, row_count);
            if (store_reduced_value([&] { return info.source_field->store_decimal(&value); })) return kFatalError;
          } break;
          default:
            // FLOAT/DOUBLE retain MySQL's scalar comparison semantics for NaN
            // and signed zero. This is a field-local fallback, not a full-row
            // materialization.
            reduced = false;
            break;
        }

        if (reduced) {
          Item *arg = info.item->get_arg(0);
          if (arg != nullptr) arg->null_value = false;
          if (info.item->aggregator_add()) return kFatalError;
          if (fixed_width_simd_candidate) {
            if (Kernels::HasRuntimeSimd())
              m_stats.simd_rows += row_count;
            else
              m_stats.scalar_fallback_rows += row_count;
          }
          break;
        }

        for (size_t row = 0; row < row_count; ++row) {
          bool is_null = chunk.nullable(row);
          if (is_null) {
            info.source_field->set_null();
          } else {
            info.source_field->set_notnull();
            info.source_field->pack(const_cast<uchar *>(info.source_field->data_ptr()), chunk.data(row), chunk.width());
            m_stats.bytes_copied += chunk.width();
          }
          if (info.item->aggregator_add()) return kFatalError;
        }
        m_stats.scalar_fallback_rows += row_count;
        break;
      }
      case Item_sum::AVG_FUNC: {
        // Item_sum_avg keeps a sum and a count, and both add_value() and
        // add_count() accumulate, so the batch's vectorized sum plus its
        // non-NULL count reproduce the row-by-row state exactly -- no batch
        // average is ever fed back through the source Field. FLOAT/DOUBLE stay
        // row-wise for the same order-sensitivity reason as SUM above.
        Item_sum_avg *avg_item = down_cast<Item_sum_avg *>(info.item);
        auto avg_scalar_rows = [&]() -> int {
          for (size_t row = 0; row < row_count; ++row) {
            if (chunk.nullable_fast(row)) {
              info.source_field->set_null();
            } else {
              info.source_field->set_notnull();
              info.source_field->pack(const_cast<uchar *>(info.source_field->data_ptr()), chunk.data_fast(row),
                                      chunk.width());
              m_stats.bytes_copied += chunk.width();
            }
            if (info.item->aggregator_add()) return kFatalError;
          }
          m_stats.scalar_fallback_rows += row_count;
          return SHANNON_SUCCESS;
        };

        switch (info.source_field->type()) {
          case MYSQL_TYPE_LONG:
          case MYSQL_TYPE_LONGLONG:
          case MYSQL_TYPE_NEWDECIMAL: {
            if (non_null == 0) break;
            info.source_field->set_notnull();
            my_decimal delta = ColumnChunkOper::Sum<my_decimal>(chunk, row_count);
            if (m_vectorizer.Sum(avg_item, info.source_field, delta)) return kFatalError;
            avg_item->add_count(non_null);
          } break;
          case MYSQL_TYPE_FLOAT:
          case MYSQL_TYPE_DOUBLE:
            if (non_null == 0) break;
            if (avg_scalar_rows() != 0) return kFatalError;
            break;
          default:
            if (avg_scalar_rows() != 0) return kFatalError;
            break;
        }
        break;
      }
      default: {
        for (size_t row = 0; row < row_count; ++row) {
          const bool is_null = chunk.nullable_fast(row);
          if (is_null) {
            info.source_field->set_null();
          } else {
            info.source_field->set_notnull();
            info.source_field->pack(const_cast<uchar *>(info.source_field->data_ptr()), chunk.data_fast(row),
                                    chunk.width());
            m_stats.bytes_copied += chunk.width();
          }
          if (info.item->aggregator_add()) return kFatalError;
        }
        m_stats.scalar_fallback_rows += row_count;
        break;
      }
    }
  }
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessCountAggregates(const std::pmr::vector<size_t> &count_indices) {
  for (size_t idx : count_indices) {
    size_t count{0};
    const auto &info = m_vectorizer.aggregate_infos[idx];
    if (!info.source_field) {
      // COUNT(*) or COUNT(1): every row in the batch counts unconditionally.
      count = m_vectorizer.current_batch.row_count;
    } else {
      auto &chunk = m_vectorizer.current_batch.column_chunks[idx];
      const auto status = DeviceCount(chunk, m_vectorizer.current_batch.row_count, count, m_aux_memory);
      if (status == Dpu::Status::ERROR) return kFatalError;
      if (status == Dpu::Status::UNCLAIMED)
        count = ColumnChunkOper::CountNonNull(chunk, m_vectorizer.current_batch.row_count);
    }
    down_cast<Item_sum_count *>(info.item)->add_value(count);
  }
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessSumAggregates(const std::pmr::vector<size_t> &sum_indices) {
  for (size_t idx : sum_indices) {
    const auto &info = m_vectorizer.aggregate_infos[idx];
    const auto &chunk = m_vectorizer.current_batch.column_chunks[idx];
    Item_sum_sum *sum_item = down_cast<Item_sum_sum *>(info.item);
    Field *field = info.source_field;
    if (ColumnChunkOper::CountNonNull(chunk, m_vectorizer.current_batch.row_count) == 0) continue;
    auto add_scalar_rows = [&]() -> int {
      for (size_t row = 0; row < m_vectorizer.current_batch.row_count; ++row) {
        RestoreRowFromBatch(row, idx);
        if (info.item->aggregator_add()) return kFatalError;
      }
      m_stats.scalar_fallback_rows += m_vectorizer.current_batch.row_count;
      return SHANNON_SUCCESS;
    };
    field->set_notnull();
    switch (field->type()) {
      case MYSQL_TYPE_LONG: {
        my_decimal delta = ColumnChunkOper::Sum<my_decimal>(chunk, m_vectorizer.current_batch.row_count);
        if (m_vectorizer.Sum(sum_item, field, delta)) return kFatalError;
      } break;
      case MYSQL_TYPE_LONGLONG: {
        my_decimal delta = ColumnChunkOper::Sum<my_decimal>(chunk, m_vectorizer.current_batch.row_count);
        if (m_vectorizer.Sum(sum_item, field, delta)) return kFatalError;
      } break;
      case MYSQL_TYPE_FLOAT:
      case MYSQL_TYPE_DOUBLE:
        if (add_scalar_rows() != 0) return kFatalError;
        break;
      case MYSQL_TYPE_NEWDECIMAL: {
        auto sum_decimal = ColumnChunkOper::Sum<my_decimal>(chunk, m_vectorizer.current_batch.row_count);
        if (m_vectorizer.Sum(sum_item, field, sum_decimal)) return kFatalError;
      } break;
      default:
        for (size_t row = 0; row < m_vectorizer.current_batch.row_count; ++row) {
          RestoreRowFromBatch(row, idx);
          if (info.item->aggregator_add()) return kFatalError;
        }
        break;
    }
  }
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessMinMaxAggregates(const std::pmr::vector<size_t> &minmax_indices) {
  for (size_t idx : minmax_indices) {
    const auto &info = m_vectorizer.aggregate_infos[idx];
    auto &chunk = m_vectorizer.current_batch.column_chunks[idx];
    Field *field = info.source_field;
    if (field == nullptr) return kFatalError;  // should never happen: MIN/MAX must have a source field
    if (ColumnChunkOper::CountNonNull(chunk, m_vectorizer.current_batch.row_count) == 0) continue;

    const bool is_min = info.type == Item_sum::MIN_FUNC;
    bool reduced = true;
    auto store_reduced_value = [&](const auto &store) -> bool {
      TABLE *table = field->table;
      const uint field_index = field->field_index();
      const bool restore_write_set =
          table != nullptr && table->write_set != nullptr && !bitmap_is_set(table->write_set, field_index);
      if (restore_write_set) bitmap_set_bit(table->write_set, field_index);
      field->set_notnull();
      const type_conversion_status status = store();
      if (restore_write_set) bitmap_clear_bit(table->write_set, field_index);
      return status == TYPE_ERR_BAD_VALUE;
    };
    switch (field->type()) {
      case MYSQL_TYPE_LONG: {
        if (chunk.width() != sizeof(int32_t)) {
          reduced = false;
          break;
        }
        const auto *data = reinterpret_cast<const int32_t *>(chunk.data_fast(0));
        int32_t value = 0;
        const auto status = DeviceMinMax(chunk, m_vectorizer.current_batch.row_count, is_min, value, m_aux_memory);
        if (status == Dpu::Status::ERROR) return kFatalError;
        if (status == Dpu::Status::UNCLAIMED)
          value = is_min
                      ? Kernels::Min<int32_t>(data, chunk.get_null_mask()->data, m_vectorizer.current_batch.row_count)
                      : Kernels::Max<int32_t>(data, chunk.get_null_mask()->data, m_vectorizer.current_batch.row_count);
        if (store_reduced_value([&] { return field->store(static_cast<longlong>(value), false); })) return kFatalError;
      } break;
      case MYSQL_TYPE_LONGLONG: {
        if (chunk.width() != sizeof(int64_t)) {
          reduced = false;
          break;
        }
        const auto *data = reinterpret_cast<const int64_t *>(chunk.data_fast(0));
        int64_t value = 0;
        const auto status = DeviceMinMax(chunk, m_vectorizer.current_batch.row_count, is_min, value, m_aux_memory);
        if (status == Dpu::Status::ERROR) return kFatalError;
        if (status == Dpu::Status::UNCLAIMED)
          value = is_min
                      ? Kernels::Min<int64_t>(data, chunk.get_null_mask()->data, m_vectorizer.current_batch.row_count)
                      : Kernels::Max<int64_t>(data, chunk.get_null_mask()->data, m_vectorizer.current_batch.row_count);
        if (store_reduced_value([&] { return field->store(static_cast<longlong>(value), false); })) return kFatalError;
      } break;
      case MYSQL_TYPE_NEWDECIMAL: {
        my_decimal value = is_min ? ColumnChunkOper::Min<my_decimal>(chunk, m_vectorizer.current_batch.row_count)
                                  : ColumnChunkOper::Max<my_decimal>(chunk, m_vectorizer.current_batch.row_count);
        if (store_reduced_value([&] { return field->store_decimal(&value); })) return kFatalError;
      } break;
      default:
        reduced = false;
        break;
    }

    if (reduced) {
      Item *arg = info.item->get_arg(0);
      if (arg != nullptr) arg->null_value = false;
      if (info.item->aggregator_add()) return kFatalError;
      continue;
    }

    // FLOAT/DOUBLE keep the exact scalar MySQL comparison path.
    // In particular, do not replace MySQL NaN/signed-zero MIN/MAX semantics
    // with hardware min/max semantics until those are proven equivalent.
    for (size_t row = 0; row < m_vectorizer.current_batch.row_count; ++row) {
      if (!chunk.nullable_fast(row)) {
        RestoreRowFromBatch(row, idx);
        if (info.item->aggregator_add()) return kFatalError;
      }
    }
  }
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessAvgAggregates(const std::pmr::vector<size_t> &avg_indices) {
  // AVG needs a sum and a count, which is why this used to replay every row
  // through aggregator_add(). It does not have to: Item_sum_avg::add_value()
  // and add_count() are both accumulative, so a batch can hand over its
  // vectorized sum and its non-NULL count in one step -- the same route
  // MaterializeHashGroup() already takes. Only the parenthesization of a
  // floating-point sum is at stake, so FLOAT/DOUBLE stay row-wise exactly as
  // ProcessSumAggregates() keeps them.
  for (size_t idx : avg_indices) {
    const auto &info = m_vectorizer.aggregate_infos[idx];
    const auto &chunk = m_vectorizer.current_batch.column_chunks[idx];
    Field *field = info.source_field;
    const size_t rows = m_vectorizer.current_batch.row_count;

    auto add_scalar_rows = [&]() -> int {
      for (size_t row = 0; row < rows; ++row) {
        RestoreRowFromBatch(row, idx);
        if (info.item->aggregator_add()) return kFatalError;
      }
      m_stats.scalar_fallback_rows += rows;
      return SHANNON_SUCCESS;
    };

    if (field == nullptr) {
      if (add_scalar_rows() != SHANNON_SUCCESS) return kFatalError;
      continue;
    }

    const size_t non_null = ColumnChunkOper::CountNonNull(chunk, rows);
    if (non_null == 0) continue;  // AVG ignores NULLs: nothing to contribute

    Item_sum_avg *avg_item = down_cast<Item_sum_avg *>(info.item);
    field->set_notnull();
    switch (field->type()) {
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_LONGLONG:
      case MYSQL_TYPE_NEWDECIMAL: {
        my_decimal delta = ColumnChunkOper::Sum<my_decimal>(chunk, rows);
        if (m_vectorizer.Sum(avg_item, field, delta)) return kFatalError;
        avg_item->add_count(non_null);
      } break;
      case MYSQL_TYPE_FLOAT:
      case MYSQL_TYPE_DOUBLE:
        if (add_scalar_rows() != SHANNON_SUCCESS) return kFatalError;
        break;
      default:
        if (add_scalar_rows() != SHANNON_SUCCESS) return kFatalError;
        break;
    }
  }
  return SHANNON_SUCCESS;
}

bool VectorizedAggregateIterator::SetupColumnChunks() {
  if (m_vectorizer.current_batch.initialized) return false;

  m_vectorizer.current_batch.column_chunks.clear();
  m_vectorizer.current_batch.capacity = m_vectorizer.opt_batch_size;
  if (!ShannonBase::Utils::Reserve(m_vectorizer.current_batch.column_chunks, m_vectorizer.aggregate_infos.size()))
    return AllocationError("Rapid aggregate column descriptors allocation failed");

  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.vectorizable && info.source_field) {
      const size_t limit = m_aux_memory.limit();
      DBUG_EXECUTE_IF("rapid_aggregate_column_allocation_failure", { m_aux_memory.set_limit(m_aux_memory.used()); });
      m_vectorizer.current_batch.column_chunks.emplace_back(info.source_field, m_vectorizer.current_batch.capacity,
                                                            info.source_field->pack_length(), &m_aux_memory);
      m_aux_memory.set_limit(limit);
      if (m_vectorizer.current_batch.column_chunks.back().failed())
        return AllocationError("Rapid aggregate column allocation failed");
    } else {
      // Placeholder for non-vectorizable aggregate slots.
      m_vectorizer.current_batch.column_chunks.emplace_back(nullptr, m_vectorizer.current_batch.capacity);
    }
  }

  m_vectorizer.current_batch.initialized = true;
  return false;
}

bool VectorizedAggregateIterator::SetupBatchChunks() {
  ut_a(!m_batch_chunks_initialized);

  m_batch_col_chunks.clear();
  m_field_to_batch_chunk_idx.clear();

  std::pmr::vector<Field *> required_fields(&m_aux_memory);
  bool field_allocation_failed = false;
  auto add_required_field = [&](Field *field) {
    if (field == nullptr || field->is_flag_set(NOT_SECONDARY_FLAG)) return;
    if (std::find(required_fields.begin(), required_fields.end(), field) == required_fields.end()) {
      if (!ShannonBase::Utils::Grow(required_fields, required_fields.size() + 1)) {
        field_allocation_failed = true;
        return;
      }
      required_fields.push_back(field);
    }
  };

  for (const pack_rows::Table &table : m_tables.tables()) {
    for (const pack_rows::Column &column : table.columns) add_required_field(column.field);
  }

  List_iterator<Cached_item> git(m_join->group_fields);
  Cached_item *cached;
  while ((cached = git++)) {
    Item *item = cached->get_item();
    if (!item || item->type() != Item::FIELD_ITEM) continue;
    add_required_field(down_cast<Item_field *>(item)->field);
  }
  for (const auto &info : m_vectorizer.aggregate_infos)
    if (info.value_expr == nullptr) add_required_field(info.source_field);

  if (field_allocation_failed) return AllocationError("Rapid aggregate required fields allocation failed");
  if (m_tables.tables().size() == 1) {
    TABLE *table = m_tables.tables()[0].table;
    if (!ShannonBase::Utils::Reserve(m_batch_col_chunks, table->s->fields + m_vectorizer.aggregate_infos.size()))
      return AllocationError("Rapid aggregate input descriptors allocation failed");
    for (uint field_idx = 0; field_idx < table->s->fields; ++field_idx) {
      Field *field = table->field[field_idx];
      const bool required = bitmap_is_set(table->read_set, field_idx) ||
                            std::find(required_fields.begin(), required_fields.end(), field) != required_fields.end();
      if (required && !field->is_flag_set(NOT_SECONDARY_FLAG)) {
        if (!ShannonBase::Utils::TryEmplace(m_field_to_batch_chunk_idx, field, field_idx))
          return AllocationError("Rapid aggregate field index allocation failed");
        m_batch_col_chunks.emplace_back(field, m_vectorizer.opt_batch_size, &m_aux_memory);
        if (m_batch_col_chunks.back().failed())
          return AllocationError("Rapid aggregate input column allocation failed");
      } else {
        m_batch_col_chunks.emplace_back(nullptr, 0);
      }
    }
  } else {
    // field_index() is table-local, so joined rows require a compact layout
    // keyed by (TABLE*, field_index) instead of a single schema-wide vector.
    if (!ShannonBase::Utils::Reserve(m_batch_col_chunks, required_fields.size() + m_vectorizer.aggregate_infos.size()))
      return AllocationError("Rapid aggregate input descriptors allocation failed");
    for (Field *field : required_fields) {
      if (!ShannonBase::Utils::TryEmplace(m_field_to_batch_chunk_idx, field, m_batch_col_chunks.size()))
        return AllocationError("Rapid aggregate field index allocation failed");
      m_batch_col_chunks.emplace_back(field, m_vectorizer.opt_batch_size, &m_aux_memory);
      if (m_batch_col_chunks.back().failed()) return AllocationError("Rapid aggregate input column allocation failed");
    }
  }

  m_source_batch_columns = m_batch_col_chunks.size();
  const size_t expression_count =
      std::count_if(m_vectorizer.aggregate_infos.begin(), m_vectorizer.aggregate_infos.end(),
                    [](const auto &info) { return info.value_expr != nullptr && info.source_field != nullptr; });
  if (!ShannonBase::Utils::Reserve(m_expression_chunk_scratch, expression_count))
    return AllocationError("Rapid aggregate expression descriptors allocation failed");
  for (auto &info : m_vectorizer.aggregate_infos) {
    if (!info.source_field) continue;
    auto it = m_field_to_batch_chunk_idx.find(info.source_field);
    info.batch_chunk_idx = (it != m_field_to_batch_chunk_idx.end()) ? it->second : static_cast<size_t>(-1);
  }

  // An expression aggregate reads its argument from a chunk this operator fills
  // itself: the source has no column for it. Appending the chunk keeps every
  // consumer (accumulate and spill restore) on the same path as a real column.
  for (auto &info : m_vectorizer.aggregate_infos) {
    if (info.value_expr == nullptr || info.source_field == nullptr || info.batch_chunk_idx != static_cast<size_t>(-1))
      continue;
    info.batch_chunk_idx = m_batch_col_chunks.size();
    m_batch_col_chunks.emplace_back(info.source_field, m_vectorizer.opt_batch_size, &m_aux_memory);
    if (m_batch_col_chunks.back().failed()) return AllocationError("Rapid aggregate input column allocation failed");
  }

  // An encoded batch is meaningful only together with the dictionary that produced its IDs. Sources returning row
  // images expose no dictionary.
  if (m_batch_source != nullptr) {
    for (const auto &[field, chunk_idx] : m_field_to_batch_chunk_idx) {
      if (Utils::Util::is_string(field->type()) && !Utils::Util::is_off_page(field)) {
        auto dictionary = m_batch_source->Dictionary(field);
        if (dictionary != nullptr && m_batch_col_chunks[chunk_idx].width() == sizeof(uint32_t))
          if (!ShannonBase::Utils::TryEmplace(m_batch_dictionaries, field, std::move(dictionary)))
            return AllocationError("Rapid aggregate dictionary index allocation failed");
      }
    }
  }

  if (!m_vectorizer.current_batch.initialized && SetupColumnChunks()) return true;
  // A packed column whose only consumers are COUNT/SUM/MIN/MAX does not have to
  // be materialised: the scan reduces the codes and reports it per batch.
  RequestPackedReductions();
  ResolveGroupKeyFields();
  if (thd()->is_error()) return true;
  m_batch_chunks_initialized = true;
  return false;
}

namespace {
// my_decimal from an accumulated int128_t sum, exactly. Once per batch, so the
// decimal string conversion costs nothing measurable.
my_decimal DecimalFromInt128(int128_t value) {
  uint128_t magnitude = value < 0 ? -static_cast<uint128_t>(value) : static_cast<uint128_t>(value);
  char digits[48];
  char *begin = digits + sizeof(digits);
  *--begin = '\0';
  do {
    *--begin = static_cast<char>('0' + static_cast<int>(magnitude % 10));
    magnitude /= 10;
  } while (magnitude != 0);
  if (value < 0) *--begin = '-';

  my_decimal converted;
  if (str2my_decimal(E_DEC_OK, begin, std::strlen(begin), &my_charset_bin, &converted) != E_DEC_OK)
    int2my_decimal(E_DEC_OK, 0, false, &converted);
  return converted;
}
}  // namespace

void VectorizedAggregateIterator::RequestPackedReductions() {
  if (m_batch_source == nullptr) return;
  // Only a source that serves whole rows of one scan can carry a reduction
  // through; a filter, join or re-ordering operator cannot.
  if (!m_batch_source->SupportsPackedReduction()) return;
  // A grouping key is read as a value (it identifies the group) and a HASH
  // aggregate keeps the rows around, so neither can be reduced away.
  if (m_strategy == AggregateStrategy::HASH) return;
  if (!m_join->group_list.empty() || m_join->having_cond != nullptr) return;

  struct Want {
    size_t chunk_idx;
    uint8_t mask;
    bool blocked;  // some consumer needs the values
  };
  std::vector<Want> wants;
  const auto want_for = [&wants](size_t chunk_idx) -> Want & {
    for (auto &w : wants)
      if (w.chunk_idx == chunk_idx) return w;
    wants.push_back({chunk_idx, 0, false});
    return wants.back();
  };

  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.value_expr != nullptr) {
      // A synthetic expression slot still consumes its base columns as values.
      // SUM(v) must not remove the v chunk also needed by SUM(v + 1).
      for (Field *field : info.expression_fields) {
        const auto it = m_field_to_batch_chunk_idx.find(field);
        if (it != m_field_to_batch_chunk_idx.end()) want_for(it->second).blocked = true;
      }
      continue;
    }
    if (info.source_field == nullptr) continue;
    if (info.batch_chunk_idx == static_cast<size_t>(-1) || info.batch_chunk_idx >= m_batch_col_chunks.size()) continue;
    // The producer can only skip a column it would otherwise have filled, i.e.
    // one the scan projection carries.
    TABLE *field_table = info.source_field->table;
    if (field_table == nullptr || field_table->read_set == nullptr ||
        !bitmap_is_set(field_table->read_set, info.source_field->field_index())) {
      want_for(info.batch_chunk_idx).blocked = true;
      continue;
    }
    uint8_t bits = 0;
    if (info.vectorizable) {
      switch (info.type) {
        case Item_sum::COUNT_FUNC:
          bits = to_mask(ReduceBit::kCount);
          break;
        case Item_sum::SUM_FUNC:
          bits = to_mask(ReduceBit::kSum);
          break;
        case Item_sum::MIN_FUNC:
        case Item_sum::MAX_FUNC:
          bits = to_mask(ReduceBit::kMinMax);
          break;
        default:
          break;
      }
    }
    // Only the fixed-width integer shapes BITPACK stores can be reduced.
    if (bits != 0 && Utils::Util::is_string(info.source_field->type())) bits = 0;

    Want &want = want_for(info.batch_chunk_idx);
    if (bits == 0)
      want.blocked = true;
    else
      want.mask |= bits;
  }

  for (const Want &want : wants)
    if (!want.blocked && m_batch_col_chunks[want.chunk_idx].valid())
      m_batch_col_chunks[want.chunk_idx].set_reduce_mask(want.mask);
}

int VectorizedAggregateIterator::AddReducedBatch(const PackedReduction &reduction,
                                                 const VectorizedGroupProcessor::AggregateInfo &info) {
  switch (info.type) {
    case Item_sum::COUNT_FUNC:
      down_cast<Item_sum_count *>(info.item)->add_value(reduction.non_null);
      break;
    case Item_sum::SUM_FUNC: {
      // A batch of nothing but NULLs adds no row, exactly as the value path.
      if (reduction.non_null == 0) break;
      my_decimal delta = DecimalFromInt128(reduction.sum);
      if (m_vectorizer.Sum(down_cast<Item_sum_sum *>(info.item), info.source_field, delta)) return kFatalError;
      break;
    }
    case Item_sum::MIN_FUNC:
    case Item_sum::MAX_FUNC: {
      if (!reduction.any) break;
      const longlong value =
          static_cast<longlong>(info.type == Item_sum::MIN_FUNC ? reduction.min_value : reduction.max_value);
      TABLE *source_table = info.source_field->table;
      const uint source_field_index = info.source_field->field_index();
      // Field::store() requires the column to be writable; an input column of
      // the aggregate is not, so mark it for the duration of the store exactly
      // as the value path does.
      const bool restore_write_set = source_table != nullptr && source_table->write_set != nullptr &&
                                     !bitmap_is_set(source_table->write_set, source_field_index);
      if (restore_write_set) bitmap_set_bit(source_table->write_set, source_field_index);
      info.source_field->set_notnull();
      const type_conversion_status status =
          info.source_field->store(value, info.source_field->is_flag_set(UNSIGNED_FLAG));
      if (restore_write_set) bitmap_clear_bit(source_table->write_set, source_field_index);
      if (status == TYPE_ERR_BAD_VALUE) return kFatalError;
      if (info.item->aggregator_add()) return kFatalError;
      break;
    }
    default:
      return kFatalError;
  }
  RAPID_COUNT(query_bitpacked_aggregate_rows_total, reduction.rows);
  return SHANNON_SUCCESS;
}

// Hoist out of BuildHashGroupKeyFromBatch()'s row loop everything that is
// constant across the batch: the chunk index, the serialized type byte, and the
// encoding branch. ColumnChunk::width() is fixed at construction (grow() only
// reallocates, it never changes m_field_width), so the branch chosen here stays
// correct for the life of the chunk.
void VectorizedAggregateIterator::ResolveGroupKeyFields() {
  m_group_key_fields.clear();
  m_group_key_fields_resolved = false;

  for (const Cached_item &cached : m_join->group_fields) {
    Item *item = cached.get_item();
    if (item == nullptr || item->type() != Item::FIELD_ITEM) return;
    Field *field = down_cast<Item_field *>(item)->field;
    if (field == nullptr) return;

    auto it = m_field_to_batch_chunk_idx.find(field);
    if (it == m_field_to_batch_chunk_idx.end() || it->second >= m_batch_col_chunks.size()) return;

    GroupKeyField gk;
    gk.field = field;
    gk.chunk_idx = it->second;
    gk.type = field->type();

    // Same predicate as the old inline fast paths, evaluated once. The bytes
    // appended below still match BuildHashGroupKey() exactly, so spill/rebuild
    // can keep mixing batch and row input.
    const size_t width = m_batch_col_chunks[gk.chunk_idx].width();
    gk.width = width;
    if (m_join->group_fields.size() == 1 && Utils::Util::is_string(gk.type) &&
        m_batch_dictionaries.find(field) != m_batch_dictionaries.end() && width == sizeof(uint32_t))
      gk.encoding = GroupKeyField::Encoding::kDictionary;
    else if (!field->is_unsigned() && gk.type == MYSQL_TYPE_LONG && width == sizeof(int32_t))
      gk.encoding = GroupKeyField::Encoding::kInt32;
    else if (!field->is_unsigned() && gk.type == MYSQL_TYPE_LONGLONG && width == sizeof(int64_t))
      gk.encoding = GroupKeyField::Encoding::kInt64;
    else if (IsRawBytesGroupKeyType(gk.type) && width == field->pack_length())
      gk.encoding = GroupKeyField::Encoding::kRawBytes;
    else
      gk.encoding = GroupKeyField::Encoding::kGeneric;

    if (!ShannonBase::Utils::Grow(m_group_key_fields, m_group_key_fields.size() + 1)) {
      AllocationError("Rapid aggregate group key descriptors allocation failed");
      return;
    }
    m_group_key_fields.push_back(gk);
  }

  m_group_key_fields_resolved = true;
}

bool VectorizedAggregateIterator::EnsureBatchCapacity(size_t capacity) {
  if (capacity == 0) return false;
  for (ColumnChunk &chunk : m_batch_col_chunks) {
    if (chunk.valid() && chunk.capacity() < capacity && !chunk.grow(capacity)) return false;
  }
  if (m_vectorizer.current_batch.initialized) {
    for (ColumnChunk &chunk : m_vectorizer.current_batch.column_chunks) {
      if (chunk.valid() && chunk.capacity() < capacity && !chunk.grow(capacity)) return false;
    }
    m_vectorizer.current_batch.capacity = std::max(m_vectorizer.current_batch.capacity, capacity);
  }
  return true;
}

bool VectorizedAggregateIterator::RestoreGroupKeyField(size_t row_idx) {
  List_iterator<Cached_item> it(m_join->group_fields);
  Cached_item *cached;
  while ((cached = it++)) {
    Item *item = cached->get_item();
    if (!item || item->type() != Item::FIELD_ITEM) continue;

    Field *field = down_cast<Item_field *>(item)->field;
    if (field == nullptr || RestoreBatchField(field, row_idx)) return true;
  }
  return false;
}

bool VectorizedAggregateIterator::AnalyzeAggregatesForVectorization() {
  m_vectorizer.aggregate_infos.clear();
  bool has_aggregates = false;
  bool all_vectorizable = true;

  for (Item_sum **item = m_join->sum_funcs; *item != nullptr; ++item) {
    VectorizedGroupProcessor::AggregateInfo info(&m_aux_memory);
    info.item = *item;
    info.type = (*item)->sum_func();
    info.vectorizable = IsSimpleAggregate(*item);
    info.source_field = GetPrimaryFieldForAggregate(*item);
    if (info.source_field == nullptr) {
      // SUM/AVG/COUNT over an expression: evaluate it into a synthetic field so
      // the rest of the pipeline treats it exactly like a column.
      if (Item *expr = GetAggregateValueExpr(*item); expr != nullptr) {
        if (Field *expr_field = CreateExpressionField(expr); expr_field != nullptr) {
          info.value_expr = expr;
          info.source_field = expr_field;
          info.expression.Compile(expr);
          bool failed = false;
          WalkItem(expr, enum_walk::PREFIX, [&](Item *item) {
            if (item->type() != Item::FIELD_ITEM) return false;
            Field *field = down_cast<Item_field *>(item)->field;
            if (std::find(info.expression_fields.begin(), info.expression_fields.end(), field) ==
                info.expression_fields.end()) {
              if (!ShannonBase::Utils::Grow(info.expression_fields, info.expression_fields.size() + 1))
                return failed = true;
              info.expression_fields.push_back(field);
            }
            return false;
          });
          if (failed) {
            AllocationError("Rapid aggregate expression fields allocation failed");
            return false;
          }
        }
      }
    }
    info.source_field_table_index = info.source_field ? static_cast<uint16_t>(info.source_field->field_index()) : 0;
    info.field_index = m_vectorizer.aggregate_infos.size();
    if (!ShannonBase::Utils::Grow(m_vectorizer.aggregate_infos, m_vectorizer.aggregate_infos.size() + 1)) {
      AllocationError("Rapid aggregate plan allocation failed");
      return false;
    }
    m_vectorizer.aggregate_infos.push_back(std::move(info));
    has_aggregates = true;
    all_vectorizable = all_vectorizable && info.vectorizable;
  }
  return has_aggregates && all_vectorizable;
}

bool VectorizedAggregateIterator::IsSimpleAggregate(Item_sum *item) const {
  if (item == nullptr || item->has_with_distinct()) return false;

  Field *field = GetPrimaryFieldForAggregate(item);

  // SUM/AVG/COUNT over an expression argument; the admissible shapes (and the
  // reason MIN/MAX are not among them) live in VectorizableAggregateValueExpr().
  if (field == nullptr && GetAggregateValueExpr(item) != nullptr) return true;

  switch (item->sum_func()) {
    case Item_sum::COUNT_FUNC: {
      if (field != nullptr || item->arg_count == 0) return true;
      Item *arg = item->get_arg(0);
      return arg != nullptr && arg->const_item() && !arg->is_null();
    }
    case Item_sum::SUM_FUNC: {
      if (field == nullptr || field->is_flag_set(UNSIGNED_FLAG)) return false;
      switch (field->type()) {
        case MYSQL_TYPE_LONG:
        case MYSQL_TYPE_LONGLONG:
        case MYSQL_TYPE_FLOAT:
        case MYSQL_TYPE_DOUBLE:
        case MYSQL_TYPE_NEWDECIMAL:
          return true;
        default:
          return false;
      }
    }
    case Item_sum::MIN_FUNC:
    case Item_sum::MAX_FUNC: {
      if (field == nullptr || field->is_flag_set(UNSIGNED_FLAG)) return false;
      if (VectorizableStringExtremum(item)) return true;
      switch (field->type()) {
        case MYSQL_TYPE_LONG:
        case MYSQL_TYPE_LONGLONG:
        case MYSQL_TYPE_FLOAT:
        case MYSQL_TYPE_DOUBLE:
        case MYSQL_TYPE_NEWDECIMAL:
          return true;
        default:
          return false;
      }
    }
    case Item_sum::AVG_FUNC: {
      if (field == nullptr || field->is_flag_set(UNSIGNED_FLAG)) return false;
      switch (field->type()) {
        case MYSQL_TYPE_LONG:
        case MYSQL_TYPE_LONGLONG:
        case MYSQL_TYPE_FLOAT:
        case MYSQL_TYPE_DOUBLE:
        case MYSQL_TYPE_NEWDECIMAL:
          return true;
        default:
          return false;
      }
    }
    default:
      return false;
  }
}

Field *VectorizedAggregateIterator::GetPrimaryFieldForAggregate(Item_sum *item) const {
  if (item->arg_count > 0) {
    Item *arg = item->get_arg(0);
    if (arg != nullptr) arg = arg->real_item();
    if (arg != nullptr && arg->type() == Item::FIELD_ITEM) return down_cast<Item_field *>(arg)->field;
  }
  return nullptr;
}

namespace {
/**
 * Whether `item` is an arithmetic tree this iterator may evaluate into a
 * synthetic field of the item's own declared type.
 *
 * The restriction is about scale, not about which functions are convenient.
 * Storing an evaluated value into a Field rounds it to that field's declared
 * scale, so this is only lossless where the exact result of the operation
 * already has exactly the declared scale. That holds for the arithmetic
 * operators below, but only after ExactDecimalScale() confirms the exact result
 * scale really equals the declared one -- MySQL clamps the declared scale at
 * DECIMAL_MAX_SCALE while the arithmetic itself does not, so the equality has
 * to be checked rather than assumed. An arbitrary function offers no such
 * guarantee either: its val_decimal() may carry more digits than its declared
 * type, in which case Item_sum would accumulate the unrounded value while we
 * would accumulate a rounded one.
 *
 * Leaves must be columns or constants; anything else (a subquery, another
 * aggregate, a CASE) is rejected.
 */
/**
 * Scale that my_decimal arithmetic actually produces for this subtree, or -1
 * when it cannot be established.
 *
 * This is NOT the same as item->decimals. Item_func_mul::result_precision()
 * declares decimals = min(s1 + s2, DECIMAL_MAX_SCALE), but decimal_op() returns
 * the exact my_decimal_mul result, which carries s1 + s2 digits. Whenever the
 * clamp bites -- DECIMAL(40,20) * DECIMAL(40,20) declares scale 30 and produces
 * scale 40 -- MySQL accumulates the unrounded value while storing it into a
 * field of the declared scale would round it. Comparing the two is what makes
 * the whitelist below an actual safety argument rather than a guess.
 */
int ExactDecimalScale(const Item *item, int depth = 0) {
  if (item == nullptr || depth > 16) return -1;

  const Item *real = item->real_item();
  if (real != nullptr && real->type() == Item::FIELD_ITEM) return real->decimals;
  if (item->const_item()) return item->decimals;
  if (item->type() != Item::FUNC_ITEM) return -1;

  const auto *func = down_cast<const Item_func *>(item);
  auto *mutable_func = const_cast<Item_func *>(func);
  switch (func->functype()) {
    case Item_func::NEG_FUNC:
      return ExactDecimalScale(mutable_func->arguments()[0], depth + 1);
    case Item_func::MUL_FUNC: {
      const int lhs = ExactDecimalScale(mutable_func->arguments()[0], depth + 1);
      const int rhs = ExactDecimalScale(mutable_func->arguments()[1], depth + 1);
      if (lhs < 0 || rhs < 0) return -1;
      return lhs + rhs;  // my_decimal_mul is exact
    }
    case Item_func::PLUS_FUNC:
    case Item_func::MINUS_FUNC: {
      const int lhs = ExactDecimalScale(mutable_func->arguments()[0], depth + 1);
      const int rhs = ExactDecimalScale(mutable_func->arguments()[1], depth + 1);
      if (lhs < 0 || rhs < 0) return -1;
      return std::max(lhs, rhs);  // my_decimal_add/sub is exact at max(s1,s2)
    }
    default:
      return -1;
  }
}

bool IsStorableArithmeticTree(const Item *item, int depth = 0) {
  if (item == nullptr || depth > 16) return false;

  const Item *real = item->real_item();
  if ((real != nullptr && real->type() == Item::FIELD_ITEM) || item->const_item()) return true;
  if (item->type() != Item::FUNC_ITEM) return false;

  const auto *func = down_cast<const Item_func *>(item);
  switch (func->functype()) {
    case Item_func::PLUS_FUNC:
    case Item_func::MINUS_FUNC:
    case Item_func::MUL_FUNC:
    case Item_func::NEG_FUNC:
      break;
    default:
      // Division is excluded deliberately. my_decimal_div rounds to a scale
      // derived from div_precision_increment, which is a session variable, so
      // the "exact result already has the declared scale" argument that makes
      // the others safe does not hold for it by construction.
      return false;
  }

  auto *mutable_func = const_cast<Item_func *>(func);
  for (uint i = 0; i < func->argument_count(); ++i) {
    if (!IsStorableArithmeticTree(mutable_func->arguments()[i], depth + 1)) return false;
  }
  return true;
}
}  // namespace

Item *VectorizedAggregateIterator::GetAggregateValueExpr(Item_sum *item) const {
  return VectorizableAggregateValueExpr(item);
}

bool VectorizableStringExtremum(Item_sum *item) {
  if (!item || item->has_with_distinct() || item->arg_count != 1 ||
      (item->sum_func() != Item_sum::MIN_FUNC && item->sum_func() != Item_sum::MAX_FUNC))
    return false;
  Item *arg = item->get_arg(0)->real_item();
  if (arg->type() != Item::FIELD_ITEM) return false;
  Field *field = down_cast<Item_field *>(arg)->field;
  return field && Utils::Util::is_string(field->type()) && !Utils::Util::is_off_page(field) &&
         field->real_type() != MYSQL_TYPE_ENUM && field->real_type() != MYSQL_TYPE_SET;
}

Item *VectorizableAggregateValueExpr(Item_sum *item) {
  // Only SUM/AVG/COUNT: their vectorized routes hand the reduced value straight
  // to Item_sum::add_value()/add_count() and never re-drive the aggregate
  // through aggregator_add(), which would re-evaluate args[0] from the base
  // columns of whatever row is current. See the header for why MIN/MAX cannot
  // join them.
  if (item == nullptr) return nullptr;
  switch (item->sum_func()) {
    case Item_sum::SUM_FUNC:
    case Item_sum::AVG_FUNC:
    case Item_sum::COUNT_FUNC:
      break;
    default:
      return nullptr;
  }
  if (item->has_with_distinct()) return nullptr;

  // Only a genuine expression qualifies: a bare column is the fast path above,
  // and a constant needs no per-row evaluation at all.
  if (item->arg_count != 1) return nullptr;
  Item *arg = item->get_arg(0);
  if (arg == nullptr) return nullptr;
  if (arg->real_item() != nullptr && arg->real_item()->type() == Item::FIELD_ITEM) return nullptr;
  if (arg->const_item()) return nullptr;
  if (!IsStorableArithmeticTree(arg)) return nullptr;

  // The exact result scale must equal the scale the synthetic field will have,
  // or store_decimal() would round a value MySQL accumulates unrounded. This is
  // where DECIMAL(40,20) * DECIMAL(40,20) is turned away: exact scale 40,
  // declared scale clamped to DECIMAL_MAX_SCALE = 30.
  if (arg->result_type() == DECIMAL_RESULT) {
    const int exact_scale = ExactDecimalScale(arg);
    if (exact_scale < 0 || exact_scale != static_cast<int>(arg->decimals)) return nullptr;
  }

  // Exact result types only. A REAL expression is excluded because
  // ProcessSumAggregates()/ProcessAvgAggregates() route FLOAT/DOUBLE through
  // their scalar fallback, which replays rows via aggregator_add() and would
  // re-evaluate the expression from the base columns.
  //
  // Integer expressions are carried in a DECIMAL field rather than an integer
  // one -- see CreateExpressionField() for why that costs nothing.
  switch (arg->result_type()) {
    case DECIMAL_RESULT:
    case INT_RESULT:
      break;
    default:
      return nullptr;
  }
  if (arg->unsigned_flag) return nullptr;  // matches the bare-column restriction
  return arg;
}

Field *VectorizedAggregateIterator::CreateExpressionField(Item *expr) const {
  if (expr == nullptr) return nullptr;

  /*
    Always a DECIMAL field, even when the expression is integral.

    The obvious choice for an INT_RESULT expression is Field_longlong, but this
    field has to work with table == nullptr (below), and Field_longlong::store()
    and val_int() dereference table->s->db_low_byte_first unconditionally.
    Field_new_decimal goes straight through my_decimal2binary/binary2my_decimal
    and touches nothing else.

    Carrying an integer as DECIMAL costs no accuracy and no generality: an
    integer converts to decimal exactly (scale 0), and MySQL already accumulates
    SUM/AVG over an integer argument in a my_decimal -- Item_sum_sum resolves to
    DECIMAL_RESULT for an INT_RESULT argument. ProcessSumAggregates() likewise
    already reduces a bare BIGINT column with ColumnChunkOper::Sum<my_decimal>
    and hands the result to Item_sum_sum::add_value(). So an integer expression
    lands on exactly the same route a plain integer column already takes.
  */
  const uint8 scale = (expr->result_type() == INT_RESULT) ? 0 : std::min<uint>(expr->decimals, DECIMAL_MAX_SCALE);
  uint precision = std::min<uint>(expr->decimal_precision(), DECIMAL_MAX_PRECISION);
  if (precision < scale) precision = scale;
  if (precision == 0) precision = 1;

  const uint32 length = my_decimal_precision_to_length(precision, scale, expr->unsigned_flag);
  Field *field = new (current_thd->mem_root)
      Field_new_decimal(length, /*is_nullable=*/true, expr->item_name.ptr(), scale, expr->unsigned_flag);
  if (field == nullptr) return nullptr;

  // The field arrives without storage. Give it a private buffer: one leading
  // null byte followed by the value, which is the layout move_field() expects,
  // so is_null()/set_null() answer from our own buffer.
  const size_t bytes = field->pack_length() + 1;
  uchar *buffer = pointer_cast<uchar *>(current_thd->mem_root->Alloc(bytes));
  if (buffer == nullptr) return nullptr;
  std::memset(buffer, 0, bytes);
  field->move_field(buffer + 1, buffer, 1);

  // No table. This field is not a column of one: it has no slot in
  // read_set/write_set, so leaving a table pointer set would make every
  // ASSERT_COLUMN_MARKED_FOR_READ/WRITE consult an unrelated column's bit and
  // abort a debug build on the first store. A null table is the documented
  // state for a field built purely to hold a converted value (Field::set_warning
  // says so), and both asserts short-circuit on it.
  field->table = nullptr;
  return field;
}

bool VectorizedAggregateIterator::CanEvaluateExpressionsFromBatch() const {
  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.value_expr == nullptr) continue;
    if (info.source_field == nullptr) return false;
    // The accumulation path stores DECIMAL and INT arguments; anything else keeps the
    // row semantics it was written for.
    const Item_result result_type = info.value_expr->result_type();
    if (result_type != DECIMAL_RESULT && result_type != INT_RESULT) return false;

    for (Field *field : info.expression_fields) {
      auto it = field != nullptr ? m_field_to_batch_chunk_idx.find(field) : m_field_to_batch_chunk_idx.end();
      if (it == m_field_to_batch_chunk_idx.end() || it->second >= m_batch_col_chunks.size() ||
          !m_batch_col_chunks[it->second].valid() || Utils::Util::is_string(field->type()) ||
          Utils::Util::is_off_page(field) || m_batch_col_chunks[it->second].width() != field->pack_length())
        return false;
    }
  }
  return true;
}

int VectorizedAggregateIterator::ReadSourceBatch(size_t &rows, bool selected) {
  // Synthetic expression slots are owned by this operator. The child sees
  // only its own schema, for both HASH and STREAMING ingestion.
  m_expression_chunk_scratch.clear();
  while (m_batch_col_chunks.size() > m_source_batch_columns) {
    m_expression_chunk_scratch.emplace_back(std::move(m_batch_col_chunks.back()));
    m_batch_col_chunks.pop_back();
  }
  m_hash_batch_selection.clear();
  const int result = selected ? m_batch_source->ReadSelectedBatch(m_batch_col_chunks, m_vectorizer.opt_batch_size, rows,
                                                                  m_hash_batch_selection)
                              : m_batch_source->ReadBatch(m_batch_col_chunks, m_vectorizer.opt_batch_size, rows);
  while (!m_expression_chunk_scratch.empty()) {
    m_batch_col_chunks.emplace_back(std::move(m_expression_chunk_scratch.back()));
    m_expression_chunk_scratch.pop_back();
  }
  if (result != 0 && result != HA_ERR_END_OF_FILE) return result;
  if (rows) {
    for (auto &info : m_vectorizer.aggregate_infos) {
      info.dictionary_order.reset();
      if (info.type != Item_sum::MIN_FUNC && info.type != Item_sum::MAX_FUNC) continue;
      Field *field = info.source_field;
      auto dictionary = m_batch_dictionaries.find(field);
      if (dictionary == m_batch_dictionaries.end()) continue;
      if (field->type() == MYSQL_TYPE_STRING && (thd()->variables.sql_mode & MODE_PAD_CHAR_TO_FULL_LENGTH)) continue;
      info.dictionary_order = dictionary->second->order_ranks(
          field->charset(), field->type() == MYSQL_TYPE_STRING && field->charset() != &my_charset_bin);
    }
  }
  if (rows && HasExpressionAggregate() && BuildExpressionChunksFromBatch(rows)) {
    if (!thd()->is_error())
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid aggregate could not evaluate its input expressions");
    return 1;
  }
  return result;
}

bool VectorizedAggregateIterator::BuildExpressionChunksFromBatch(size_t rows) {
  for (auto &info : m_vectorizer.aggregate_infos) {
    if (info.value_expr == nullptr || info.source_field == nullptr) continue;
    if (info.batch_chunk_idx == static_cast<size_t>(-1) || info.batch_chunk_idx >= m_batch_col_chunks.size())
      return true;
    ColumnChunk &target = m_batch_col_chunks[info.batch_chunk_idx];
    if (!target.valid()) return true;

    if (info.expression.Evaluate(m_batch_col_chunks, rows) && info.expression.Store(&target, rows)) {
      m_stats.expression_batch_rows += rows;
      RAPID_COUNT(query_vectorized_expression_rows_total, rows);
      continue;
    }
    // A failed speculative evaluation must not leave partial output behind.
    target.clear();
    DBUG_EXECUTE_IF("rapid_require_batch_expression", {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid expression used scalar evaluation");
      return true;
    });
    m_stats.expression_scalar_rows += rows;
    RAPID_COUNT(query_scalar_expression_rows_total, rows);

    Field *out = info.source_field;
    Item *expr = info.value_expr;
    for (size_t row = 0; row < rows; ++row) {
      for (Field *field : info.expression_fields) {
        auto it = m_field_to_batch_chunk_idx.find(field);
        if (it == m_field_to_batch_chunk_idx.end() || it->second >= m_batch_col_chunks.size()) return true;
        if (RestoreFieldFromChunk(field, m_batch_col_chunks[it->second], row)) return true;
      }

      bool is_null = false;
      my_decimal buffer;
      if (expr->result_type() == DECIMAL_RESULT) {
        my_decimal *value = expr->val_decimal(&buffer);
        is_null = expr->null_value || value == nullptr;
        if (!is_null) {
          out->set_notnull();
          if (out->store_decimal(value) > 1) return true;
        }
      } else {
        const longlong value = expr->val_int();
        is_null = expr->null_value;
        if (!is_null) {
          my_decimal converted;
          int2my_decimal(E_DEC_FATAL_ERROR, value, expr->unsigned_flag, &converted);
          out->set_notnull();
          if (out->store_decimal(&converted) > 1) return true;
        }
      }
      if (is_null) out->set_null();
      if (current_thd->is_error()) return true;
      if (!target.add(is_null ? nullptr : out->data_ptr(), is_null ? 0 : out->pack_length(), is_null)) return true;
    }
  }
  return false;
}

bool VectorizedAggregateIterator::HasExpressionAggregate() const {
  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.value_expr != nullptr) return true;
  }
  return false;
}

bool VectorizedAggregateIterator::EvaluateExpressionFields() {
  for (auto &info : m_vectorizer.aggregate_infos) {
    if (info.value_expr == nullptr || info.source_field == nullptr) continue;

    ++m_stats.expression_scalar_rows;
    RAPID_COUNT(query_scalar_expression_rows_total, 1);

    Item *expr = info.value_expr;
    if (expr->result_type() == DECIMAL_RESULT) {
      my_decimal buffer;
      my_decimal *value = expr->val_decimal(&buffer);
      if (expr->null_value || value == nullptr) {
        info.source_field->set_null();
      } else {
        info.source_field->set_notnull();
        if (info.source_field->store_decimal(value) > 1) return true;
      }
    } else {
      // INT_RESULT: exact conversion into the same decimal representation.
      const longlong value = expr->val_int();
      if (expr->null_value) {
        info.source_field->set_null();
      } else {
        my_decimal buffer;
        int2my_decimal(E_DEC_FATAL_ERROR, value, expr->unsigned_flag, &buffer);
        info.source_field->set_notnull();
        if (info.source_field->store_decimal(&buffer) > 1) return true;
      }
    }
    if (current_thd->is_error()) return true;
  }
  return false;
}

// Row-level helpers
bool VectorizedAggregateIterator::AppendCurrentRowToChunks() {
  // The row is live in the table buffers here; derive expression values before
  // anything reads source_field. A failure must abort the statement rather than
  // append the previous row's leftover value a second time.
  if (EvaluateExpressionFields()) return true;
  for (size_t i = 0; i < m_vectorizer.aggregate_infos.size(); ++i) {
    const auto &agg_info = m_vectorizer.aggregate_infos[i];
    if (!agg_info.vectorizable || !agg_info.source_field) continue;
    auto &chunk = m_vectorizer.current_batch.column_chunks[i];
    Field *field = agg_info.source_field;
    bool is_null = field->is_null();
    const uchar *data = is_null ? nullptr : field->data_ptr();
    size_t data_len = is_null ? 0 : field->pack_length();
    if (!chunk.add(data, data_len, is_null)) return AllocationError("Rapid aggregate could not append a column row");
    if (!is_null) m_stats.bytes_copied += data_len;
  }
  m_vectorizer.current_batch.row_count++;
  return false;
}

void VectorizedAggregateIterator::RestoreRowFromBatch(size_t row_idx, size_t agg_idx) {
  if (agg_idx >= m_vectorizer.aggregate_infos.size() || row_idx >= m_vectorizer.current_batch.row_count) return;
  const auto &info = m_vectorizer.aggregate_infos[agg_idx];
  // Restoring is only meaningful for a real column: callers follow it with
  // aggregator_add(), which re-reads args[0]. For an expression aggregate that
  // would re-evaluate against whatever base columns are currently loaded and
  // silently produce a wrong result, so IsSimpleAggregate() must never admit an
  // expression whose path lands here.
  assert(info.value_expr == nullptr);
  if (info.value_expr != nullptr) return;
  auto &chunk = m_vectorizer.current_batch.column_chunks[agg_idx];
  if (chunk.nullable(row_idx)) {
    info.source_field->set_null();
  } else {
    info.source_field->set_notnull();
    memcpy((void *)info.source_field->data_ptr(), chunk.data(row_idx), chunk.width());
    m_stats.bytes_copied += chunk.width();
  }

  m_vectorizer.current_batch.initialized = true;
}

void VectorizedAggregateIterator::UpdateBatchSizeFromPerformance(double processing_time_ms) {
  m_vectorizer.recent_processing_times[m_vectorizer.time_index] = processing_time_ms;
  m_vectorizer.time_index = (m_vectorizer.time_index + 1) % 10;

  double avg_time = 0.0;
  for (int i = 0; i < 10; ++i) avg_time += m_vectorizer.recent_processing_times[i];
  avg_time /= 10.0;

  if (m_stats.total_batches_processed % 10 == 0 && m_stats.total_batches_processed > 10) {
    size_t candidate = m_vectorizer.opt_batch_size;
    if (avg_time > m_target_batch_time_ms * 2.0)
      candidate = std::max(candidate / 2, m_min_batch_size);
    else if (avg_time < m_target_batch_time_ms && candidate < m_max_batch_size)
      candidate = std::min(candidate * 2, m_max_batch_size);

    // Capacity follows the adaptive batch size. Previously opt_batch_size
    // could grow past the buffers allocated by Setup*Chunks(), making the next
    // ReadBatch() fail exactly when the adaptive policy decided to scale up.
    if (candidate <= m_vectorizer.opt_batch_size || EnsureBatchCapacity(candidate))
      m_vectorizer.opt_batch_size = candidate;
  }
}

void VectorizedAggregateIterator::SetNullRowFlag(bool is_null_row) { m_source->SetNullRowFlag(is_null_row); }
void VectorizedAggregateIterator::StartPSIBatchMode() { m_source->StartPSIBatchMode(); }
void VectorizedAggregateIterator::EndPSIBatchModeIfStarted() { m_source->EndPSIBatchModeIfStarted(); }

void VectorizedAggregateIterator::UnlockRow() {
  // Same as original AggregateIterator - can't unlock aggregated rows
  // Most likely, HAVING failed. Ideally, we'd like to backtrack and
  // unlock all rows that went into this aggregate, but we can't do that,
  // and we also can't unlock the _current_ row, since that belongs to a
  // different group. Thus, do nothing.
}

void VectorizedAggregateIterator::SetRollupLevel(int level) {
  if (m_rollup && m_current_rollup_pos != level) {
    m_current_rollup_pos = level;
    for (Item_rollup_group_item *item : m_join->rollup_group_items) item->set_current_rollup_level(level);
    for (Item_rollup_sum_switcher *item : m_join->rollup_sums) item->set_current_rollup_level(level);
  }
}

VectorizedTemptableAggregateIterator::VectorizedTemptableAggregateIterator(
    THD *thd, unique_ptr_destroy_only<RowIterator> subquery_iterator, Temp_table_param *temp_table_param, TABLE *table,
    unique_ptr_destroy_only<RowIterator> table_iterator, JOIN *join, int ref_slice, pack_rows::TableCollection tables,
    bool rollup, AggregateStrategy strategy, ORDER *hash_output_order, double expected_rows, size_t hash_memory_limit)
    : TableRowIterator(thd, table),
      m_agg_iterator(NewIterator<VectorizedAggregateIterator>(thd, thd->mem_root, std::move(subquery_iterator), join,
                                                              std::move(tables), rollup, strategy, hash_output_order,
                                                              expected_rows, hash_memory_limit)),
      m_table_iterator(std::move(table_iterator)),
      m_temp_table_param(temp_table_param),
      m_join(join),
      m_ref_slice(ref_slice) {}

bool VectorizedTemptableAggregateIterator::WriteCurrentGroup() {
  TABLE *t = table();

  // Materialize this group's non-aggregate SELECT expressions into the temp row.
  if (copy_funcs(m_temp_table_param, thd(), CFT_FIELDS)) return true;

  if (using_hash_key()) {
    // Recompute all copied funcs so the hash_field is populated.
    if (copy_funcs(m_temp_table_param, thd())) return true;
  } else {
    // Evaluate the GROUP BY key items into the temp-table group fields and
    // stash the per-key null flag, mirroring TemptableAggregateIterator.
    for (ORDER *group = t->group; group != nullptr; group = group->next) {
      Item *item = *group->item;
      item->save_org_in_field(group->field_in_tmp_table);
      if (thd()->is_error()) return true;
      if (item->is_nullable()) group->buff[-1] = static_cast<char>(group->field_in_tmp_table->is_null());
    }
  }

  {
    // SELECT-list expressions that feed the temp table must be evaluated with
    // the tmp-table ref slice active (same reason as core MySQL).
    Switch_ref_item_slice slice_switch(m_join, m_ref_slice);

    if (!using_hash_key()) {
      ORDER *group = t->group;
      KEY_PART_INFO *key_part = t->key_info[0].key_part;
      for (; group != nullptr; group = group->next, ++key_part) {
        if (key_part->null_bit) memcpy(t->record[0] + key_part->offset - 1, group->buff - 1, 1);
      }
      if (copy_funcs(m_temp_table_param, thd())) return true;
    }

    // The group is already fully aggregated in the Item_sum objects (Rapid
    // accumulated it), so store their finished values straight into the temp
    // columns.  This differs from core MySQL's init/update_tmptable_sum_func(),
    // which accumulate row-by-row into result_field from args[0].
    for (Item_sum **f = m_join->sum_funcs; *f != nullptr; ++f) {
      Item_sum *func = *f;
      Field *result_field = func->get_result_field();
      if (result_field == nullptr) continue;
      result_field->set_notnull();
      func->save_in_field(result_field, /*no_conversions=*/true);
      if (thd()->is_error()) return true;
    }
  }

  int error = t->file->ha_write_row(t->record[0]);
  if (error == 0) return false;

  if (error == HA_ERR_FOUND_DUPP_KEY || error == HA_ERR_FOUND_DUPP_UNIQUE) {
    // A correct hash/stream aggregate emits every group exactly once, so a
    // duplicate temp-table key means two group keys that are distinct in Rapid
    // collapsed to the same temp-table key. The known cause is grouping on a
    // TIMESTAMP in a DST timezone (non-deterministic); mirror core MySQL's
    // TemptableAggregateIterator diagnostic for that case instead of a generic
    // plugin error, and never silently merge the groups.
    if (error == HA_ERR_FOUND_DUPP_KEY) {
      for (ORDER *group = t->group; group != nullptr; group = group->next) {
        if (group->field_in_tmp_table != nullptr && group->field_in_tmp_table->type() == MYSQL_TYPE_TIMESTAMP) {
          my_error(ER_GROUPING_ON_TIMESTAMP_IN_DST, MYF(0));
          return true;
        }
      }
    }
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid vectorized GROUP BY produced a duplicate temp-table key");
    return true;
  }

  // In-memory temp table exhausted: convert it to an on-disk table. With
  // insert_last_record=true, create_ondisk_from_heap re-inserts record[0] into
  // the new table itself (see sql/sql_tmp_table.cc and core MySQL's
  // TemptableAggregateIterator::move_table_to_disk), so this group must NOT be
  // written again here.
  if (create_ondisk_from_heap(thd(), t, error, /*insert_last_record=*/true, /*ignore_last_dup=*/false,
                              /*is_duplicate=*/nullptr))
    return true;
  return false;
}

bool VectorizedTemptableAggregateIterator::Init() {
  DBUG_EXECUTE_IF("rapid_iterator_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid iterator allocation failure");
    return true;
  });
  if (!m_materialized) {
    // Feed the aggregate from base-table values.
    m_join->set_ref_item_slice(REF_SLICE_SAVED_BASE);

    if (m_agg_iterator->Init()) return true;

    if (!table()->is_created()) {
      if (instantiate_tmp_table(thd(), table())) return true;
      empty_record(table());
    } else {
      if (table()->file->inited) table()->file->ha_index_or_rnd_end();
      table()->file->ha_delete_all_rows();
    }

    for (;;) {
      const int read_error = m_agg_iterator->Read();
      if (read_error > 0 || thd()->is_error()) return true;
      if (read_error < 0) break;  // EOF: every group produced
      if (thd()->killed) {
        thd()->send_kill_message();
        return true;
      }
      if (WriteCurrentGroup()) return true;
    }

    table()->materialized = true;
    m_materialized = true;
  }

  if (m_ref_slice != -1 && !m_join->ref_items[m_ref_slice].is_null()) m_join->set_ref_item_slice(m_ref_slice);
  return m_table_iterator->Init();
}

int VectorizedTemptableAggregateIterator::Read() {
  if (m_join != nullptr && m_ref_slice != -1 && !m_join->ref_items[m_ref_slice].is_null()) {
    m_join->set_ref_item_slice(m_ref_slice);
  }
  return m_table_iterator->Read();
}

namespace {
struct PartialValue {
  uint64_t count{0};
  Utils::DecimalSum sum;
};
struct PartialGroup {
  explicit PartialGroup(std::pmr::memory_resource *memory) : row(memory), values(memory) {}
  uint64_t ordinal{UINT64_MAX};
  std::pmr::vector<uchar> row;
  std::pmr::vector<PartialValue> values;
};
using PartialMap = std::pmr::unordered_map<std::pmr::string, PartialGroup>;
// Files are private to one worker until join. Serialize the digit words pointed
// to by buf, never the pointer itself; the reader keeps its own internal buffer.
template <class Transfer>
bool TransferDecimal(my_decimal *value, bool write, Transfer &&transfer) {
  int32_t intg = value->intg, frac = value->frac;
  uint8_t sign = value->sign();
  if (transfer(&intg, sizeof(intg)) || transfer(&frac, sizeof(frac)) || transfer(&sign, sizeof(sign)) ||
      transfer(value->buf, DECIMAL_BUFF_LENGTH * sizeof(decimal_digit_t)))
    return true;
  if (!write) {
    value->intg = intg;
    value->frac = frac;
    value->decimal_t::sign = sign != 0;
  }
  return false;
}
}  // namespace

int VectorizedAggregateIterator::TryBuildParallelGroups() {
  const auto isolation = ResMgmt::work_governor().mode();
  // Native SYSTEM workers cannot join a DBA's USER AP resource group. Preserve
  // the CPU isolation contract until a SYSTEM AP group is configured for them.
  // AUTO also binds registered background workers to TP CPUs; using those for
  // AP would violate its automatic CPU split, so AUTO keeps the serial path.
  if (Morsel::ParallelWorkers(thd()) <= 1 || !m_batch_source || m_rollup ||
      isolation == ResMgmt::IsolationMode::STRICT_CPU || isolation == ResMgmt::IsolationMode::AUTO)
    return -1;
  // SetupBatchChunks() sizes the batch layout from aggregate_infos, and every
  // later accumulate indexes that layout through it. Describe the aggregates
  // first: a bail-out below leaves the serial path running on the same layout.
  if (!m_vectorizer.analysis_complete) {
    m_vectorizer.can_vectorize_curr_grp = AnalyzeAggregatesForVectorization();
    m_vectorizer.analysis_complete = true;
    if (thd()->is_error()) return 1;
  }
  if (!m_batch_chunks_initialized && SetupBatchChunks()) return 1;
  if (!m_group_key_fields_resolved || !CanMaterializeBatchRows()) return -1;

  // Native-plan metadata is speculative too. Once merging changes the
  // foreground groups, however, an allocation failure must abort the statement.
  // Either way it is a return value, not an exception.
  const auto allocation_error = [&]() -> int {
    if (!m_parallel_output && !thd()->is_error() &&
        m_aux_memory.last_failure() == ResMgmt::AllocationFailure::kBudgetExhausted) {
      RAPID_COUNT(query_parallel_fallbacks_total, 1);
      return -1;
    }
    return AllocationError("Rapid parallel pipeline allocation failed");
  };

  std::pmr::vector<VectorizedExpression> programs(&m_aux_memory);
  std::pmr::vector<Field *> fields(&m_aux_memory);
  std::pmr::vector<size_t> field_widths(&m_aux_memory);
  std::pmr::vector<size_t> group_columns(&m_aux_memory);
  std::pmr::vector<std::shared_ptr<const Compress::Dictionary::OrderRanks>> ranks(&m_aux_memory);
  std::pmr::vector<size_t> count_columns(&m_aux_memory);
  const size_t aux_limit = m_aux_memory.limit();
  DBUG_EXECUTE_IF("rapid_parallel_plan_budget", { m_aux_memory.set_limit(m_aux_memory.used()); });
  const bool fields_reserved = Utils::Reserve(fields, m_source_batch_columns);
  m_aux_memory.set_limit(aux_limit);
  if (!fields_reserved || !Utils::Reserve(field_widths, m_source_batch_columns)) return allocation_error();

  size_t row_bytes = 0, scratch_bytes = 512 * 1024;
  for (size_t i = 0; i < m_source_batch_columns; ++i) {
    Field *field = m_batch_col_chunks[i].source_field();
    if (!field) continue;
    const size_t width = m_batch_col_chunks[i].width();
    fields.push_back(field);
    field_widths.push_back(width);
    row_bytes += 1 + width;
    scratch_bytes += 2048 * (width + 1);
  }
  // Check the source's claim count before compiling expression programs.
  std::unique_ptr<Morsel::ParallelSource> source;
  if (!Utils::TryAllocation([&] { source = m_batch_source->CreateParallelSource(&m_aux_memory, fields); }))
    return allocation_error();
  if (thd()->is_error()) return 1;
  if (!source || source->tasks() < 2) return -1;
  const size_t prospective =
      std::min({size_t(Morsel::ParallelWorkers(thd())), ResMgmt::work_governor().parallel_limit()});
  if (!Morsel::EnoughWorkForWorkers(prospective,
                                    static_cast<double>(source->tasks()) * Morsel::ParallelQueue::kClaimRows))
    return -1;

  if (!m_vectorizer.can_vectorize_curr_grp || thd()->is_error()) return thd()->is_error() ? 1 : -1;
  if (!Utils::Reserve(group_columns, m_group_key_fields.size()) || !Utils::Reserve(ranks, m_group_key_fields.size()) ||
      !Utils::Reserve(programs, m_vectorizer.aggregate_infos.size()) ||
      !Utils::Reserve(count_columns, m_vectorizer.aggregate_infos.size()))
    return allocation_error();
  for (const auto &group : m_group_key_fields) {
    auto it = std::find(fields.begin(), fields.end(), group.field);
    if (it == fields.end()) return -1;
    group_columns.push_back(it - fields.begin());
    std::shared_ptr<const Compress::Dictionary::OrderRanks> order;
    if (Utils::Util::is_string(group.field->type())) {
      auto dict = m_batch_dictionaries.find(group.field);
      if (dict == m_batch_dictionaries.end()) return -1;
      order = dict->second->order_ranks(group.field->charset(), group.field->type() == MYSQL_TYPE_STRING);
      if (!order) return -1;
    } else if (group.encoding == GroupKeyField::Encoding::kGeneric || group.field->type() == MYSQL_TYPE_FLOAT ||
               group.field->type() == MYSQL_TYPE_DOUBLE)
      return -1;
    ranks.push_back(std::move(order));
  }
  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.type != Item_sum::COUNT_FUNC && info.type != Item_sum::SUM_FUNC && info.type != Item_sum::AVG_FUNC)
      return -1;
    programs.emplace_back(&m_aux_memory);
    size_t count_col = SIZE_MAX;
    // COUNT(field) supports encoded strings without evaluating them as numbers.
    if (info.type == Item_sum::COUNT_FUNC && info.source_field && !info.value_expr) {
      auto it = std::find(fields.begin(), fields.end(), info.source_field);
      if (it == fields.end()) return -1;
      count_col = it - fields.begin();
    } else if (!programs.back().Compile(info.item->get_arg(0)))
      return -1;
    count_columns.push_back(count_col);
    scratch_bytes += programs.back().row_bytes() * 1024 + 4096;
  }
  // Worst-case encoded key for one row: a null flag per group column plus its
  // value. Reserved once per worker so the row loop never grows the string.
  size_t group_key_bytes = 0;
  for (size_t k = 0; k < group_columns.size(); ++k)
    group_key_bytes += 1 + (ranks[k] ? sizeof(uint32_t) : field_widths[group_columns[k]]);
  scratch_bytes += source->extra_scratch_bytes();
  const size_t workers =
      std::min({size_t(Morsel::ParallelWorkers(thd())), source->tasks(), ResMgmt::work_governor().parallel_limit(),
                m_hash_memory_limit / (scratch_bytes + 128 * 1024)});
  if (workers < 2) return -1;
  // The source's claim count is the only row bound available before any input
  // is consumed, and it already scales with the data actually present.
  if (!Morsel::EnoughWorkForWorkers(
          workers, static_cast<double>(source->tasks()) * static_cast<double>(Morsel::ParallelQueue::kClaimRows)))
    return -1;
  RAPID_COUNT(query_parallel_tasks_total, source->tasks());
  bool inject_failure = false, tiny_budget = false, inject_retry = false;
  DBUG_EXECUTE_IF("rapid_parallel_worker_failure", { inject_failure = true; });
  DBUG_EXECUTE_IF("rapid_parallel_tiny_budget", { tiny_budget = true; });
  DBUG_EXECUTE_IF("rapid_parallel_serial_retry", { inject_retry = true; });
  DEBUG_SYNC(thd(), "rapid_before_parallel_workers");
  // Empty coordinator hash arena gives its entire half of the EXISTING query
  // reservation to workers. No worker asks the query governor for another grant
  // or evicts an operator belonging to the foreground thread.
  // Retain the empty arena on every failure/retry exit. Its descriptor is
  // charged to aux memory and its hash resource owns no worker-visible state.
  if (!m_hash_arena) m_hash_arena = CreateHashArena();
  if (!m_hash_arena) return allocation_error();
  assert(m_hash_arena->groups.empty() && m_hash_arena->memory.used_bytes() == 0);
  const size_t share = m_hash_memory_limit / workers;
  std::pmr::vector<std::unique_ptr<HashSpillFile>> files(&m_aux_memory);
  if (!Utils::Reserve(files, workers)) return allocation_error();
  for (size_t w = 0; w < workers; ++w) {
    auto file = CreateHashSpillFile();
    if (!file) {
      if (m_aux_memory.last_failure() == ResMgmt::AllocationFailure::kBudgetExhausted) return allocation_error();
      return ReportHashSpillError("could not create parallel partial file");
    }
    files.push_back(std::move(file));
  }
  std::atomic<bool> retry{false};
  std::atomic<uint64_t> input_rows{0}, local_spills{0};
  const auto run = Morsel::RunParallelWorkers(
      thd(), workers, [&](size_t worker_index, THD *worker, const std::atomic<bool> &cancelled) -> const char * {
        if (inject_failure && worker_index == 0) return "Rapid injected parallel worker failure";
        ResMgmt::BoundedMemoryResource scratch(scratch_bytes),
            groups_memory(tiny_budget ? std::min<size_t>(64 * 1024, share - scratch_bytes) : share - scratch_bytes);
        std::pmr::vector<VectorizedExpression> expressions(&scratch);
        if (!ShannonBase::Utils::Reserve(expressions, programs.size()) || !ShannonBase::Utils::TryAllocation([&] {
              for (size_t p = 0; p < programs.size(); ++p) expressions.emplace_back(&scratch);
            })) {
          retry.store(true, std::memory_order_relaxed);
          return nullptr;
        }
        for (size_t a = 0; a < programs.size(); ++a) {
          if (!programs[a].compiled() || expressions[a].CopyProgram(programs[a])) continue;
          if (scratch.last_failure() == ResMgmt::AllocationFailure::kBudgetExhausted) {
            retry.store(true, std::memory_order_relaxed);
            return nullptr;
          }
          return "Rapid could not copy parallel expression program";
        }
        auto *file = files[worker_index].get();
        std::optional<PartialMap> groups;
        groups.emplace(&groups_memory);
        std::pmr::string key(&scratch);
        if (!ShannonBase::Utils::Reserve(key, group_key_bytes)) {
          retry.store(true, std::memory_order_relaxed);
          return nullptr;
        }
        const auto flush = [&]() {
          ResMgmt::SpillIoScope io(worker, file->file);
          if (!io) return true;
          const auto write = [&](const void *data, size_t bytes) { return !file->file.append(data, bytes); };
          for (const auto &entry : *groups) {
            if (cancelled.load(std::memory_order_acquire)) return false;
            const auto &group = entry.second;
            if (write(&group.ordinal, sizeof(group.ordinal)) || write(group.row.data(), row_bytes)) return true;
            for (const auto &value : group.values) {
              my_decimal sum;
              if (value.sum.Get(&sum) || write(&value.count, sizeof(value.count)) || TransferDecimal(&sum, true, write))
                return true;
            }
            ++file->records;
          }
          groups.reset();
          groups.emplace(&groups_memory);
          return false;
        };
        bool io_error = false;
        const bool scan_error = source->Execute(
            worker, &scratch, cancelled,
            [&](const std::pmr::vector<ColumnChunk> &chunks, size_t rows, const std::pmr::vector<uint32_t> &selection,
                const std::pmr::vector<uint64_t> &ordinals) {
              if (cancelled.load(std::memory_order_acquire)) return false;
              if (inject_retry) retry.store(true, std::memory_order_relaxed);
              if (retry.load(std::memory_order_relaxed)) return true;
              for (size_t a = 0; a < expressions.size(); ++a)
                if (count_columns[a] == SIZE_MAX &&
                    !expressions[a].Evaluate(chunks, selection.empty() ? rows : selection.size(), &selection)) {
                  retry.store(true, std::memory_order_relaxed);
                  return true;
                }
              const size_t selected = selection.empty() ? rows : selection.size();
              for (size_t pos = 0; pos < selected; ++pos) {
                const size_t row = selection.empty() ? pos : selection[pos];
                key.clear();
                for (size_t k = 0; k < group_columns.size(); ++k) {
                  const auto &chunk = chunks[group_columns[k]];
                  const bool null = chunk.nullable_fast(row);
                  key.push_back(null ? 1 : 0);
                  if (null) continue;
                  if (ranks[k]) {
                    uint32_t code;
                    std::memcpy(&code, chunk.data_fast(row), sizeof(code));
                    if (code >= ranks[k]->ranks.size() || ranks[k]->ranks[code] == UINT32_MAX) {
                      retry.store(true, std::memory_order_relaxed);
                      return true;
                    }
                    const uint32_t rank = ranks[k]->ranks[code];
                    key.append(reinterpret_cast<const char *>(&rank), sizeof(rank));
                  } else
                    key.append(reinterpret_cast<const char *>(chunk.data_fast(row)), chunk.width());
                }
                auto it = groups->find(key);
                if (it == groups->end()) {
                  // Construct everything before publishing the entry. An allocation
                  // refusal cannot partly apply this row and hence permits a spill/retry.
                  const auto insert = [&]() {
                    return ShannonBase::Utils::TryAllocation([&] {
                      PartialGroup group(&groups_memory);
                      group.ordinal = ordinals[row];
                      group.row.reserve(row_bytes);
                      group.values.resize(expressions.size());
                      for (size_t col = 0; col < fields.size(); ++col) {
                        const auto &chunk = chunks[col];
                        const bool null = chunk.nullable_fast(row);
                        group.row.push_back(null);
                        if (null)
                          group.row.insert(group.row.end(), chunk.width(), 0);
                        else
                          group.row.insert(group.row.end(), chunk.data_fast(row), chunk.data_fast(row) + chunk.width());
                      }
                      it = groups->emplace(std::pmr::string(key, &groups_memory), std::move(group)).first;
                    });
                  };
                  if (!insert()) {
                    // A pool exhaustion is fatal; a budget refusal first publishes
                    // what this worker already has, then retries once on empty state.
                    if (groups->empty() || groups_memory.last_failure() == ResMgmt::AllocationFailure::kPoolExhausted)
                      return true;
                    if (flush()) {
                      io_error = true;
                      return true;
                    }
                    ++local_spills;
                    if (!insert()) return true;
                  }
                }
                auto &group = it->second;
                if (ordinals[row] < group.ordinal) {
                  group.ordinal = ordinals[row];
                  size_t offset = 0;
                  for (size_t col = 0; col < fields.size(); ++col) {
                    const auto &chunk = chunks[col];
                    const bool null = chunk.nullable_fast(row);
                    group.row[offset++] = null;
                    if (!null) std::memcpy(group.row.data() + offset, chunk.data_fast(row), chunk.width());
                    offset += chunk.width();
                  }
                }
                for (size_t a = 0; a < expressions.size(); ++a) {
                  bool null;
                  int128_t number;
                  unsigned scale;
                  if (count_columns[a] != SIZE_MAX)
                    null = chunks[count_columns[a]].nullable_fast(row);
                  else if (!expressions[a].Result(pos, &number, &null, &scale)) {
                    retry.store(true, std::memory_order_relaxed);
                    return true;
                  }
                  if (null) continue;
                  ++group.values[a].count;
                  if (m_vectorizer.aggregate_infos[a].type != Item_sum::COUNT_FUNC &&
                      group.values[a].sum.AddScaled(number, scale)) {
                    retry.store(true, std::memory_order_relaxed);
                    return true;
                  }
                }
              }
              input_rows.fetch_add(selected, std::memory_order_relaxed);
              return false;
            });
        if (cancelled.load(std::memory_order_acquire)) return nullptr;
        if (source->needs_serial_retry()) retry.store(true);
        if (retry.load(std::memory_order_relaxed)) return nullptr;
        if (scan_error || io_error || flush()) return "Rapid parallel scan or partial spill failed";
        return nullptr;
      });
  if (run == Morsel::ParallelRunResult::ERROR) return 1;
  if (run == Morsel::ParallelRunResult::RETRY || retry.load() || input_rows.load() == 0) {
    RAPID_COUNT(query_parallel_fallbacks_total, 1);
    return SHANNON_EOF;
  }
  m_parallel_output = true;
  if (tiny_budget) {
    m_hash_memory_limit = std::min<size_t>(m_hash_memory_limit, 64 * SHANNON_KB);
    m_hash_arena->memory.set_limit_bytes(m_hash_memory_limit);
  }
  RAPID_COUNT(query_parallel_rows_total, input_rows.load());
  RAPID_COUNT(query_parallel_spills_total, local_spills.load());
  // All worker arenas have been destroyed before the coordinator reuses their
  // grant. Convert one partial at a time into the existing canonical spill form.
  const size_t packed_capacity = ComputeRowSizeUpperBound(m_tables);
  std::pmr::vector<ColumnChunk> row_chunks(&m_aux_memory);
  std::pmr::vector<uchar> row(&m_aux_memory);
  if (!ShannonBase::Utils::Reserve(row_chunks, fields.size()) || !ShannonBase::Utils::TryAllocation([&] {
        for (auto *field : fields) row_chunks.emplace_back(field, 1, &m_aux_memory);
        row.resize(row_bytes);
      }))
    return allocation_error();
  if (!PrepareBudgetedString(&m_hash_representative_scratch, &m_hash_representative_storage, packed_capacity)) return 1;
  for (auto &file : files) {
    if (file->RewindForRead()) return ReportHashSpillError("could not rewind parallel partials");
    for (uint64_t record = 0; record < file->records; ++record) {
      if (thd()->killed) {
        thd()->send_kill_message();
        return 1;
      }
      ResMgmt::SpillIoScope io(thd(), file->file);
      if (!io) return 1;
      SpillGroupState state(&m_aux_memory);
      const auto read = [&](void *p, size_t n) { return std::fread(p, 1, n, file->file) != n; };
      if (read(&state.first_ordinal, sizeof(state.first_ordinal)) || read(row.data(), row.size())) return 1;
      size_t offset = 0;
      for (size_t i = 0; i < fields.size(); ++i) {
        auto &chunk = row_chunks[i];
        chunk.clear();
        const bool null = row[offset++];
        if (!chunk.add(row.data() + offset, chunk.width(), null) || RestoreFieldFromChunk(fields[i], chunk, 0))
          return 1;
        offset += chunk.width();
      }
      if (BuildHashGroupKey(&state.key) || StoreFromTableBuffers(m_tables, &m_hash_representative_scratch)) return 1;
      if (!ShannonBase::Utils::TryAllocation([&] {
            state.representative_row.assign(
                m_hash_representative_scratch.ptr(),
                m_hash_representative_scratch.ptr() + m_hash_representative_scratch.length());
          }))
        return allocation_error();
      for (const auto &info : m_vectorizer.aggregate_infos) {
        if (!ShannonBase::Utils::TryAllocation([&] { state.aggregates.emplace_back(&m_aux_memory); }))
          return allocation_error();
        auto &value = state.aggregates.back();
        if (read(&value.count, sizeof(value.count)) || TransferDecimal(&value.decimal_sum, false, read)) return 1;
        value.has_value = value.count != 0;
        value.decimal_value = info.type != Item_sum::COUNT_FUNC;
      }
      for (ORDER *order = m_hash_output_order; order; order = order->next) {
        Field *field = down_cast<Item_field *>((*order->item)->real_item())->field;
        if (!ShannonBase::Utils::TryAllocation([&] { state.order_values.emplace_back(&m_aux_memory); }))
          return allocation_error();
        auto &value = state.order_values.back();
        value.is_null = field->is_null();
        if (!value.is_null && !ShannonBase::Utils::TryAllocation([&] {
              value.data.assign(field->field_ptr(), field->field_ptr() + field->pack_length());
            }))
          return allocation_error();
      }
      if (!m_hash_spilled) {
        const int result = LoadHashSpillState(state);
        if (result == kFatalError) return kFatalError;
        if (result == kHashNeedSpill && BeginHashSpill(packed_capacity, false)) return kFatalError;
      }
      if (m_hash_spilled) {
        const size_t partition = HashSpillPartitionForKey(state.key, 0);
        if (!m_hash_spill_partitions[partition]) m_hash_spill_partitions[partition] = CreateHashSpillFile();
        if (!m_hash_spill_partitions[partition] || WriteHashSpillState(m_hash_spill_partitions[partition].get(), state))
          return kFatalError;
      }
    }
  }
  m_stats.rows_in += input_rows.load();
  m_stats.hash_spill_partitions += local_spills.load();
  const int result = m_hash_spilled ? FinalizeHashSpill() : 0;
  if (!result) source->CommitStats();
  return result;
}
}  // namespace Executor
}  // namespace ShannonBase
