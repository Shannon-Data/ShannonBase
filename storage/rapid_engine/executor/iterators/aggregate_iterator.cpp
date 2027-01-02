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

#include <xxhash.h>
#include <algorithm>
#include <bit>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <list>
#include <new>

#include "include/my_base.h"
#include "scope_guard.h"
#include "sql/cmp_varlen_keys.h"
#include "sql/dd/cache/dictionary_client.h"
#include "sql/debug_sync.h"
#include "sql/item_cmpfunc.h"
#include "sql/item_timefunc.h"
#include "sql/opt_trace.h"
#include "sql/sql_class.h"
#include "sql/sql_executor.h"
#include "sql/sql_optimizer.h"
#include "sql/sql_tmp_table.h"  // create_ondisk_from_heap, instantiate_tmp_table
#include "sql/table.h"          // empty_record
#include "storage/innobase/include/dict0dd.h"
#include "storage/innobase/include/ut0ut.h"
#include "storage/rapid_engine/cost/planning_statistics.h"
#include "storage/rapid_engine/dpu/operator.h"
#include "storage/rapid_engine/executor/iterators/filter_iterator.h"
#include "storage/rapid_engine/executor/iterators/materialize_iterator.h"
#include "storage/rapid_engine/executor/iterators/record_iterator.h"
#include "storage/rapid_engine/executor/iterators/table_scan_iterator.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/optimizer/optimizer.h"
#include "storage/rapid_engine/resource_management/io_scheduler.h"
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
namespace {
// Sample size and hit rate that retire the dictionary-code group cache.
constexpr size_t kDictionaryCacheHitDenominator{16};
// Unresolved entry of AggregateInfo::batch_chunk_idx.
constexpr size_t kInvalidChunkIndex = static_cast<size_t>(-1);
// Rough bytes per dictionary code index entry, used to bound the cache.
constexpr size_t kCodeIndexBytesPerEntry{512};

my_decimal DecimalFromScaledInt128(int128_t value, unsigned scale);

// Types that need Field::make_sort_key() to become collation-comparable bytes.
inline bool IsHashGroupSortKeyType(enum_field_types type) {
  return Utils::Util::is_string(type) || Utils::Util::is_datetime(type);
}

// Upper bound on the bytes Field::make_sort_key() writes for `field`.
inline size_t HashGroupSortKeyLength(const Field *field) {
  const CHARSET_INFO *cs = field->charset();
  if (cs != nullptr && field->result_type() == STRING_RESULT) return cs->coll->strnxfrmlen(cs, field->field_length);

  return field->pack_length();
}

// Types whose packed image already is a canonical equality key.
inline bool IsRawBytesGroupKeyType(enum_field_types type) {
  return type == MYSQL_TYPE_NEWDECIMAL || Utils::Util::is_datetime(type);
}

// Types the batch path can encode straight from the chunk.
inline bool IsBatchGroupKeyFieldType(enum_field_types type) {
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
  if (value == 0.0) value = 0.0;  // -0.0 and 0.0 must encode identically.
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

// Encodes one field value; the layout must match the batch encoder byte for byte.
bool AppendGroupKeyValue(std::pmr::string *key, Field *field) {
  const enum_field_types type = field->type();
  if (IsRawBytesGroupKeyType(type)) {
    if (type == MYSQL_TYPE_NEWDECIMAL && Utils::Decimal::WidthForField(field) != 0) {
      uchar slot[16];
      if (!Utils::Decimal::EncodeFieldImageToSlot(field, field->data_ptr(), field->pack_length(), slot)) return true;

      AppendGroupKeyRawBytes(key, type, slot, Utils::Decimal::WidthForField(field));
      return false;
    }

    AppendGroupKeyRawBytes(key, type, field->data_ptr(), field->pack_length());
    return false;
  }

  AppendGroupKeyTypeTag(key, type);
  if (Utils::Util::is_integer(type)) {
    AppendGroupKeyInt(key, field->val_int());
    return false;
  }
  // Only FLOAT/DOUBLE reach here: DECIMAL is already handled as raw bytes above.
  if (Utils::Util::is_binary_float(type)) {
    AppendGroupKeyDouble(key, field->val_real());
    return false;
  }

  return AppendGroupKeySortKey(key, field);
}
}  // namespace

bool IsHashGroupKeyFieldType(enum_field_types type) {
  if (Utils::Util::is_integer(type) || type == MYSQL_TYPE_NEWDECIMAL) return true;

  return IsHashGroupSortKeyType(type);
}

bool VectorizedAggregateIterator::HashSpillFile::RewindForRead() {
  if (!file.valid()) return true;
  // reinit_io_cache() is the required write-to-read synchronization point.
  return file.rewind();
}

size_t VectorizedAggregateIterator::HashGroupFixedBytes(size_t aggregate_count) {
  // At most three flat index slots per group after a doubling at 75% load.
  return sizeof(GroupState) + aggregate_count * sizeof(HashAggregateState) + 3 * sizeof(uint64_t);
}

void *VectorizedAggregateIterator::ParallelOutput::SharedGrowthMemory::try_allocate(
    size_t bytes, size_t alignment, ResMgmt::AllocationFailure *failure) noexcept {
  std::lock_guard lock(mutex);
  void *pointer = budget.try_allocate(bytes, alignment);

  if (failure != nullptr) *failure = pointer != nullptr ? ResMgmt::AllocationFailure::kNone : budget.last_failure();
  return pointer;
}

void VectorizedAggregateIterator::ParallelOutput::SharedGrowthMemory::deallocate(void *pointer, size_t bytes,
                                                                                 size_t alignment) noexcept {
  std::lock_guard lock(mutex);
  budget.deallocate(pointer, bytes, alignment);
}

void *VectorizedAggregateIterator::ParallelOutput::WorkerMemory::do_allocate(size_t bytes, size_t alignment) {
  ResMgmt::AllocationFailure failure{ResMgmt::AllocationFailure::kNone};
  void *pointer = m_shared->try_allocate(bytes, alignment, &failure);
  m_last_failure = pointer != nullptr ? ResMgmt::AllocationFailure::kNone : failure;

  if (pointer == nullptr) throw std::bad_alloc();
  m_used += bytes;
  return pointer;
}

void VectorizedAggregateIterator::ParallelOutput::WorkerMemory::do_deallocate(void *pointer, size_t bytes,
                                                                              size_t alignment) {
  m_shared->deallocate(pointer, bytes, alignment);
  ut_a(bytes <= m_used);
  // Clamp in release too: an accounting drift must not wrap m_used to
  // ~SIZE_MAX and turn a bookkeeping slip into a permanent spill.
  m_used -= std::min(bytes, m_used);
}

bool VectorizedAggregateIterator::ParallelOutput::WorkerMemory::do_is_equal(
    const std::pmr::memory_resource &other) const noexcept {
  return this == &other;
}

int VectorizedAggregateIterator::TryOrderedGroups() {
  const auto refuse = [&](const char *reason) -> int {
    if (thd()->opt_trace.is_started()) {
      Opt_trace_object wrapper(&thd()->opt_trace);
      Opt_trace_object trace(&thd()->opt_trace, "rapid_ordered_groups_refused");
      trace.add_alnum("reason", reason);
    }
    return -1;
  };

  if (m_rollup || !m_batch_source || !m_batch_source->ParallelSource() || !m_vectorization_enabled ||
      !m_join->sum_funcs || !m_join->sum_funcs[0] || m_join->sum_funcs[1] ||
      m_join->sum_funcs[0]->sum_func() != Item_sum::SUM_FUNC || m_join->group_fields.elements != 1)
    return refuse("unsupported_shape");
  if (Parallel::MaxThreads(thd()) < 2) return refuse("insufficient_workers");

  const auto isolation = ResMgmt::work_governor().mode();
  if (!Parallel::WorkersAllowed(isolation)) return refuse("workers_disallowed");

  if (!m_vectorizer.analysis_complete) {
    m_vectorizer.can_vectorize_curr_grp = AnalyzeAggregatesForVectorization();
    m_vectorizer.analysis_complete = true;
    if (thd()->is_error()) return 1;
  }

  if (!m_vectorizer.can_vectorize_curr_grp || m_vectorizer.aggregate_infos.size() != 1)
    return refuse("unsupported_aggregate");

  const auto &info = m_vectorizer.aggregate_infos.front();
  Field *value = info.source_field;
  if (!info.vectorizable || info.value_expr || info.item != m_join->sum_funcs[0] || !value ||
      value->type() != MYSQL_TYPE_NEWDECIMAL || value->is_nullable() || info.decimal_width == 0 ||
      value->pack_length() > sizeof(OrderedGroups::Partial::first) || value->table->file->inited != handler::INDEX)
    return refuse("unsupported_field");

  if (!m_batch_chunks_initialized && SetupBatchChunks()) return 1;

  if (!CanUseBatchGrouping() || !m_group_key_fields_resolved || m_group_key_fields.size() != 1 ||
      m_field_to_batch_chunk_idx.size() != 2 || m_group_key_fields.front().encoding != GroupKeyField::Encoding::kInt32)
    return refuse("unsupported_grouping");

  Field *key = m_group_key_fields.front().field;
  if (key->is_nullable() || key->table != value->table || key->table->is_nullable()) return refuse("nullable_key");

  std::pmr::vector<Field *> fields(&m_aux_memory);
  std::unique_ptr<Parallel::ParallelSource> source;
  if (!Utils::Allocation([&] {
        fields = {key, value};
        source = m_batch_source->CreateParallelSource(&m_aux_memory, fields);
      }))
    return refuse("source_allocation");

  if (thd()->is_error()) return 1;
  auto *index = dynamic_cast<Parallel::IndexScanSource *>(source.get());
  if (!index) return refuse("not_index_scan");

  // A clustered load often already has the grouping order. Scan independent
  // column ranges instead of serializing workers on a shared ART cursor.
  // Only key and SUM outputs are independent of tie order within a group.
  TABLE *table = key->table;
  const uint pk = table->s->primary_key;
  bool physical_scan = pk < table->s->keys && table->file->get_index() == pk && !key->is_unsigned() &&
                       table->key_info[pk].key_part[0].field == key &&
                       !(table->key_info[pk].key_part[0].key_part_flag & HA_REVERSE_SORT);
  if (physical_scan) {
    for (Item *item : *m_join->get_current_fields()) {
      Item *real = item->real_item();
      if (real != info.item && (real->type() != Item::FIELD_ITEM || down_cast<Item_field *>(real)->field != key)) {
        physical_scan = false;
        break;
      }
    }
  }
  if (physical_scan && !Utils::Allocation([&] { source = std::move(*index).TakeTableScan(&m_aux_memory); }))
    return refuse("table_scan_allocation");

  size_t workers = Parallel::WorkersForSource(
      *source, std::min<size_t>(Parallel::MaxThreads(thd()), ResMgmt::work_governor().parallel_limit()));
  const size_t scratch = source->LocalStateBytes() + 128 * SHANNON_KB;

  if (workers < 2) return refuse("insufficient_workers");
  auto admission = ResMgmt::work_governor().try_acquire_parallel_workers(workers, 2);
  if (!admission) return refuse("worker_admission");
  workers = admission.size();
  // Bound the request by the actual index cardinality. Allow a partially
  // filled block per batch and keep the scan scratch separate from output.
  const size_t rows = source->MaxOrdinal() + 1;
  const size_t groups =
      m_expected_hash_groups > 0 && m_expected_hash_groups < rows ? static_cast<size_t>(m_expected_hash_groups) : rows;
  // With a clustered physical scan each worker keeps one block open across  batches, so resident blocks track the
  // distinct group count instead of one block per batch. Keep 1/8 headroom for statistics that underestimate the group
  // count, and one block per worker for per-range rounding. Other index  orders may start a new block per batch.
  size_t estimated{0};
  if (physical_scan) {
    const size_t estimated_groups = groups + groups / 8;
    const size_t estimated_blocks =
        (estimated_groups + OrderedGroups::kGroupsPerBlock - 1) / OrderedGroups::kGroupsPerBlock + workers;
    estimated = estimated_blocks * sizeof(OrderedGroups::Block);
  } else {
    const size_t batches = (rows + Parallel::ParallelSource::kBatchRows - 1) / Parallel::ParallelSource::kBatchRows;
    estimated = groups * sizeof(OrderedGroups::Partial) + batches * sizeof(OrderedGroups::Block);
  }

  const size_t needed = estimated + workers * (scratch + sizeof(OrderedGroups::BlockPage));
  if (m_hash_memory_limit < needed) {
    Utils::Allocation([&] {
      ResMgmt::grow_query_memory(m_memory_reservation, ResMgmt::QueryMemoryOperator::kHashAggregate,
                                 needed + m_aux_memory.limit(), this);
    });
    m_hash_memory_limit = m_memory_reservation.bytes() - m_aux_memory.limit();
  }

  if (m_hash_memory_limit < needed || m_hash_memory_limit / workers <= scratch) {
    if (thd()->opt_trace.is_started()) {
      Opt_trace_object wrapper(&thd()->opt_trace);
      Opt_trace_object trace(&thd()->opt_trace, "rapid_ordered_groups_refused");
      trace.add_alnum("reason", "memory_budget")
          .add("needed_bytes", static_cast<ulonglong>(needed))
          .add("granted_bytes", static_cast<ulonglong>(m_hash_memory_limit))
          .add("workers", static_cast<ulonglong>(workers));
    }
    return -1;
  }

  std::unique_ptr<OrderedGroups> output;
  std::pmr::vector<OrderedGroups::Stream *> streams(&m_aux_memory);
  if (!Utils::Allocation([&] {
        output = std::make_unique<OrderedGroups>(&m_aux_memory);
        auto shared = std::make_shared<ParallelOutput::SharedGrowthMemory>(m_hash_memory_limit - workers * scratch);
        for (size_t i = 0; i < workers; ++i) streams.push_back(&output->streams.emplace_back(shared));
      }))
    return refuse("output_allocation");

  std::atomic<bool> retry{false};
  const auto run = Parallel::WorkerScheduler::ScheduleParallel(
      thd(), admission, [&](size_t index, THD *worker, const std::atomic<bool> &cancelled) -> const char * {
        ResMgmt::BoundedMemoryResource memory(scratch);
        auto &stream = *streams[index];
        // A clustered physical scan splits disjoint ordered row ranges among workers, so one block can stay open across
        // consecutive batches.
        OrderedGroups::Block *carried_block{nullptr};
        const auto result = source->Execute(worker, &memory, cancelled, [&](const DataChunk &batch) {
          if (retry.load(std::memory_order_relaxed)) return false;

          const auto &keys = batch.columns[0];
          const auto &values = batch.columns[1];
          if (!batch.selection.empty() || batch.ordinals.size() != batch.rows || keys.width() != sizeof(int32_t) ||
              values.width() != info.decimal_width) {
            retry.store(true);
            return false;
          }

          OrderedGroups::Block *block = physical_scan ? carried_block : nullptr;
          for (size_t row = 0; row < batch.rows; ++row) {
            int32_t group;
            int64_t amount;
            if (keys.nullable_fast(row) || values.nullable_fast(row) ||
                !Utils::Decimal::Load64(values.data_fast(row), info.decimal_width, &amount)) {
              retry.store(true);
              return false;
            }

            std::memcpy(&group, keys.data_fast(row), sizeof(group));
            if (!block || block->groups[block->size - 1].key != group) {
              if (!block || block->size == std::size(block->groups)) {
                if (!Utils::Allocation([&] { block = stream.AppendBlock(batch.ordinals[row]); })) {
                  retry.store(true);
                  return false;
                }
              }
              auto &partial = block->groups[block->size++];
              partial.key = group;
              partial.total = 0;
              std::memcpy(partial.first, values.data_fast(row), values.width());
            }
            block->groups[block->size - 1].total += amount;
          }
          if (physical_scan) carried_block = block;
          stream.rows += batch.rows;
          return false;
        });

        if (result == Parallel::ParallelResult::kSerialRetry) retry.store(true);

        return result == Parallel::ParallelResult::kError ? "Rapid ordered group scan failed" : nullptr;
      });

  admission.reset();
  if (run == Parallel::ScheduleResult::kError) return 1;

  if (run != Parallel::ScheduleResult::kSuccess || retry.load()) {
    RAPID_COUNT(query_parallel_fallbacks_total, 1);
    return refuse("worker_retry");
  }

  size_t blocks{0};
  for (const auto *stream : streams) {
    if (!stream->pages.empty())
      blocks += (stream->pages.size() - 1) * OrderedGroups::BlockPage::kBlocks + stream->pages.back().used;
  }

  if (!Utils::Reserve(output->order, blocks)) return refuse("order_allocation");

  for (auto *stream : streams) {
    m_stats.rows_in += stream->rows;
    for (auto &page : stream->pages) {
      for (size_t i = 0; i < page.used; ++i) {
        auto &block = page.blocks[i];
        if (physical_scan) {
          const auto less = [](const auto &a, const auto &b) { return a.key < b.key; };
          auto *end = block.groups + block.size;
          if (!std::is_sorted(block.groups, end, less)) std::sort(block.groups, end, less);
        }
        output->order.push_back(&block);
      }
    }
  }
  // Consume blocks from the back. Parallel loads can publish ranges out of
  // order. Disjoint ranges need just a block sort. Overlapping ranges (e.g.
  // late inserts) use the same pointer array as a bounded merge heap.
  auto &order = output->order;
  if (physical_scan) {
    std::sort(order.begin(), order.end(), OrderedGroups::Later);
    for (size_t i = 1; i < order.size(); ++i) {
      if (order[i]->groups[order[i]->size - 1].key > order[i - 1]->current().key) {
        output->merge = true;
        std::make_heap(order.begin(), order.end(), OrderedGroups::Later);
        std::pop_heap(order.begin(), order.end(), OrderedGroups::Later);
        break;
      }
    }
  } else {
    std::sort(order.begin(), order.end(), [](const auto *a, const auto *b) { return a->ordinal > b->ordinal; });
  }
  source->CommitStats();

  RAPID_COUNT(query_parallel_tasks_total, source->MaxThreads());

  Opt_trace_object wrapper(&thd()->opt_trace);
  Opt_trace_object trace(&thd()->opt_trace, "rapid_ordered_groups");
  trace.add("workers", static_cast<ulonglong>(workers)).add("rows", static_cast<ulonglong>(m_stats.rows_in));
  trace.add("workspace_bytes", static_cast<ulonglong>(needed));
  // For SUM(non-null DECIMAL) > integer, the comparison is exact in the
  // accumulator's units. The packed layout limits scale to 18, so scaling
  // even an unsigned 64-bit literal fits in a signed 128-bit accumulator.
  if (m_having) {
    Item *rhs = down_cast<Item_func_gt *>(m_having)->arguments()[1];
    const longlong literal = rhs->val_int();
    int128_t bound = rhs->unsigned_flag ? static_cast<int128_t>(static_cast<ulonglong>(literal)) : literal;
    for (unsigned i = 0; i < value->decimals(); ++i) bound *= 10;
    output->exclusive_lower_bound = bound;
  }
  trace.add("scaled_sum_filter", output->exclusive_lower_bound.has_value())
      .add("physical_scan", physical_scan)
      .add("merge_ranges", output->merge);
  m_ordered_groups = std::move(output);
  return 0;
}

void VectorizedAggregateIterator::OrderedGroups::Advance() {
  // The smallest block is outside the heap at the back. Drain its sorted
  // prefix without touching the heap until another block has a smaller key.
  Block *block = order.back();
  if (++block->offset == block->size) {
    order.pop_back();
  } else {
    if (!merge || !Later(block, order.front())) return;
    std::push_heap(order.begin(), order.end(), Later);
  }
  if (merge && !order.empty()) std::pop_heap(order.begin(), order.end(), Later);
}

int VectorizedAggregateIterator::ReadOrderedGroup() {
  const auto &info = m_vectorizer.aggregate_infos.front();
  Field *key = m_group_key_fields.front().field;
  Field *value = info.source_field;
  auto &output = *m_ordered_groups;
  int128_t total;
  for (;;) {
    if (thd()->killed) {
      thd()->send_kill_message();
      return 1;
    }
    if (output.order.empty()) return SHANNON_EOF;

    const auto &first = output.order.back()->current();
    total = 0;
    // An index group may cross several workers' blocks. Only the complete
    // sum can reject a group, before restoring fields or creating my_decimal.
    while (!output.order.empty()) {
      const auto &partial = output.order.back()->current();
      if (partial.key != first.key) break;
      total += partial.total;
      output.Advance();
    }
    if (output.exclusive_lower_bound && total <= *output.exclusive_lower_bound) continue;

    std::memcpy(key->field_ptr(), &first.key, sizeof(first.key));
    if (!Utils::Decimal::StoreSlotToField(value, first.first, info.decimal_width)) return kFatalError;
    break;
  }

  SetRollupLevel(m_join->send_group_parts);
  info.item->aggregator_clear();
  if (m_vectorizer.Sum(down_cast<Item_sum_sum *>(info.item), value, DecimalFromScaledInt128(total, value->decimals())))
    return kFatalError;

  if (m_output_slice != -1) m_join->set_ref_item_slice(m_output_slice);

  ++m_stats.rows_out;
  return SHANNON_SUCCESS;
}

VectorizedAggregateIterator::VectorizedAggregateIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source,
                                                         JOIN *join, pack_rows::TableCollection tables, bool rollup,
                                                         AggregateStrategy strategy, ORDER *hash_output_order,
                                                         double expected_rows, size_t hash_memory_limit,
                                                         RuntimeJoinKeySet *key_set, Field *key_set_field, Item *having,
                                                         size_t scalar_cache_rows, RowIterator *distinct_input)
    : RowIterator(thd),
      m_memory_reservation(ResMgmt::reserve_query_memory(thd, ResMgmt::QueryMemoryOperator::kHashAggregate,
                                                         std::max<size_t>(hash_memory_limit, 4 * SHANNON_MB))),
      m_aux_memory(m_memory_reservation.bytes() / 4),
      m_source(std::move(source)),
      m_join(join),
      m_rollup(rollup),
      m_tables(std::move(tables)),
      m_strategy(strategy),
      m_hash_output_order(hash_output_order),
      m_scalar_cache_rows(scalar_cache_rows),
      m_distinct_input(distinct_input),
      m_state(READING_FIRST_ROW),
      m_seen_eof(false),
      m_save_nullinfo(0),
      m_last_unchanged_grp_item_idx(0),
      m_current_rollup_pos(-1),
      m_output_slice(-1),
      m_having(having) {
  m_join_key_set = key_set;
  m_join_key_set_field = key_set_field;
  const bool pinned = DBUG_EVALUATE_IF("rapid_hash_aggregate_tiny_budget", true, false);
  // A runtime filter is not populated yet. Delay growth until its actual
  // coverage can be used to size the parallel partitions.
  if (m_strategy == AggregateStrategy::HASH && !key_set && expected_rows > 0 && !pinned) {
    // Every group retains its representative row image, so high-NDV GROUP BYs
    // outgrow a half-split grant before the first batch-boundary growth runs.
    // Raise the grant up front only when the predicted groups do not fit three
    // quarters of the calibrated floor; small aggregates keep on-demand growth.
    size_t aggregate_count{0};
    if (m_join != nullptr && m_join->sum_funcs != nullptr) {
      for (Item_sum **sum = m_join->sum_funcs; *sum != nullptr; ++sum) ++aggregate_count;
    }

    const double per_group = static_cast<double>(HashGroupFixedBytes(aggregate_count)) + 64.0;
    if (hash_memory_limit <= SIZE_MAX / 2 &&
        expected_rows * per_group > static_cast<double>(HashArenaBudget(hash_memory_limit))) {
      // The reservation retains any partial grant if the governor runs out of metadata memory.
      Utils::Allocation([&] {
        ResMgmt::grow_query_memory(m_memory_reservation, ResMgmt::QueryMemoryOperator::kHashAggregate,
                                   hash_memory_limit * 2, this);
      });
    }
  }

  m_hash_memory_limit = HashArenaBudget(m_memory_reservation.bytes());
  if (pinned) m_hash_memory_limit = std::min(hash_memory_limit, m_hash_memory_limit);

  m_aux_memory.set_limit(m_memory_reservation.bytes() - m_hash_memory_limit);
  m_expected_hash_groups = expected_rows;

  // Batch size reflects the input flow, not the estimated group count: a
  // low-cardinality GROUP BY still scans millions of input rows.
  m_vectorizer.opt_batch_size = std::min<size_t>(2048, m_max_batch_size);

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

bool VectorizedAggregateIterator::GrowHashBudget(bool force) {
  if (m_hash_spilled || m_hash_growth_exhausted || m_evict_requested || m_hash_arena == nullptr ||
      m_hash_memory_limit == 0)
    return false;

  const size_t used = m_hash_arena->memory.used_bytes();
  // Grow at half, not three quarters: one insertion allocates several buffers at once.
  if (!force && used < m_hash_memory_limit / 2) return false;

  const size_t current = m_memory_reservation.bytes();
  if (current == 0) {
    m_hash_growth_exhausted = true;
    return false;
  }

  const size_t want = current > SIZE_MAX / 2 ? current : current * 2;
  size_t granted = current;
  // The governor may allocate STL metadata while collecting eviction victims.
  // Preserve any partial grant obtained before that metadata allocation failed.
  if (!ShannonBase::Utils::Allocation([&] {
        granted =
            ResMgmt::grow_query_memory(m_memory_reservation, ResMgmt::QueryMemoryOperator::kHashAggregate, want, this);
      })) {
    granted = m_memory_reservation.bytes();
  }

  if (granted <= current) {
    m_hash_growth_exhausted = true;
    return false;
  }
  // The grant is split three quarters to the hash arena and one quarter to
  // auxiliary buffers (row images, spill state); keep that split as it grows.
  m_hash_memory_limit = HashArenaBudget(granted);
  m_aux_memory.set_limit(std::max<size_t>(granted / 4, m_aux_memory.used()));
  if (m_hash_arena != nullptr) m_hash_arena->memory.set_limit_bytes(m_hash_memory_limit);

  m_stats.hash_memory_limit_bytes = m_hash_memory_limit;
  return true;
}

size_t VectorizedAggregateIterator::Evict(size_t target) {
  if (m_resident_partitions) return 0;
  // Groups are live from the first update until the merge pass finishes, and
  // Flushing is only safe in the input loop. Record the requested reduction;
  // the next row/batch boundary spills existing states and returns the grant.
  if (m_strategy != AggregateStrategy::HASH) return SHANNON_SUCCESS;

  // Reserving at the per-operator floor leaves nothing to give back: a later
  // spill would rewrite every input row while ReclaimHashBudget() releases
  // zero bytes. Do not arm the aggregate for speculative eviction in that case.
  const size_t current = m_memory_reservation.bytes();
  if (current <= ResMgmt::system_memory_limits().operation) return SHANNON_SUCCESS;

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
  const size_t spill_headroom = m_hash_spilled ? kHashSpillFanout * (IO_SIZE + SHANNON_KB) : 0;
  const size_t keep_aux = aux + slack + spill_headroom;
  const size_t minimum = live > (SIZE_MAX / 2 - slack) ? current : (live + slack) * 2;
  const size_t retained =
      std::min(current, std::max({ResMgmt::system_memory_limits().operation, minimum, keep_aux, 2 * slack}));
  const size_t released = std::min(m_evict_target, current - retained);

  if (released != 0) {
    const size_t next = current - released;
    const size_t hash_ceiling = next > keep_aux ? next - keep_aux : 0;
    m_hash_memory_limit = std::min({m_hash_memory_limit, HashArenaBudget(next), hash_ceiling});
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

  std::unique_ptr<HashArena> arena;
  if (!Utils::Allocation([&] { arena = std::make_unique<HashArena>(m_hash_memory_limit, std::move(charge)); }))
    return nullptr;

  return arena;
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

void VectorizedAggregateIterator::ResetExecutionState() {
  m_parallel_output = false;
  m_resident_partitions.reset();
  m_ordered_groups.reset();
  m_buffered_input.reset();
  m_buffered_rows = m_buffered_pos = 0;
  m_buffered_eof = false;
  m_parallel_attempted = false;
  m_evict_requested = false;
  m_evict_target = 0;
  m_hash_growth_exhausted = false;
  m_scaled_aggregate = true;

  // Publishes the previous execution's counters, even if it stopped early.
  m_hash_stats_guard.reset();

  m_current_rollup_pos = -1;
  SetRollupLevel(INT_MAX);

  // A re-executed correlated subquery may still hold the next group's row image.
  if (!m_first_row_next_grp.is_empty()) {
    LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_next_grp.ptr()));
    m_first_row_next_grp.length(0);
  }

  m_seen_eof = false;
  m_save_nullinfo = 0;
  m_last_unchanged_grp_item_idx = 0;
  m_state = READING_FIRST_ROW;

  m_vectorizer.reset();
  m_vectorizer.analysis_complete = false;
  m_batch_chunks_initialized = false;
  m_expression_chunk_scratch.clear();
  m_source_batch_columns = 0;
  m_streaming_batch_pos = 0;
  m_streaming_batch_rows = 0;
  m_streaming_batch_eof = false;
  m_streaming_group_chunks.clear();
  m_field_to_batch_chunk_idx.clear();
  m_batch_dictionaries.clear();
  m_group_key_fields.clear();
  m_group_key_fields_resolved = false;
  m_hash_output_fields.clear();

  m_hash_groups_built = false;
  m_dict_code_cache_disabled = false;
  m_hash_group_output_idx = 0;
  m_hash_spilled = false;
  m_hash_spill_output_read = 0;

  for (auto &partition : m_hash_spill_partitions) partition.reset();
  m_hash_spill_output.reset();

  // Dropping the arena releases every retained key/group/index allocation.
  m_hash_arena.reset();
  m_hash_key_scratch.clear();
}

void VectorizedAggregateIterator::DetectBatchSource() {
  m_batch_source = dynamic_cast<BatchReadable *>(m_source.get());
  if (m_batch_source == nullptr) m_batch_source = dynamic_cast<BatchReadable *>(m_source->real_iterator());

  // Implementing BatchReadable does not mean this execution can serve a batch.
  if (m_batch_source != nullptr && !m_batch_source->SupportsBatchRead()) m_batch_source = nullptr;

  m_source_supports_batch = (m_batch_source != nullptr);
}

bool VectorizedAggregateIterator::InitHashStrategy() {
  if (m_join->group_fields.is_empty() || m_rollup) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash aggregate received an incompatible physical input plan");
    return true;
  }

  // HASH is the algorithm; batching is only a transport capability of the child.
  m_hash_input_mode = m_source_supports_batch ? HashInputMode::BATCH : HashInputMode::ROW;
  DBUG_EXECUTE_IF("rapid_hash_aggregate_row_input", m_hash_input_mode = HashInputMode::ROW;);

  m_vectorizer.can_vectorize_curr_grp = AnalyzeAggregatesForVectorization();
  m_vectorizer.analysis_complete = true;
  if (thd()->is_error()) return true;

  // Non-Field keys (expressions, functions, collated values) are compared
  // through MySQL's own Filesort descriptor rather than a second key encoder
  // here: make_sortkey() packs the key with the exact weight strings and DESC
  // rules the removed sort would have used, and the descriptor's comparators
  // read it back. Reuse the removed sort's expression order, including its
  // directions. With no row references or addon fields, MySQL emits just the key.
  for (ORDER *order = m_hash_output_order; !m_scalar_keys && order; order = order->next) {
    if ((*order->item)->real_item()->type() == Item::FIELD_ITEM) continue;

    m_scalar_keys.reset(new (thd()->mem_root)
                            Filesort(thd(), Mem_root_array<TABLE *>(thd()->mem_root), false, m_hash_output_order,
                                     HA_POS_ERROR, false, /*force_sort_rowids=*/true, false));
    if (!m_scalar_keys) return AllocationError("Rapid aggregate key descriptor allocation failed");
    auto &keys = *m_scalar_keys;
    const uint count = keys.sort_order_length();
    const uint length = sortlength(thd(), keys.sortorder, count);
    keys.m_sort_param.init_for_filesort(&keys, make_array(keys.sortorder, count), length, keys.tables, HA_POS_ERROR,
                                        false);
  }

  if (!ValidateHashAggregatePlan()) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
             "Rapid hash aggregate received unsupported GROUP BY or aggregate expressions");
    return true;
  }

  if (m_hash_memory_limit == 0) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash aggregate memory limit is zero");
    return true;
  }

  // A fresh arena per execution; only its fixed-size descriptor bypasses the budget.
  m_hash_arena = CreateHashArena();
  if (!m_hash_arena) return AllocationError("Rapid aggregate hash arena allocation failed");

  // Batch chunks are only used by the batch ingestion path.
  if (m_hash_input_mode != HashInputMode::BATCH) return false;

  if (SetupBatchChunks()) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash aggregate auxiliary memory exhausted");
    return true;
  }

  if (!CanMaterializeBatchRows() || !CanBuildHashGroupKeyFromBatch() ||
      (HasExpressionAggregate() && !CanEvaluateExpressionsFromBatch()))
    m_hash_input_mode = HashInputMode::ROW;

  return false;
}

bool VectorizedAggregateIterator::InitImpl() {
  ResetExecutionState();
  DBUG_EXECUTE_IF("rapid_disable_scaled_aggregate", { m_scaled_aggregate = false; });

  if (!m_memory_reservation) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid query memory reservation exhausted");
    return true;
  }

  DBUG_EXECUTE_IF("rapid_iterator_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid iterator allocation failure");
    return true;
  });

  // Same contract as the SQL layer's AggregateIterator.
  ut_a(!m_join->tmp_table_param.precomputed_group_by);

  const size_t row_capacity = ComputeRowSizeUpperBound(m_tables);
  if (!PrepareBudgetedString(&m_first_row_this_grp, &m_first_row_this_storage, row_capacity) ||
      !PrepareBudgetedString(&m_first_row_next_grp, &m_first_row_next_storage, row_capacity))
    return AllocationError("Rapid aggregate representative row buffers allocation failed");

  m_try_distinct = false;
  if (m_distinct_input && Parallel::MaxThreads(thd()) > 1 && !m_join->group_fields.is_empty()) {
    if (m_distinct_input->Init()) return true;

    m_batch_source = dynamic_cast<BatchReadable *>(m_distinct_input->real_iterator());
    if (m_batch_source && m_batch_source->SupportsBatchRead()) {
      m_try_distinct = m_source_supports_batch = true;
      const int result = BuildParallelGroups();
      if (result == 1 || thd()->is_error()) return true;
      if (result == SHANNON_SUCCESS) {
        // Finalize MySQL's empty DISTINCT accumulator once, before supplying
        // the already deduplicated counts via Item_sum_count::add_value().
        Item_sum *sum = m_join->sum_funcs[0];
        sum->aggregator_clear();
        (void)sum->val_int();
        if (thd()->is_error()) return true;

        m_parallel_attempted = m_parallel_output = m_hash_groups_built = true;
        return false;
      }
      m_try_distinct = false;
      ResetExecutionState();
    }
  }
  if (m_source->Init()) return true;

  DetectBatchSource();

  // The HAVING evaluation needs the ref item slice of the output row.
  if (!(m_join->implicit_grouping || m_join->group_optimized_away) && !thd()->lex->using_hypergraph_optimizer()) {
    m_output_slice = m_join->get_ref_item_slice();
  }

  if (m_strategy == AggregateStrategy::HASH && InitHashStrategy()) {
    m_source->EndPSIBatchModeIfStarted();
    return true;
  }

  m_stats = VectorizationStats{};
  m_hash_next_ordinal = 0;
  if (m_strategy == AggregateStrategy::HASH) {
    m_stats.hash_memory_limit_bytes = m_hash_memory_limit;
    m_hash_stats_guard.emplace(&m_stats, &m_hash_arena);
  }

  return false;
}

int VectorizedAggregateIterator::Read() {
  for (;;) {
    const int result = ReadImpl();
    if (result != 0 || !m_having || m_ordered_groups) return result;

    // If the parallel scan was declined, evaluate the fused condition on
    // each completed SQL group. NULL, like false, does not pass HAVING.
    const bool matched = m_having->val_int() != 0;
    if (thd()->is_error()) return 1;
    if (matched && !m_having->null_value) return 0;
  }
}

int VectorizedAggregateIterator::ReadImpl() {
  DBUG_EXECUTE_IF("rapid_aggregate_aux_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid aggregate auxiliary memory exhausted");
    return 1;
  });

  if (!m_parallel_attempted && m_strategy == AggregateStrategy::STREAMING && !m_join->group_fields.is_empty()) {
    m_parallel_attempted = true;
    if (TryOrderedGroups() == 1) return 1;
  }

  if (m_ordered_groups) return ReadOrderedGroup();

  if (!m_parallel_attempted && m_strategy != AggregateStrategy::HASH && m_join->group_fields.is_empty()) {
    m_parallel_attempted = true;
    const int parallel = BuildParallelGroups();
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
      int err = m_seen_eof ? SHANNON_EOF : m_source->Read();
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
      // An ordered batch already contains the representative row of the
      // next group. Reduce it with its peers instead of adding it through
      // Item_sum and converting a second decimal subtotal for the tail.
      if (m_state == LAST_ROW_STARTED_NEW_GROUP && m_vectorizer.batch_use && m_streaming_batch_pos > 0 &&
          m_streaming_batch_pos < m_streaming_batch_rows && m_vectorizer.aggregate_infos.size() == 1) {
        const auto &info = m_vectorizer.aggregate_infos.front();
        if (info.vectorizable && !info.value_expr && info.source_field && info.item == m_join->sum_funcs[0] &&
            !m_join->sum_funcs[1] &&
            (info.type == Item_sum::COUNT_FUNC || (info.type == Item_sum::SUM_FUNC && info.decimal_width != 0))) {
          info.item->aggregator_clear();
          const int result = ProcessGroupVectorized(/*include_first=*/true);
          if (!result && m_output_slice != -1) m_join->set_ref_item_slice(m_output_slice);
          return result;
        }
      }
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
    if (item == nullptr) return false;

    if (m_scalar_keys) continue;  // The planner validated every part of the ordered tuple.

    if (item->type() != Item::FIELD_ITEM) return false;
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
        // AVG receives the exact sum and count, so no average is rounded through a Field.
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

int VectorizedAggregateIterator::EnsureHashGroupsBuilt() {
  if (m_hash_groups_built) return SHANNON_SUCCESS;

  if (m_hash_arena == nullptr) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash aggregate has no bounded memory arena");
    return kFatalError;
  }

  if (BuildHashGroups() != 0) {
    if (!thd()->is_error())
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid hash aggregate could not process its input");
    return kFatalError;
  }

  if (!m_hash_spilled) {
    SortHashGroupsForOutput();
    m_stats.hash_memory_peak_bytes = std::max(m_stats.hash_memory_peak_bytes, m_hash_arena->memory.peak_bytes());
  }

  m_hash_groups_built = true;
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::EmitSpilledGroup() {
  SpillGroupState group(&m_aux_memory);
  std::pmr::vector<uchar> row(&m_aux_memory);

  HashSpillRecordType type;
  if (ReadHashSpillRecord(m_hash_spill_output.get(), &type, &group, &row) || type != HashSpillRecordType::STATE)
    return ReportHashSpillError("could not read finalized spill output");

  ++m_hash_spill_output_read;

  if (MaterializeSpillGroup(group) != 0) return kFatalError;

  if (m_output_slice != -1) m_join->set_ref_item_slice(m_output_slice);

  ++m_stats.rows_out;
  return SHANNON_SUCCESS;
}

// A NULL-complemented outer join sets TABLE::null_row for NOT NULL
// columns. Reset it once per representative, before restoring any field.
static void ResetAggregateNullRows(const pack_rows::TableCollection &tables) {
  for (const auto &entry : tables.tables()) {
    if (entry.table->null_row) entry.table->reset_null_row();
  }
}

int VectorizedAggregateIterator::ReadPartitionGroup() {
  auto &output = *m_resident_partitions;
  if (m_hash_group_output_idx >= output.order.size()) {
    m_resident_partitions.reset();
    m_state = DONE_OUTPUTTING_ROWS;
    m_seen_eof = true;
    return SHANNON_EOF;
  }

  const PartialGroup &group = *output.order[m_hash_group_output_idx++];
  ResetAggregateNullRows(m_tables);
  size_t offset{0};
  for (size_t i = 0; i < output.fields.size(); ++i) {
    const bool null = group.row[offset++];
    if (RestoreFieldFromSlot(output.fields[i], group.row.data() + offset, output.widths[i], null)) return kFatalError;
    offset += output.widths[i];
  }

  (void)update_item_cache_if_changed(m_join->group_fields);
  SetRollupLevel(m_join->send_group_parts);

  my_decimal total;
  const PartialValue *previous = nullptr;
  for (size_t i = 0; i < group.values.size(); ++i) {
    const auto &info = m_vectorizer.aggregate_infos[i];
    const auto &value = group.values[i];

    AccumulatedAggregate state;
    state.count = value.count;
    state.has_value = value.count != 0;
    state.decimal_value = info.type != Item_sum::COUNT_FUNC;
    if (state.decimal_value && (!previous || previous->scale != value.scale || previous->total != value.total)) {
      if (value.scale > DECIMAL_MAX_SCALE) return kFatalError;
      total = DecimalFromScaledInt128(value.total, value.scale);
      previous = &value;
    }

    state.decimal_total = &total;
    if (EmitAggregateState(info, state)) return kFatalError;
  }

  if (m_output_slice != -1) m_join->set_ref_item_slice(m_output_slice);

  ++m_stats.rows_out;
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ReadHashAggregate() {
  if (EnsureHashGroupsBuilt() != SHANNON_SUCCESS) return kFatalError;

  if (m_resident_partitions) return ReadPartitionGroup();

  DBUG_EXECUTE_IF("rapid_test_hash_output_reclaim", {
    if (!m_hash_spilled && m_memory_reservation.bytes() > ResMgmt::system_memory_limits().operation) {
      DBUG_SET("-d,rapid_test_hash_output_reclaim");

      const size_t released = Evict(SIZE_MAX);
      ut_a(released > 0);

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

    return EmitSpilledGroup();
  }

  if (m_hash_arena == nullptr) return kFatalError;

  auto &groups = m_hash_arena->groups;
  if (m_hash_group_output_idx >= groups.size()) {
    m_seen_eof = true;
    m_state = DONE_OUTPUTTING_ROWS;
    return SHANNON_EOF;
  }

  if (MaterializeHashGroup(groups[m_hash_group_output_idx++]) != 0) return kFatalError;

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

std::unique_ptr<VectorizedAggregateIterator::HashSpillFile> VectorizedAggregateIterator::CreateHashSpillFile(
    size_t shares) {
  const size_t limit = m_aux_memory.limit();
  const size_t used = m_aux_memory.used();
  const size_t metadata = sizeof(HashSpillFile);
  if (limit <= used || limit - used <= metadata) return nullptr;

  const size_t available = limit - metadata - used;
  const size_t divisor = shares > 4 ? shares : 4;
  size_t buffer_bytes = ResMgmt::TempFile::BufferBytesFor(limit - metadata, used);
  if (buffer_bytes > available / divisor) buffer_bytes = available / divisor;
  if (buffer_bytes == 0) return nullptr;

  ResMgmt::BoundedMemoryResource::Reservation charge;
  if (!charge.try_acquire(&m_aux_memory, metadata + buffer_bytes)) return nullptr;

  auto file = std::unique_ptr<HashSpillFile>(new (std::nothrow) HashSpillFile(thd(), std::move(charge), buffer_bytes));
  if (!file || !file->valid()) return nullptr;

  return file;
}

VectorizedAggregateIterator::HashSpillFile *VectorizedAggregateIterator::EnsureSpillPartition(
    std::array<std::unique_ptr<HashSpillFile>, kHashSpillFanout> *partitions, size_t partition_idx) {
  auto &slot = (*partitions)[partition_idx];
  if (slot == nullptr) {
    size_t remaining{0};
    for (const auto &partition : *partitions) {
      if (partition == nullptr) ++remaining;
    }

    slot = CreateHashSpillFile(remaining);
    if (slot != nullptr) ++m_stats.hash_spill_partitions;
  }

  return slot.get();
}

int VectorizedAggregateIterator::ReportHashSpillError(const char *reason) {
  if (thd()->is_error()) return 1;

  const size_t used_bytes = m_hash_arena != nullptr ? m_hash_arena->memory.used_bytes() : 0;
  const size_t requested_bytes = m_hash_arena != nullptr ? m_hash_arena->memory.failed_allocation_bytes() : 0;
  char message[512] = {0};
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

  if (file == nullptr || !file->file.valid() || data == nullptr) return true;

  ResMgmt::SpillIoScope io(thd(), file->file.fd());
  if (!io) return true;

  if (!file->file.append(data, length)) return true;

  file->bytes_written += length;
  m_stats.hash_spill_bytes_written += length;
  return false;
}

bool VectorizedAggregateIterator::ReadHashSpillRaw(HashSpillFile *file, void *data, size_t length) const {
  if (length == 0) return false;

  if (file == nullptr || !file->file.valid()) return true;

  ResMgmt::SpillIoScope io(thd(), file->file.fd());
  if (!io) return true;

  return data == nullptr || !file->file.read(data, length);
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

bool VectorizedAggregateIterator::WriteHashSpillState(HashSpillFile *file, const GroupState &group) {
  const uint8_t record_type = static_cast<uint8_t>(HashSpillRecordType::STATE);
  const uint64_t key_length = static_cast<uint64_t>(group.key.size());
  const bool shared_sum = m_hash_arena->shared_sum;
  const uint32_t aggregate_count = static_cast<uint32_t>(shared_sum ? 2 : group.aggregates.size());
  const uint32_t order_count = group.order_count;

  if (WriteHashSpillRaw(file, &record_type, sizeof(record_type)) ||
      WriteHashSpillRaw(file, &key_length, sizeof(key_length)) ||
      (key_length != 0 && WriteHashSpillRaw(file, group.key.data(), group.key.size())) ||
      WriteHashSpillBlob(file, group.representative_row.data(), group.representative_row.size()) ||
      WriteHashSpillRaw(file, &group.first_ordinal, sizeof(group.first_ordinal)) ||
      WriteHashSpillRaw(file, &aggregate_count, sizeof(aggregate_count)))
    return true;

  for (size_t index = 0; index < aggregate_count; ++index) {
    const auto &state = group.aggregates[shared_sum ? 0 : index];
    my_decimal total;
    if (state.decimal_value && state.GetDecimalValue(&total)) return true;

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

  if (order_count != 0) {
    if (m_hash_output_fields.empty()) ResolveHashOutputOrderFields();
    if (group.order_offset == SIZE_MAX || m_hash_output_fields.size() != order_count) return true;

    const uchar *order_data = m_hash_arena->order_data.data();
    size_t pos = group.order_offset;
    for (const HashOutputOrderField &out : m_hash_output_fields) {
      const bool is_null = order_data[pos++] != 0;
      const uint8_t flag = is_null ? 1 : 0;
      if (WriteHashSpillRaw(file, &flag, sizeof(flag))) return true;

      if (!is_null) {
        if (WriteHashSpillBlob(file, order_data + pos, out.bytes)) return true;

        pos += out.bytes;
      } else if (WriteHashSpillBlob(file, nullptr, 0)) {
        return true;
      }
    }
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

  uint8_t record_type{0};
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

  uint32_t aggregate_count{0};
  if (ReadHashSpillRaw(file, &aggregate_count, sizeof(aggregate_count)) ||
      aggregate_count != m_vectorizer.aggregate_infos.size())
    return true;

  state->aggregates.clear();

  if (!ShannonBase::Utils::Reserve(state->aggregates, aggregate_count))
    return AllocationError("Rapid aggregate spill aggregates allocation failed");

  for (size_t i = 0; i < aggregate_count; ++i) state->aggregates.emplace_back(state->memory);

  for (SpillAggregateState &aggregate : state->aggregates) {
    uint8_t has_value{0};
    uint8_t decimal_value{0};
    if (ReadHashSpillRaw(file, &aggregate.count, sizeof(aggregate.count)) ||
        ReadHashSpillRaw(file, &has_value, sizeof(has_value)) ||
        ReadHashSpillRaw(file, &decimal_value, sizeof(decimal_value)) ||
        ReadHashSpillRaw(file, &aggregate.real_sum, sizeof(aggregate.real_sum)) ||
        ReadHashSpillDecimal(file, &aggregate.decimal_sum) || ReadHashSpillBlob(file, &aggregate.extremum))
      return true;

    aggregate.has_value = (has_value != 0);
    aggregate.decimal_value = (decimal_value != 0);
  }

  uint32_t expected_order_count{0};
  // With m_scalar_keys the output order is embedded in the sort key itself, so
  // no HashGroupOrderValue sidecar is written or expected on read.
  if (!m_scalar_keys) {
    for (ORDER *order = m_hash_output_order; order != nullptr; order = order->next) ++expected_order_count;
  }

  uint32_t order_count{0};
  if (ReadHashSpillRaw(file, &order_count, sizeof(order_count)) || order_count != expected_order_count) return true;

  state->order_values.clear();
  if (!ShannonBase::Utils::Reserve(state->order_values, order_count))
    return AllocationError("Rapid aggregate spill order_values allocation failed");

  for (size_t i = 0; i < order_count; ++i) state->order_values.emplace_back(state->memory);

  for (SpillOrderValue &value : state->order_values) {
    uint8_t is_null{0};
    if (ReadHashSpillRaw(file, &is_null, sizeof(is_null)) || ReadHashSpillBlob(file, &value.data)) return true;

    value.is_null = (is_null != 0);
    if (value.is_null && !value.data.empty()) return true;
  }

  return false;
}

size_t VectorizedAggregateIterator::HashSpillPartitionForKey(std::string_view key, size_t depth) const {
  static_assert((kHashSpillFanout & (kHashSpillFanout - 1)) == 0, "spill fanout must be a power of two");
  constexpr uint64_t kSeedBase{0x9E3779B97F4A7C15ULL};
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

  for (const GroupState &group : m_hash_arena->groups) {
    std::string_view key(group.key.data(), group.key.size());
    const size_t partition_idx = HashSpillPartitionForKey(key, 0);
    HashSpillFile *partition = EnsureSpillPartition(&m_hash_spill_partitions, partition_idx);
    if (partition == nullptr) return ReportHashSpillError("could not create a temporary spill partition");

    if (WriteHashSpillState(partition, group))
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
  HashSpillFile *partition = EnsureSpillPartition(&m_hash_spill_partitions, partition_idx);
  if (partition == nullptr) return ReportHashSpillError("could not create a temporary spill partition");

  if (WriteHashSpillRow(partition, key, pointer_cast<const uchar *>(packed_row.ptr()), packed_row.length(),
                        input_ordinal))
    return ReportHashSpillError("could not write an input row to spill");

  ++m_stats.hash_spill_rows;
  RapidMonitor::rapid_counter_vectorized_aggregate_spill_row();
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::MergeSpillStateInto(GroupState *group, const SpillGroupState &state) {
  // Worker partials can share a key; serial prefix states cannot.
  if (state.first_ordinal == UINT64_MAX || group->first_ordinal == UINT64_MAX ||
      group->aggregates.size() != state.aggregates.size())
    return ReportHashSpillError("invalid duplicate aggregate state");

  // The earliest row supplies the representative value and the ORDER BY keys.
  if (state.first_ordinal < group->first_ordinal) {
    if (!m_hash_arena->StoreRowImage(group->representative_row, state.representative_row))
      return HashMemoryLimitExceeded();

    if (AppendGroupOrderValues(group, state.order_values)) return HashMemoryLimitExceeded();

    group->first_ordinal = state.first_ordinal;
  }

  for (size_t j = 0; j < state.aggregates.size(); ++j) {
    const auto &source = state.aggregates[j];
    auto &target = group->aggregates[j];
    target.count += source.count;
    target.has_value |= source.has_value;

    if (source.decimal_value && target.AddDecimalValue(source.decimal_sum)) return kFatalError;
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::InsertSpillState(const SpillGroupState &state, uint64_t hash) {
  const size_t index = m_hash_arena->groups.size();

  // Every retained buffer is reserved before the group becomes visible.
  if (!m_hash_arena->Append(state.key, state.aggregates.size())) return HashMemoryLimitExceeded();

  GroupState &group = m_hash_arena->groups.back();
  const auto undo = [&] { m_hash_arena->PopLast(); };

  if (!m_hash_arena->StoreRowImage(group.representative_row, state.representative_row)) {
    undo();
    return HashMemoryLimitExceeded();
  }

  group.first_ordinal = state.first_ordinal;

  for (size_t i = 0; i < state.aggregates.size(); ++i) {
    const auto &source = state.aggregates[i];
    auto &target = group.aggregates[i];
    target.count = source.count;
    target.has_value = source.has_value;
    target.decimal_value = source.decimal_value;
    target.real_sum = source.real_sum;
    target.SetDecimalValue(source.decimal_sum);
    target.extremum_scaled_valid = false;

    if (!ShannonBase::Utils::Reserve(target.extremum, source.extremum.size())) {
      undo();
      return HashMemoryLimitExceeded();
    }

    target.extremum.assign(source.extremum.begin(), source.extremum.end());
  }

  const size_t order_start = m_hash_arena->order_data.size();
  if (AppendGroupOrderValues(&group, state.order_values)) {
    m_hash_arena->order_data.resize(order_start);
    undo();
    return HashMemoryLimitExceeded();
  }

  if (!m_hash_arena->Publish(hash, index)) {
    m_hash_arena->order_data.resize(order_start);
    undo();
    return HashMemoryLimitExceeded();
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::LoadHashSpillState(const SpillGroupState &state) {
  if (m_hash_arena == nullptr || state.aggregates.size() != m_vectorizer.aggregate_infos.size()) return kFatalError;

  const uint64_t hash = XXH64(state.key.data(), state.key.size(), 0);
  size_t group;
  if (FindHashGroup(hash, state.key, &group)) return kFatalError;

  if (group != kInvalidGroupIndex) return MergeSpillStateInto(&m_hash_arena->groups[group], state);

  return InsertSpillState(state, hash);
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
    HashSpillFile *child = EnsureSpillPartition(children, partition_idx);
    if (child == nullptr) return ReportHashSpillError("could not create a recursive spill partition");

    const bool write_error = type == HashSpillRecordType::STATE
                                 ? WriteHashSpillState(child, state)
                                 : WriteHashSpillRow(child, state.key, row.data(), row.size(), state.first_ordinal);
    if (write_error) return ReportHashSpillError("could not write a recursive spill partition");
  }

  return SHANNON_SUCCESS;
}

bool VectorizedAggregateIterator::SpillGroupLess(const SpillGroupState &left, const SpillGroupState &right) const {
  if (!m_hash_output_order && m_parallel_output && left.first_ordinal != right.first_ordinal)
    return left.first_ordinal < right.first_ordinal;

  size_t index{0};
  for (ORDER *order = m_hash_output_order; order != nullptr; order = order->next, ++index) {
    if (index >= left.order_values.size() || index >= right.order_values.size()) break;

    const SpillOrderValue &lhs = left.order_values[index];
    const SpillOrderValue &rhs = right.order_values[index];
    int cmp{0};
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

  return GroupKeyLess(left.key, right.key);
}

bool VectorizedAggregateIterator::GroupKeyLess(std::string_view left, std::string_view right) const {
  // Only the Filesort descriptor can walk packed variable-length weight strings.
  if (m_scalar_keys && m_scalar_keys->m_sort_param.using_varlen_keys())
    return cmp_varlen_keys(m_scalar_keys->m_sort_param.local_sortorder, false, pointer_cast<const uchar *>(left.data()),
                           pointer_cast<const uchar *>(right.data()));

  return left < right;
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
  uint64_t left_read{0};
  uint64_t right_read{0};
  bool have_left{false};
  bool have_right{false};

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

    for (const GroupState &group : m_hash_arena->groups) {
      if (WriteHashSpillState(run.get(), group))
        return ReportHashSpillError("could not write a sorted spill output run");
    }

    m_hash_arena.reset();
    return AccumulateOrderedSpillRun(std::move(run), ordered_output);
  }

  if (unordered_output == nullptr) return 1;

  for (const GroupState &group : m_hash_arena->groups) {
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

  // Merge adjacent runs in pairs instead of rewriting the first partition
  // for every subsequent run. Level i holds 2^i completed partitions. Keep
  // the single accumulator when the auxiliary grant cannot fund the files.
  constexpr size_t levels = std::bit_width(kHashSpillFanout);
  constexpr size_t file_bytes = sizeof(HashSpillFile) + ResMgmt::TempFile::kDefaultBufferBytes;
  const bool pairwise = !unordered_output && m_aux_memory.limit() - m_aux_memory.used() >= (levels + 2) * file_bytes;
  std::array<std::unique_ptr<HashSpillFile>, levels> pending;
  for (auto &partition : m_hash_spill_partitions) {
    if (partition == nullptr) continue;

    if (ProcessHashSpillPartition(std::move(partition), 0, unordered_output.get(), &ordered_output) != 0) return 1;
    if (!pairwise || !ordered_output) continue;
    for (auto &earlier : pending) {
      if (!earlier) {
        earlier = std::move(ordered_output);
        break;
      }
      if (AccumulateOrderedSpillRun(std::move(ordered_output), &earlier)) return 1;
      ordered_output = std::move(earlier);
    }
  }

  // Newer partitions occupy lower levels. Keep the same left/right order
  // for equal sort keys as the original sequential merge.
  for (auto &earlier : pending) {
    if (!earlier) continue;
    if (ordered_output && AccumulateOrderedSpillRun(std::move(ordered_output), &earlier)) return 1;
    ordered_output = std::move(earlier);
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

int VectorizedAggregateIterator::EmitAggregateState(const VectorizedGroupProcessor::AggregateInfo &info,
                                                    const AccumulatedAggregate &state) {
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
        if (m_vectorizer.Sum(sum, info.source_field, *state.decimal_total)) return kFatalError;
      } else if (m_vectorizer.Sum(sum, info.source_field, state.real_sum)) {
        return kFatalError;
      }
    } break;
    case Item_sum::AVG_FUNC: {
      if (!state.has_value || state.count == 0 || info.source_field == nullptr) break;

      // Item_sum_avg divides the exact sum itself; never round through the field.
      Item_sum_avg *avg = down_cast<Item_sum_avg *>(item);
      if (state.decimal_value) {
        if (m_vectorizer.Sum(avg, info.source_field, *state.decimal_total)) return kFatalError;
      } else if (m_vectorizer.Sum(avg, info.source_field, state.real_sum)) {
        return kFatalError;
      }

      avg->add_count(state.count);
    } break;
    case Item_sum::MIN_FUNC:
    case Item_sum::MAX_FUNC:
      if (!state.has_value) break;

      info.source_field->set_notnull();
      memcpy(info.source_field->field_ptr(), state.extremum, state.extremum_size);

      if (Item *arg = item->get_arg(0); arg != nullptr) arg->null_value = false;
      if (item->aggregator_add()) return kFatalError;

      break;
    default:
      return kFatalError;
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::MaterializeSpillGroup(const SpillGroupState &group) {
  if (group.representative_row.empty() || group.aggregates.size() != m_vectorizer.aggregate_infos.size())
    return kFatalError;

  LoadIntoTableBuffers(m_tables, group.representative_row.data());
  (void)update_item_cache_if_changed(m_join->group_fields);
  SetRollupLevel(m_join->send_group_parts);

  for (size_t index = 0; index < m_vectorizer.aggregate_infos.size(); ++index) {
    const auto &info = m_vectorizer.aggregate_infos[index];
    const SpillAggregateState &state = group.aggregates[index];
    const bool is_extremum = info.type == Item_sum::MIN_FUNC || info.type == Item_sum::MAX_FUNC;

    // A spilled extremum must still match the width of its source field.
    if (is_extremum && state.has_value &&
        (info.source_field == nullptr || state.extremum.size() != info.source_field->pack_length()))
      return kFatalError;

    AccumulatedAggregate accumulated;
    accumulated.count = state.count;
    accumulated.has_value = state.has_value;
    accumulated.decimal_value = state.decimal_value;
    accumulated.real_sum = state.real_sum;
    accumulated.decimal_total = &state.decimal_sum;
    accumulated.extremum = state.extremum.data();
    accumulated.extremum_size = state.extremum.size();

    if (EmitAggregateState(info, accumulated) != SHANNON_SUCCESS) return kFatalError;
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::BuildHashGroups() {
  if (m_hash_arena == nullptr) return kFatalError;

  // A parallel build is attempted once; a refusal falls through to the serial path.
  if (!m_parallel_attempted) {
    m_parallel_attempted = true;
    const int parallel = BuildParallelGroups();
    if (parallel != -1) return parallel;
  }

  const int result = (m_hash_input_mode == HashInputMode::BATCH) ? BuildHashGroupsBatch() : BuildHashGroupsRow();
  if (result != 0) return result;

  return m_hash_spilled ? FinalizeHashSpill() : SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::BuildHashGroupsBatch() {
  if (m_hash_arena == nullptr || m_batch_source == nullptr || !m_batch_chunks_initialized) return kFatalError;

  // The batch encoder always uses the same scratch key and grouping schema.
  // Reserve its upper bound before consuming the first row.
  if (ReserveHashGroupKey(&m_hash_key_scratch)) return kFatalError;

  const size_t packed_row_capacity = ComputeRowSizeUpperBound(m_tables);

  // HAVING may introduce another Item_sum for the exact same expression.
  // Only share identical compiled decimal sums on the ordinary integer-key
  // path. Dictionary reductions update their logical slots independently.
  const auto &infos = m_vectorizer.aggregate_infos;
  const bool shared_sum =
      infos.size() == 2 && m_scaled_aggregate && m_group_key_fields.size() == 1 &&
      m_group_key_fields.front().encoding == GroupKeyField::Encoding::kInt32 && infos[0].type == Item_sum::SUM_FUNC &&
      infos[1].type == Item_sum::SUM_FUNC && infos[0].value_expr && infos[1].value_expr &&
      infos[0].expression.compiled() && infos[1].expression.compiled() &&
      infos[0].expression.row_bytes() == infos[1].expression.row_bytes() &&
      infos[1].expression.PrefixLength(infos[0].expression) && infos[0].value_expr->eq(infos[1].value_expr, true);
  m_hash_arena->shared_sum = shared_sum;

  // Dense integer dimensions can address the group directly. Keep the hash
  // table authoritative for first occurrences, NULLs, sparse keys and spill.
  // The directory is bounded by a quarter of the hash budget, but lives in
  // auxiliary memory: a spill resets and destroys the hash arena, and a
  // stack-local pmr vector must not keep an allocator pointing into it.
  std::pmr::vector<uint32_t> dense_groups(&m_aux_memory);
  const size_t max_slots = m_hash_memory_limit / (4 * sizeof(uint32_t));
  struct DenseDecimalAccum {
    int128_t sum{0};
    uint64_t count{0};
  };
  std::pmr::vector<DenseDecimalAccum> dense_accum(&m_aux_memory);
  bool dense_compact{false};
  if (m_group_key_fields.size() == 1 && m_group_key_fields.front().encoding == GroupKeyField::Encoding::kInt32 &&
      m_expected_hash_groups >= 1 && m_expected_hash_groups < max_slots) {
    // Include both zero-based and one-based domains.
    const size_t slots = static_cast<size_t>(m_expected_hash_groups) + 1;
    Utils::Allocation([&] { dense_groups.resize(slots, UINT32_MAX); });
  }

  // Single SUM/AVG over a DECIMAL column on a dense integer group key is a
  // common analytical shape; update its state directly without the generic
  // per-row aggregate loop.
  bool fast_single_decimal{false};
  size_t fast_chunk_idx{kInvalidChunkIndex};
  unsigned fast_scale{0};
  uint8_t fast_decimal_slot_width{0};
  if (!dense_groups.empty() && m_scaled_aggregate && m_vectorizer.aggregate_infos.size() == 1) {
    const auto &info = m_vectorizer.aggregate_infos.front();
    if ((info.type == Item_sum::SUM_FUNC || info.type == Item_sum::AVG_FUNC) && info.value_expr == nullptr &&
        info.source_field != nullptr && info.source_field->type() == MYSQL_TYPE_NEWDECIMAL && info.decimal_width != 0 &&
        info.batch_chunk_idx != kInvalidChunkIndex && info.batch_chunk_idx < m_batch_col_chunks.size() &&
        m_batch_col_chunks[info.batch_chunk_idx].valid() &&
        m_batch_col_chunks[info.batch_chunk_idx].width() == info.decimal_width) {
      fast_single_decimal = true;
      fast_chunk_idx = info.batch_chunk_idx;
      fast_scale = info.source_field->decimals();
      fast_decimal_slot_width = info.decimal_width;
    }
  }

  if (fast_single_decimal && !dense_groups.empty()) {
    dense_compact = ShannonBase::Utils::Allocation([&] { dense_accum.resize(dense_groups.size()); });
  }

  auto sync_dense_accum = [&]() -> int {
    if (!dense_compact || m_hash_arena == nullptr) return SHANNON_SUCCESS;

    for (size_t key = 0; key < dense_groups.size(); ++key) {
      const uint32_t group = dense_groups[key];
      if (group == UINT32_MAX) continue;

      const DenseDecimalAccum &accum = dense_accum[key];
      HashAggregateState &state = *m_hash_arena->AggregateStates(group);
      state.ClearDecimal();
      state.count = accum.count;
      state.has_value = accum.count != 0;
      state.decimal_value = accum.count != 0;
      if (accum.count != 0 && state.AddDecimalScaled(accum.sum, fast_scale)) return kFatalError;
    }

    dense_compact = false;
    return SHANNON_SUCCESS;
  };

  // Cache the inputs of the expression tuple. Equal bytes imply the same result, but different bytes
  // may compare equal under SQL collations or rounding. Only the canonical encoder can create groups. A collision
  // simply replaces the previous shortcut.
  std::pmr::vector<uint32_t> scalar_groups(&m_aux_memory);
  std::pmr::vector<uchar> scalar_inputs(&m_aux_memory);
  size_t input_width = 0, cache_hits = 0, cache_misses = 0;
  auto release_scalar_cache = [&] {
    std::pmr::vector<uint32_t>(&m_aux_memory).swap(scalar_groups);
    std::pmr::vector<uchar>(&m_aux_memory).swap(scalar_inputs);
  };
  if (m_scalar_cache_rows && m_scalar_keys && m_group_key_fields_resolved && !m_group_key_fields.empty()) {
    const size_t budget = (m_aux_memory.limit() - m_aux_memory.used()) / 4;
    for (const auto &key : m_group_key_fields) {
      const auto &chunk = m_batch_col_chunks[key.chunk_idx];
      if (!chunk.valid() || chunk.varlen_capable() || !chunk.width() || chunk.width() > budget - input_width) {
        input_width = 0;
        break;
      }
      input_width += chunk.width();
    }
    if (input_width) {
      const size_t slots =
          std::bit_floor(std::min(m_scalar_cache_rows, (budget - input_width) / (input_width + sizeof(uint32_t))));
      if (slots && !Utils::Allocation([&] {
            scalar_groups.assign(slots, UINT32_MAX);
            scalar_inputs.resize((slots + 1) * input_width);
          }))
        release_scalar_cache();
    }
  }
  auto scalar_entry = [&](size_t row) -> uint32_t * {
    uchar *scratch = scalar_inputs.data() + scalar_groups.size() * input_width;
    uchar *dst = scratch;
    for (const auto &key : m_group_key_fields) {
      const auto &chunk = m_batch_col_chunks[key.chunk_idx];
      if (row >= chunk.size() || chunk.nullable_fast(row)) return nullptr;
      if (key.year_only && chunk.width() == 3) {
        // Field_newdate stores the month and day in its low nine bits.
        // Only the cache key is reduced. Misses still use MySQL's encoder.
        int3store(dst, uint3korr(chunk.data_fast(row)) >> 9);
      } else {
        std::memcpy(dst, chunk.data_fast(row), chunk.width());
      }
      dst += chunk.width();
    }
    const size_t slot = XXH64(scratch, input_width, 0) & (scalar_groups.size() - 1);
    auto &group = scalar_groups[slot];
    uchar *stored = scalar_inputs.data() + slot * input_width;
    if (group != UINT32_MAX && !std::memcmp(stored, scratch, input_width)) {
      ++cache_hits;
    } else {
      ++cache_misses;
      group = UINT32_MAX;
      std::memcpy(stored, scratch, input_width);
    }
    return &group;
  };

  auto release_dense_state = [&] {
    release_scalar_cache();
    dense_compact = false;
    if (!dense_groups.empty()) std::pmr::vector<uint32_t>(&m_aux_memory).swap(dense_groups);
    if (!dense_accum.empty()) std::pmr::vector<DenseDecimalAccum>(&m_aux_memory).swap(dense_accum);
  };

  // Small dictionary-coded composite keys (e.g. CHAR(1) flags) can also use a
  // direct directory, avoiding a hash-map lookup for every input row.
  std::pmr::vector<uint32_t> dict_dense_groups(&m_aux_memory);
  std::array<size_t, 2> dict_sizes{1, 1};
  if (m_cache_dictionary_group_codes && !m_group_key_fields.empty() && m_group_key_fields.size() <= 2) {
    size_t slots{1};
    bool valid{true};
    for (size_t i = 0; i < m_group_key_fields.size(); ++i) {
      auto it = m_batch_dictionaries.find(m_group_key_fields[i].field);
      if (it == m_batch_dictionaries.end() || !it->second) {
        valid = false;
        break;
      }

      const size_t size = it->second->size();
      if (size == 0 || slots > max_slots / size) {
        valid = false;
        break;
      }

      dict_sizes[i] = size;
      slots *= size;
    }

    if (valid && slots <= max_slots) Utils::Allocation([&] { dict_dense_groups.resize(slots, UINT32_MAX); });
  }

  for (;;) {
    if (thd()->killed) {
      thd()->send_kill_message();
      return kFatalError;
    }

    if (m_evict_requested) {
      if (dense_compact && sync_dense_accum() != SHANNON_SUCCESS) return kFatalError;

      release_dense_state();
    }

    if (HandleHashMemoryPressure(packed_row_capacity) != 0) return kFatalError;

    GrowHashBudget();

    if (!EnsureBatchCapacity(m_vectorizer.opt_batch_size)) return kFatalError;

    for (ColumnChunk &chunk : m_batch_col_chunks) chunk.clear();

    size_t rows{0};
    const int result = ReadSourceBatch(rows, !HasExpressionAggregate());
    if (result != 0 && result != HA_ERR_END_OF_FILE) {
      if (!thd()->is_error())
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid aggregate could not read its input batch");
      return kFatalError;
    }

    if (rows) {
      const size_t max_row = m_hash_batch_selection.empty() ? rows - 1 : m_hash_batch_selection.back();
      if (!ValidateBatchAggregateAccess(rows, max_row)) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid aggregate received an invalid batch layout");
        return kFatalError;
      }
    }

    // Low-cardinality dictionary keys can update several aggregates directly.
    if (rows && !m_hash_spilled && !dict_dense_groups.empty() && dict_dense_groups.size() <= SHANNON_KB &&
        m_scaled_aggregate && !m_has_extremum && !m_vectorizer.aggregate_infos.empty() &&
        m_vectorizer.aggregate_infos.size() <= 32) {
      struct FastDenseAgg {
        uint8_t kind{0};
        size_t chunk_idx{kInvalidChunkIndex};
        uint8_t decimal_width{0};
        unsigned scale{0};
        const int128_t *values{nullptr};
        const uint8_t *nulls{nullptr};
      };
      std::array<FastDenseAgg, 32> fast_aggs;
      bool supported{true};
      for (size_t j = 0; supported && j < m_vectorizer.aggregate_infos.size(); ++j) {
        const auto &info = m_vectorizer.aggregate_infos[j];
        auto &agg = fast_aggs[j];
        if (info.type == Item_sum::COUNT_FUNC) {
          if (info.source_field != nullptr || info.value_expr != nullptr) {
            supported = false;
            break;
          }

          agg.kind = 0;
          continue;
        }

        if (info.type != Item_sum::SUM_FUNC && info.type != Item_sum::AVG_FUNC) {
          supported = false;
          break;
        }

        if (info.value_expr != nullptr) {
          if (!info.expression_batch_ready || info.expression_values == nullptr || info.expression_nulls == nullptr) {
            supported = false;
            break;
          }

          agg.kind = 1;
          agg.values = info.expression_values;
          agg.nulls = info.expression_nulls;
          agg.scale = info.expression_scale;
          continue;
        }

        if (info.source_field == nullptr || info.source_field->type() != MYSQL_TYPE_NEWDECIMAL ||
            info.decimal_width == 0 || info.batch_chunk_idx == kInvalidChunkIndex ||
            info.batch_chunk_idx >= m_batch_col_chunks.size() || !m_batch_col_chunks[info.batch_chunk_idx].valid() ||
            m_batch_col_chunks[info.batch_chunk_idx].width() != info.decimal_width) {
          supported = false;
          break;
        }
        agg.kind = 2;
        agg.chunk_idx = info.batch_chunk_idx;
        agg.decimal_width = info.decimal_width;
        agg.scale = info.source_field->decimals();
      }

      if (supported && m_dense_row_groups.size() < rows && !Utils::Allocation([&] { m_dense_row_groups.resize(rows); }))
        supported = false;
      if (supported) {
        const size_t max_row = m_hash_batch_selection.empty() ? rows - 1 : m_hash_batch_selection.back();
        const size_t key_count = m_group_key_fields.size();
        std::array<const uchar *, 2> key_data{};
        std::array<const uint8_t *, 2> key_nulls{};
        bool all_dense{true};
        for (size_t i = 0; i < key_count; ++i) {
          const ColumnChunk &column = m_batch_col_chunks[m_group_key_fields[i].chunk_idx];
          if (!column.valid() || column.width() != sizeof(uint32_t) || column.size() <= max_row) {
            all_dense = false;
            break;
          }

          key_data[i] = column.data_fast(0);
          key_nulls[i] = column.null_mask_data();
        }

        const uint32_t *selection = m_hash_batch_selection.empty() ? nullptr : m_hash_batch_selection.data();
        uint32_t *group_ids = m_dense_row_groups.data();
        for (size_t logical = 0; all_dense && logical < rows; ++logical) {
          const size_t row = selection != nullptr ? selection[logical] : logical;
          size_t index{0};
          for (size_t i = 0; i < key_count; ++i) {
            if ((key_nulls[i][row >> 3] >> (row & 7)) & 1) {
              all_dense = false;
              break;
            }

            uint32_t code;
            std::memcpy(&code, key_data[i] + row * sizeof(uint32_t), sizeof(code));
            if (code >= dict_sizes[i]) {
              all_dense = false;
              break;
            }

            index = index * dict_sizes[i] + code;
          }

          if (!all_dense) break;

          const uint32_t group = dict_dense_groups[index];
          if (group == UINT32_MAX) {
            all_dense = false;
            break;
          }

          group_ids[logical] = group;
        }

        if (all_dense) {
          const size_t aggregate_count = m_vectorizer.aggregate_infos.size();
          uint64_t scaled_rows{0};
          uint32_t reduced{0};
          const auto states_of = [&](size_t group) { return m_hash_arena->AggregateStates(group); };
          for (size_t j = 0; j < aggregate_count; ++j) {
            if (reduced & (uint32_t{1} << j)) continue;
            const auto &agg = fast_aggs[j];
            if (agg.kind == 0) {
              for (size_t logical = 0; logical < rows; ++logical) {
                ++states_of(group_ids[logical])[j].count;
              }

              continue;
            }

            if (agg.kind == 1) {
              const int128_t *values = agg.values;
              const uint8_t *nulls = agg.nulls;
              const unsigned scale = agg.scale;
              for (size_t logical = 0; logical < rows; ++logical) {
                const size_t row = selection != nullptr ? selection[logical] : logical;
                if (nulls[row] != 0) continue;

                HashAggregateState &state = states_of(group_ids[logical])[j];
                state.has_value = true;
                ++state.count;
                if (state.AddDecimalScaled(values[row], scale)) return kFatalError;

                state.decimal_value = true;
                ++scaled_rows;
              }

              continue;
            }

            const ColumnChunk &chunk = m_batch_col_chunks[agg.chunk_idx];
            const uchar *column_data = chunk.data_fast(0);
            const uint8_t *nulls = chunk.null_mask_data();
            const size_t width = chunk.width();
            const uint8_t decimal_width = agg.decimal_width;
            // A scaled 64-bit value summed over a batch fits in 128 bits.
            // Reduce once per input column, including SUM and AVG pairs.
            constexpr size_t kSmallGroups{32};
            const size_t groups = m_hash_arena->groups.size();
            const bool small = groups <= kSmallGroups && rows > groups;
            std::array<int128_t, kSmallGroups> totals{};
            std::array<size_t, kSmallGroups> counts{};
            for (size_t logical = 0; logical < rows; ++logical) {
              const size_t row = selection != nullptr ? selection[logical] : logical;
              if ((nulls[row >> 3] >> (row & 7)) & 1) continue;

              int64_t value{0};
              const uchar *data = column_data + row * width;
              if (!Utils::Decimal::Load64(data, decimal_width, &value)) return kFatalError;

              if (small) {
                const auto group = group_ids[logical];
                totals[group] += value;
                ++counts[group];
                continue;
              }

              HashAggregateState &state = states_of(group_ids[logical])[j];
              state.has_value = true;
              ++state.count;
              if (state.AddDecimalScaled(value, agg.scale)) return kFatalError;

              state.decimal_value = true;
              ++scaled_rows;
            }

            if (small) {
              for (size_t k = j; k < aggregate_count; ++k) {
                if (fast_aggs[k].kind != 2 || fast_aggs[k].chunk_idx != agg.chunk_idx) continue;

                reduced |= uint32_t{1} << k;
                for (size_t group = 0; group < groups; ++group) {
                  if (!counts[group]) continue;

                  auto &state = states_of(group)[k];
                  if (state.AddDecimalScaled(totals[group], agg.scale)) return kFatalError;

                  state.has_value = state.decimal_value = true;
                  state.count += counts[group];
                  scaled_rows += counts[group];
                }
              }
            }
          }

          m_stats.hash_scaled_values += scaled_rows;
          m_hash_next_ordinal += rows;
          m_stats.hash_batch_direct_rows += rows;
          ++m_stats.total_batches_processed;
          m_stats.total_rows_vectorized += rows;
          m_stats.rows_in += rows;
          m_stats.hash_batch_input_rows += rows;
          if (m_hash_arena != nullptr)
            m_stats.hash_memory_peak_bytes =
                std::max(m_stats.hash_memory_peak_bytes, m_hash_arena->memory.peak_bytes());
          if (result == HA_ERR_END_OF_FILE) break;

          continue;
        }
      }
    }

    const size_t access_rows =
        m_hash_batch_selection.empty() ? rows : static_cast<size_t>(m_hash_batch_selection.back()) + 1;
    const ColumnChunk *dense_key_column =
        !dense_groups.empty() ? &m_batch_col_chunks[m_group_key_fields.front().chunk_idx] : nullptr;
    const bool dense_key_ready = dense_key_column != nullptr && dense_key_column->valid() &&
                                 dense_key_column->width() == sizeof(uint32_t) &&
                                 dense_key_column->size() >= access_rows;
    if (dense_key_column != nullptr && !dense_key_ready) return kFatalError;

    bool dense_active = dense_key_ready;
    const uchar *dense_key_data = dense_key_ready ? dense_key_column->data_fast(0) : nullptr;
    const uint8_t *dense_key_nulls = dense_key_ready ? dense_key_column->null_mask_data() : nullptr;

    const ColumnChunk *fast_decimal_column = fast_single_decimal ? &m_batch_col_chunks[fast_chunk_idx] : nullptr;
    if (fast_single_decimal &&
        (fast_decimal_column == nullptr || !fast_decimal_column->valid() || fast_decimal_column->size() < access_rows))
      return kFatalError;

    const uchar *fast_decimal_data = fast_decimal_column != nullptr ? fast_decimal_column->data_fast(0) : nullptr;
    const uint8_t *fast_decimal_nulls =
        fast_decimal_column != nullptr ? fast_decimal_column->null_mask_data() : nullptr;
    const size_t fast_decimal_width = fast_decimal_column != nullptr ? fast_decimal_column->width() : 0;
    const uint8_t fast_decimal_native_width = fast_decimal_slot_width;

    for (size_t logical = 0; logical < rows; ++logical) {
      const size_t row = m_hash_batch_selection.empty() ? logical : m_hash_batch_selection[logical];
      const uint64_t ordinal = m_hash_next_ordinal++;

      // Spill format stays row-compatible so a recursive rebuild sees exact semantics.
      if (m_hash_spilled) {
        dense_active = false;
        release_dense_state();
        if (!dict_dense_groups.empty()) dict_dense_groups.clear();
        if (RestoreHashBatchRow(row)) return kFatalError;

        ++m_stats.hash_row_materializations;

        if (SpillCurrentInputRow(packed_row_capacity, ordinal) != 0) return kFatalError;

        continue;
      }

      uint32_t *entry{nullptr};
      if (!scalar_groups.empty()) {
        entry = scalar_entry(row);
      } else if (!dict_dense_groups.empty()) {
        bool valid{true};
        size_t index{0};
        for (size_t i = 0; i < m_group_key_fields.size(); ++i) {
          const GroupKeyField &gk = m_group_key_fields[i];
          const ColumnChunk &column = m_batch_col_chunks[gk.chunk_idx];
          if (!column.valid() || row >= column.size() || column.nullable_fast(row)) {
            valid = false;
            break;
          }

          uint32_t code;
          std::memcpy(&code, column.data_fast(row), sizeof(code));
          if (code >= dict_sizes[i]) {
            valid = false;
            break;
          }

          index = index * dict_sizes[i] + code;
        }

        if (valid) entry = &dict_dense_groups[index];
      } else if (dense_active) {
        if (!((dense_key_nulls[row >> 3] >> (row & 7)) & 1)) {
          uint32_t key;
          std::memcpy(&key, dense_key_data + row * sizeof(uint32_t), sizeof(key));
          if (key < dense_groups.size()) entry = &dense_groups[key];
        }
      }

      m_in_hash_update = true;
      int consume_result;
      if (entry && *entry != UINT32_MAX) {
        // Input ordinals increase monotonically in the serial batch reader.
        if (fast_single_decimal && dense_compact) {
          if (!((fast_decimal_nulls[row >> 3] >> (row & 7)) & 1)) {
            int64_t value;
            const uchar *data = fast_decimal_data + row * fast_decimal_width;
            if (!Utils::Decimal::Load64(data, fast_decimal_native_width, &value)) return kFatalError;

            const size_t slot = static_cast<size_t>(entry - dense_groups.data());
            dense_accum[slot].sum += value;
            ++dense_accum[slot].count;
            ++m_stats.hash_scaled_values;
          }

          consume_result = SHANNON_SUCCESS;
        } else if (fast_single_decimal) {
          if (!((fast_decimal_nulls[row >> 3] >> (row & 7)) & 1)) {
            int64_t value;
            const uchar *data = fast_decimal_data + row * fast_decimal_width;
            if (!Utils::Decimal::Load64(data, fast_decimal_native_width, &value)) return kFatalError;

            HashAggregateState &state = *m_hash_arena->AggregateStates(*entry);
            if (state.AddDecimalScaled(value, fast_scale)) return kFatalError;

            state.decimal_value = true;
            state.has_value = true;
            ++state.count;
            ++m_stats.hash_scaled_values;
          }

          consume_result = SHANNON_SUCCESS;
        } else {
          HashAggregateState *states = m_hash_arena->AggregateStates(*entry);
          consume_result = UpdateHashGroupFromBatch(states, row);
        }

        if (consume_result == SHANNON_SUCCESS) ++m_stats.hash_batch_direct_rows;
      } else {
        const size_t before = m_hash_arena->groups.size();
        uint32_t *cache_entry = m_scalar_keys ? entry : nullptr;
        consume_result = ConsumeHashBatchRow(row, packed_row_capacity, ordinal, cache_entry);
        // A growing vector can cross the arena limit inside one batch before the
        // next boundary check. Try to extend the grant and retry the row first;
        // failed insertions roll back, so a retry is exact.
        for (int attempt = 0; consume_result == kHashNeedSpill && attempt < 2; ++attempt) {
          if (!GrowHashBudget(/*force=*/true)) break;

          consume_result = ConsumeHashBatchRow(row, packed_row_capacity, ordinal, cache_entry);
        }

        if (entry && !m_scalar_keys && consume_result == SHANNON_SUCCESS && m_hash_arena->groups.size() > before) {
          *entry = static_cast<uint32_t>(before);
          if (dense_compact && !((fast_decimal_nulls[row >> 3] >> (row & 7)) & 1)) {
            int64_t value;
            const uchar *data = fast_decimal_data + row * fast_decimal_width;
            if (!Utils::Decimal::Load64(data, fast_decimal_native_width, &value)) return kFatalError;

            const size_t slot = static_cast<size_t>(entry - dense_groups.data());
            dense_accum[slot].sum = value;
            dense_accum[slot].count = 1;
          }
        }
      }

      m_in_hash_update = false;

      if (consume_result == kHashNeedSpill) {
        if (sync_dense_accum() != SHANNON_SUCCESS) return kFatalError;

        release_dense_state();
        dense_active = false;
        // The failed update may not have materialized the row; restore it once so
        // the spill serializer sees the complete input row.
        if (RestoreHashBatchRow(row)) return kFatalError;

        ++m_stats.hash_row_materializations;

        if (BeginHashSpill(packed_row_capacity, true, ordinal) != 0) return kFatalError;
      } else if (consume_result != 0) {
        return consume_result;
      }
    }

    // Retire an ineffective directory once it has had a full sample.
    if (!scalar_groups.empty() && cache_misses >= std::max<size_t>(SHANNON_KB, scalar_groups.size()) &&
        cache_hits < cache_misses / kDictionaryCacheHitDenominator)
      release_scalar_cache();

    ++m_stats.total_batches_processed;
    m_stats.total_rows_vectorized += rows;
    m_stats.rows_in += rows;
    m_stats.hash_batch_input_rows += rows;

    if (m_hash_arena != nullptr)
      m_stats.hash_memory_peak_bytes = std::max(m_stats.hash_memory_peak_bytes, m_hash_arena->memory.peak_bytes());

    if (result == HA_ERR_END_OF_FILE) break;

    if (rows == 0) {
      if (m_join_key_set_discarded_batch) continue;

      break;
    }
  }

  if (sync_dense_accum() != SHANNON_SUCCESS) return kFatalError;
  if (thd()->opt_trace.is_started()) {
    Opt_trace_object wrapper(&thd()->opt_trace);
    Opt_trace_object trace(&thd()->opt_trace, "rapid_serial_aggregate");
    trace.add("spilled", m_hash_spilled)
        .add("shared_sum", shared_sum)
        .add("buffered_rows", static_cast<ulonglong>(m_buffered_rows))
        .add("buffered_eof", m_buffered_eof)
        .add("hash_memory_limit", static_cast<ulonglong>(m_hash_memory_limit))
        .add("peak_bytes", static_cast<ulonglong>(m_stats.hash_memory_peak_bytes));
  }
  if (m_scalar_cache_rows && thd()->opt_trace.is_started()) {
    Opt_trace_object trace(&thd()->opt_trace);
    trace.add_alnum("decision", "rapid_scalar_group_reuse")
        .add("cache_hits", static_cast<ulonglong>(cache_hits))
        .add("cache_misses", static_cast<ulonglong>(cache_misses));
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

    // The child already materialized this row into the TABLE/Field buffers.
    const uint64_t ordinal = m_hash_next_ordinal++;
    if (m_hash_spilled) {
      if (SpillCurrentInputRow(packed_row_capacity, ordinal) != 0) return 1;
    } else {
      m_in_hash_update = true;
      int consume_result = ConsumeHashRow(packed_row_capacity, ordinal);
      for (int attempt = 0; consume_result == kHashNeedSpill && attempt < 2; ++attempt) {
        if (!GrowHashBudget(/*force=*/true)) break;

        consume_result = ConsumeHashRow(packed_row_capacity, ordinal);
      }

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

bool VectorizedAggregateIterator::HashArena::StoreRowImage(RowImage &record, std::span<const uchar> projection) {
  if (record.length != RowImage::kExternal && projection.size() <= sizeof(record.bytes)) {
    if (!projection.empty()) std::memcpy(record.bytes, projection.data(), projection.size());

    record.length = static_cast<uint8_t>(projection.size());
    return true;
  }

  if (projection.size() > std::numeric_limits<uint32_t>::max()) return false;

  const size_t target =
      std::min<size_t>(64 * SHANNON_KB, std::max<size_t>(projection.size(), memory.limit_bytes() / 16));
  if (row_image_blocks.empty() || row_image_blocks.back().data.size() < row_image_used ||
      row_image_blocks.back().data.size() - row_image_used < projection.size()) {
    const size_t capacity = std::max(projection.size(), target);
    if (!Utils::Allocation([&] { row_image_blocks.emplace_back(&memory); })) return false;

    if (!Utils::Allocation([&] { row_image_blocks.back().data.resize(capacity); })) {
      row_image_blocks.pop_back();
      return false;
    }
    row_image_used = 0;
  }

  auto &block = row_image_blocks.back().data;
  const uchar *stored = block.data() + row_image_used;
  if (!projection.empty()) std::memcpy(block.data() + row_image_used, projection.data(), projection.size());
  row_image_used += projection.size();

  record.external = stored;
  record.external_length = static_cast<uint32_t>(projection.size());
  record.length = RowImage::kExternal;
  return true;
}

VectorizedAggregateIterator::HashAggregateState *VectorizedAggregateIterator::HashArena::AppendAggregates(
    size_t count) {
  if (count == 0) return nullptr;

  const size_t capacity =
      std::max(count, std::min<size_t>(256 * SHANNON_KB, memory.limit_bytes() / 8) / sizeof(HashAggregateState));
  if (aggregate_blocks.empty() ||
      aggregate_blocks.back().states.capacity() - aggregate_blocks.back().states.size() < count) {
    if (!Utils::Allocation([&] { aggregate_blocks.emplace_back(&memory); })) return nullptr;

    if (!Utils::Allocation([&] { aggregate_blocks.back().states.reserve(capacity); })) {
      aggregate_blocks.pop_back();
      return nullptr;
    }
  }

  auto &states = aggregate_blocks.back().states;
  const size_t offset = states.size();
  if (!Utils::Allocation([&] {
        for (size_t i = 0; i < count; ++i) states.emplace_back(&memory);
      })) {
    while (states.size() > offset) states.pop_back();

    if (states.empty()) aggregate_blocks.pop_back();

    return nullptr;
  }

  return states.data() + offset;
}

void VectorizedAggregateIterator::HashArena::PopAggregates(size_t count) {
  while (!aggregate_blocks.empty()) {
    auto &states = aggregate_blocks.back().states;
    if (states.empty()) {
      aggregate_blocks.pop_back();
      continue;
    }

    for (size_t i = 0; i < count && !states.empty(); ++i) states.pop_back();
    if (states.empty()) aggregate_blocks.pop_back();
    return;
  }
}

bool VectorizedAggregateIterator::HashArena::Append(std::string_view key, size_t aggregate_count) {
  if (!Utils::Allocation([&] { groups.emplace_back(&memory); })) return false;

  auto &group = groups.back();
  bool long_key{false};
  if (!Utils::Allocation([&] {
        if (key.size() > sizeof(group.key.bytes)) {
          long_keys.emplace_back(key);
          group.key.external = long_keys.back().data();
          long_key = true;
        } else if (!key.empty()) {
          std::memcpy(group.key.bytes, key.data(), key.size());
        }

        group.key.length = key.size();
      })) {
    if (long_key) long_keys.pop_back();

    groups.pop_back();
    return false;
  }

  if (aggregate_count != 0) {
    HashAggregateState *states = AppendAggregates(aggregate_count);
    if (states == nullptr) {
      if (long_key) long_keys.pop_back();

      groups.pop_back();
      return false;
    }

    group.aggregates = {states, aggregate_count};
  }

  return true;
}

void VectorizedAggregateIterator::HashArena::PopLast() {
  if (groups.empty()) return;

  auto &group = groups.back();
  if (group.key.size() > sizeof(group.key.bytes)) long_keys.pop_back();

  if (group.representative_row.length == RowImage::kExternal && !row_image_blocks.empty()) {
    auto &block = row_image_blocks.back().data;
    const auto *end = block.data() + row_image_used;
    const auto *external = group.representative_row.external;
    if (external + group.representative_row.external_length == end)
      row_image_used -= group.representative_row.external_length;
  }

  if (!group.aggregates.empty()) PopAggregates(group.aggregates.size());

  groups.pop_back();
}

bool VectorizedAggregateIterator::HashArena::Publish(uint64_t hash, size_t group) {
  if (group >= UINT32_MAX) return false;

  const auto insert = [](auto &slots, uint64_t h, size_t id) {
    const size_t mask = slots.size() - 1;
    size_t pos = h & mask;
    while (slots[pos]) pos = (pos + 1) & mask;

    slots[pos] = (h & 0xffffffff00000000ULL) | (id + 1);
  };

  if (index.empty() || group + 1 > index.size() - index.size() / 4) {
    if (index.size() > index.max_size() / 2) return false;

    std::pmr::vector<uint64_t> next(&memory);
    if (!Utils::Allocation([&] { next.resize(std::max<size_t>(16, 2 * index.size())); })) return false;

    for (size_t i = 0; i < group; ++i) {
      const auto &key = groups[i].key;
      insert(next, XXH64(key.data(), key.size(), 0), i);
    }

    index.swap(next);
  }

  insert(index, hash, group);
  return true;
}

int VectorizedAggregateIterator::FindHashGroup(uint64_t hash, std::string_view key, size_t *group_index) {
  *group_index = kInvalidGroupIndex;
  const auto &slots = m_hash_arena->index;
  if (slots.empty()) return SHANNON_SUCCESS;

  const size_t mask = slots.size() - 1;
  for (size_t pos = hash & mask; slots[pos]; pos = (pos + 1) & mask) {
    ++m_stats.hash_probes;
    const uint64_t slot = slots[pos];
    if ((slot ^ hash) >> 32) continue;

    const size_t id = static_cast<uint32_t>(slot) - 1;
    const auto &stored = m_hash_arena->groups[id].key;

    if (std::string_view(stored.data(), stored.size()) == key) {
      *group_index = id;
      return SHANNON_SUCCESS;
    }

    ++m_stats.hash_collisions;
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::CaptureRepresentativeRow(GroupState *group, size_t packed_row_capacity) {
  // Fixed projections fit directly in the group slot. Use the same SQL
  // packing routine as the spill path, without staging a second row image.
  auto &image = group->representative_row;
  if (packed_row_capacity && packed_row_capacity <= sizeof(image.bytes) && !m_tables.has_blob_column()) {
    image.length = static_cast<uint8_t>(pack_rows::StoreFromTableBuffersRaw(m_tables, image.bytes) - image.bytes);
    return SHANNON_SUCCESS;
  }
  String &representative = m_hash_representative_scratch;
  const size_t capacity = packed_row_capacity != 0 ? packed_row_capacity : ComputeRowSizeUpperBound(m_tables);
  if (!PrepareBudgetedString(&representative, &m_hash_representative_storage, capacity))
    return HashMemoryLimitExceeded();

  if (StoreFromTableBuffers(m_tables, &representative)) return kFatalError;

  const auto *begin = pointer_cast<const uchar *>(representative.ptr());
  if (!m_hash_arena->StoreRowImage(group->representative_row, {begin, representative.length()}))
    return HashMemoryLimitExceeded();

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::InsertHashGroup(std::string_view key, uint64_t hash, size_t packed_row_capacity,
                                                 uint64_t input_ordinal, size_t *group_index) {
  const size_t index = m_hash_arena->groups.size();
  const size_t states = m_hash_arena->shared_sum ? 1 : m_vectorizer.aggregate_infos.size();
  if (!m_hash_arena->Append(key, states)) return HashMemoryLimitExceeded();

  GroupState &group = m_hash_arena->groups.back();
  const auto undo = [&] { m_hash_arena->PopLast(); };
  group.first_ordinal = input_ordinal;

  const int captured = CaptureRepresentativeRow(&group, packed_row_capacity);
  if (captured != SHANNON_SUCCESS) {
    undo();
    return captured;
  }

  const size_t order_start = m_hash_arena->order_data.size();
  if (CaptureHashGroupOrderValues(&group)) {
    m_hash_arena->order_data.resize(order_start);
    undo();
    return HashMemoryLimitExceeded();
  }

  if (!m_hash_arena->Publish(hash, index)) {
    m_hash_arena->order_data.resize(order_start);
    undo();
    return HashMemoryLimitExceeded();
  }

  *group_index = index;
  return SHANNON_SUCCESS;
}

void VectorizedAggregateIterator::RemoveHashGroup(uint64_t hash, size_t group_index) {
  // This insertion is always the most recent, so clearing its terminal
  // slot cannot break another key's probe sequence.
  auto &slots = m_hash_arena->index;
  const size_t mask = slots.size() - 1;
  size_t pos = hash & mask;
  while (static_cast<uint32_t>(slots[pos]) != group_index + 1) pos = (pos + 1) & mask;

  slots[pos] = 0;
  m_hash_arena->PopLast();
}

int VectorizedAggregateIterator::ConsumeHashRow(size_t packed_row_capacity, uint64_t input_ordinal) {
  if (m_hash_arena == nullptr) return kFatalError;

  std::pmr::string &key = m_hash_key_scratch;
  if (BuildHashGroupKey(&key)) return kFatalError;

  const uint64_t hash = XXH64(key.data(), key.size(), 0);
  size_t group_index{kInvalidGroupIndex};
  if (const int found = FindHashGroup(hash, key, &group_index); found != SHANNON_SUCCESS) return found;

  if (group_index == kInvalidGroupIndex) {
    // The input row is still in the table buffers, so it becomes the representative.
    const int inserted = InsertHashGroup(key, hash, packed_row_capacity, input_ordinal, &group_index);
    if (inserted != SHANNON_SUCCESS) return inserted;

    const int updated = UpdateHashGroup(&m_hash_arena->groups[group_index]);
    if (updated != SHANNON_SUCCESS) RemoveHashGroup(hash, group_index);
    return updated;
  }

  GroupState &existing = m_hash_arena->groups[group_index];
  if (input_ordinal < existing.first_ordinal) {
    const int adopted = AdoptEarlierRepresentative(&existing, input_ordinal);
    if (adopted != SHANNON_SUCCESS) return adopted;
  }

  return UpdateHashGroup(&existing);
}

int VectorizedAggregateIterator::AdoptEarlierRepresentative(GroupState *group, uint64_t input_ordinal) {
  if (group == nullptr) return 1;

  // The row image of the current input row is already in the table buffers;
  // only the earliest row may supply a collation-equal group's value.
  String &representative = m_hash_representative_scratch;
  if (!PrepareBudgetedString(&representative, &m_hash_representative_storage,
                             std::max(ComputeRowSizeUpperBound(m_tables), group->representative_row.size())))
    return HashMemoryLimitExceeded();

  if (StoreFromTableBuffers(m_tables, &representative)) return 1;

  const auto *begin = pointer_cast<const uchar *>(representative.ptr());
  if (!m_hash_arena->StoreRowImage(group->representative_row, {begin, representative.length()}))
    return HashMemoryLimitExceeded();

  group->first_ordinal = input_ordinal;
  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ConsumeHashBatchRow(size_t row_idx, size_t packed_row_capacity, uint64_t input_ordinal,
                                                     uint32_t *cache_entry) {
  if (m_hash_arena == nullptr) return kFatalError;

  uint64_t code{0};
  bool have_code = !m_dict_code_cache_disabled && m_cache_dictionary_group_codes;
  if (have_code) {
    for (const GroupKeyField &field : m_group_key_fields) {
      const ColumnChunk &chunk = m_batch_col_chunks[field.chunk_idx];
      if (!chunk.valid() || row_idx >= chunk.size()) return kFatalError;

      if (chunk.nullable_fast(row_idx)) {
        have_code = false;
        break;
      }

      uint32_t component;
      std::memcpy(&component, chunk.data_fast(row_idx), sizeof(component));
      code = (code << 32) | component;
    }
  }

  if (have_code) {
    const auto cached = m_hash_arena->code_index.find(code);
    if (cached != m_hash_arena->code_index.end()) {
      if (cached->second >= m_hash_arena->groups.size()) return kFatalError;

      GroupState &cached_group = m_hash_arena->groups[cached->second];

      if (input_ordinal < cached_group.first_ordinal) {
        if (RestoreHashBatchRow(row_idx)) return kFatalError;

        const int adopted = AdoptEarlierRepresentative(&cached_group, input_ordinal);
        if (adopted != SHANNON_SUCCESS) return adopted;
      }

      ++m_stats.dict_code_cache_hits;
      const int updated = UpdateHashGroupFromBatch(cached_group.aggregates.data(), row_idx);
      if (updated != SHANNON_SUCCESS) return updated;

      ++m_stats.hash_batch_direct_rows;
      return SHANNON_SUCCESS;
    }

    ++m_stats.dict_code_cache_misses;
    if (m_stats.dict_code_cache_misses >= SHANNON_KB &&
        m_stats.dict_code_cache_hits < m_stats.dict_code_cache_misses / kDictionaryCacheHitDenominator) {
      // A unique-code column never hits; drop the cache after the sample proves it.
      decltype(m_hash_arena->code_index) empty(&m_hash_arena->memory);
      m_hash_arena->code_index.swap(empty);
      m_dict_code_cache_disabled = true;
    }
  }

  std::pmr::string &key = m_hash_key_scratch;
  std::string_view key_view;
  uint64_t hash{0};
  char inline_key[32];
  size_t inline_key_len{0};
  bool inline_ready{false};
  if (!m_group_key_fields.empty() && m_group_key_fields.size() <= 2) {
    inline_ready = true;
    for (const GroupKeyField &gk : m_group_key_fields) {
      if (gk.encoding != GroupKeyField::Encoding::kInt32 && gk.encoding != GroupKeyField::Encoding::kInt64) {
        inline_ready = false;
        break;
      }

      const ColumnChunk &chunk = m_batch_col_chunks[gk.chunk_idx];
      if (!chunk.valid() || row_idx >= chunk.size() || chunk.nullable_fast(row_idx)) {
        inline_ready = false;
        break;
      }

      if (inline_key_len + 2 + sizeof(int64_t) > sizeof(inline_key)) {
        inline_ready = false;
        break;
      }

      const char marker{0};
      const uint8_t tag = static_cast<uint8_t>(gk.type);
      int64_t value{0};
      if (gk.encoding == GroupKeyField::Encoding::kInt32) {
        int32_t raw{0};
        std::memcpy(&raw, chunk.data_fast(row_idx), sizeof(raw));
        value = raw;
      } else {
        std::memcpy(&value, chunk.data_fast(row_idx), sizeof(value));
      }

      std::memcpy(inline_key + inline_key_len, &marker, sizeof(marker));
      inline_key_len += sizeof(marker);
      std::memcpy(inline_key + inline_key_len, &tag, sizeof(tag));
      inline_key_len += sizeof(tag);
      std::memcpy(inline_key + inline_key_len, &value, sizeof(value));
      inline_key_len += sizeof(value);
    }
  }

  if (inline_ready) {
    key_view = std::string_view(inline_key, inline_key_len);
    hash = XXH64(key_view.data(), key_view.size(), 0);
  } else {
    // Re-evaluate warning-producing inputs on every occurrence.
    const auto conditions = cache_entry ? thd()->get_stmt_da()->current_statement_cond_count() : 0;
    if (BuildHashGroupKeyFromBatch(row_idx, &key)) return kFatalError;
    if (cache_entry && thd()->get_stmt_da()->current_statement_cond_count() != conditions) cache_entry = nullptr;

    key_view = std::string_view(key.data(), key.size());
    hash = XXH64(key_view.data(), key_view.size(), 0);
  }

  size_t group_index{kInvalidGroupIndex};
  if (const int found = FindHashGroup(hash, key_view, &group_index); found != SHANNON_SUCCESS) return found;

  const uint64_t *code_slot = have_code && !m_dict_code_cache_disabled ? &code : nullptr;

  if (group_index == kInvalidGroupIndex) {
    // Only a new group needs a row image; existing groups stay columnar.
    if (RestoreHashBatchRow(row_idx, have_code ? m_group_key_fields[0].field : nullptr)) return kFatalError;

    ++m_stats.hash_row_materializations;
    ++m_stats.hash_new_group_materializations;

#ifndef NDEBUG
    {
      // The batch and row encoders must produce identical keys.
      std::pmr::string row_built_key(&m_aux_memory);
      ut_a(!BuildHashGroupKey(&row_built_key));
      ut_a(std::string_view(row_built_key) == key_view);
    }
#endif

    const int inserted = InsertHashGroup(key_view, hash, packed_row_capacity, input_ordinal, &group_index);
    if (inserted != SHANNON_SUCCESS) return inserted;

    const int updated =
        UpdateHashGroupFromBatch(m_hash_arena->groups[group_index].aggregates.data(), row_idx, group_index, code_slot);
    if (updated != SHANNON_SUCCESS) {
      RemoveHashGroup(hash, group_index);
      return updated;
    }

    if (cache_entry && group_index < UINT32_MAX) *cache_entry = static_cast<uint32_t>(group_index);
    ++m_stats.hash_batch_direct_rows;
    return SHANNON_SUCCESS;
  }

  GroupState &existing = m_hash_arena->groups[group_index];
  if (input_ordinal < existing.first_ordinal) {
    if (RestoreHashBatchRow(row_idx)) return kFatalError;

    const int adopted = AdoptEarlierRepresentative(&existing, input_ordinal);
    if (adopted != SHANNON_SUCCESS) return adopted;
  }

  const int updated = UpdateHashGroupFromBatch(existing.aggregates.data(), row_idx, group_index, code_slot);
  if (updated != SHANNON_SUCCESS) return updated;

  if (cache_entry && group_index < UINT32_MAX) *cache_entry = static_cast<uint32_t>(group_index);
  ++m_stats.hash_batch_direct_rows;
  return SHANNON_SUCCESS;
}

// Restore every projected field, not just GROUP BY and aggregate arguments,
// because functional dependency may expose other columns of the same row.
// set_null_row() is sticky, so clear it before restoring anything.
bool VectorizedAggregateIterator::RestoreHashBatchRow(size_t row_idx, Field *already_restored) {
  for (const auto &table : m_tables.tables()) {
    if (table.table->null_row) table.table->reset_null_row();
  }

  for (size_t i = 0; i < m_source_batch_columns; ++i) {
    const auto &chunk = m_batch_col_chunks[i];
    Field *field = chunk.source_field();
    if (!field || field == already_restored) continue;
    if (Utils::Util::is_off_page(field) || RestoreFieldFromChunk(field, chunk, row_idx)) return true;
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

  const bool null = chunk.nullable_fast(row_idx);
  return RestoreFieldFromSlot(field, null ? nullptr : chunk.data_fast(row_idx), chunk.width(), null);
}

bool VectorizedAggregateIterator::RestoreFieldFromSlot(Field *field, const uchar *data, size_t width, bool null) {
  if (null) {
    if (field->is_nullable()) {
      field->set_null();
    } else if (field->table != nullptr) {
      // A NULL in a NOT NULL column (outer join) lives in the table's null_row flag.
      field->table->set_null_row();
    }

    return false;
  }

  field->set_notnull();
  const enum_field_types field_type = field->type();
  if (field_type == MYSQL_TYPE_LONG && width == sizeof(int32_t) && field->pack_length() == sizeof(int32_t) &&
      field->table != nullptr && field->table->s != nullptr && field->table->s->db_low_byte_first) {
    int32_t value;
    std::memcpy(&value, data, sizeof(value));
    std::memcpy(field->field_ptr(), &value, sizeof(value));
    m_stats.bytes_copied += width;
    return false;
  }

  if (Utils::Util::is_string(field_type)) {
    auto it = m_batch_dictionaries.find(field);
    if (it == m_batch_dictionaries.end() || width != sizeof(uint32_t)) return true;

    uint32_t code{0};
    std::memcpy(&code, data, sizeof(code));
    auto *dict = it->second.get();
    const auto decoded = DecodeDictionaryValue(*dict, code, m_dictionary_decode_scratch, field->field_length + 1);
    if (!decoded.data()) return AllocationError("Rapid could not decode an aggregate column value");
    // Field_varstring::store() asserts that its TABLE write bitmap contains
    // this field. Aggregation normally reads the field, so grant the same
    // temporary write access used by the table-scan row adapter.
    Utils::ColumnMapGuard write_guard(field->table, Utils::ColumnMapGuard::TYPE::WRITE);
    field->store(decoded.data(), decoded.size(), field->charset());
    m_stats.bytes_copied += sizeof(code);
    return false;
  }

  if (!Utils::Decimal::StoreSlotToField(field, data, width)) return true;
  m_stats.bytes_copied += width;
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
  // Scalar keys restore only the fields their expressions reference, then run
  // make_sortkey(); ResolveGroupKeyFields() bound exactly that set.
  if (m_scalar_keys) return m_group_key_fields_resolved;

  for (const Cached_item &cached : m_join->group_fields) {
    Item *item = cached.get_item();
    if (item == nullptr || item->type() != Item::FIELD_ITEM) return false;

    Field *field = down_cast<Item_field *>(item)->field;
    if (field == nullptr) return false;

    if (!IsBatchGroupKeyFieldType(field->type()) && !m_cache_dictionary_group_codes) return false;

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
  // Scalar keys size their buffer from the Filesort descriptor in
  // BuildHashGroupKey(); the caller must not pre-reserve a raw concatenation.
  if (m_scalar_keys) return false;

  size_t bytes{0};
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
  ut_a(key == &m_hash_key_scratch);

  // make_sortkey() evaluates the expression against TABLE buffers, so restore
  // the referenced fields from this batch row first, then use the scalar path.
  if (m_scalar_keys) return RestoreGroupKeyField(row_idx) || BuildHashGroupKey(key);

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
  if (m_scalar_keys) {
    auto &param = m_scalar_keys->m_sort_param;
    // Leave room to distinguish a full variable-length weight string from
    // truncation. Grow on demand for expressions with unbounded metadata.
    const size_t bound = static_cast<size_t>(param.max_compare_length()) + 2;
    size_t capacity = std::min(bound, std::max<size_t>(key->capacity(), 256));
    for (;;) {
      if (!Utils::Reserve(*key, capacity)) return AllocationError("Rapid aggregate expression key allocation failed");

      key->resize(capacity);
      const uint length = param.make_sortkey(pointer_cast<uchar *>(key->data()), capacity, m_scalar_keys->tables);
      if (thd()->is_error()) return true;

      if (length != UINT_MAX) {
        key->resize(length);
        return false;
      }

      if (capacity == bound) return AllocationError("Rapid aggregate expression key exceeds its declared length");
      capacity = std::min(bound, capacity * 2);
    }
  }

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

void VectorizedAggregateIterator::ResolveHashOutputOrderFields() {
  m_hash_output_fields.clear();
  for (ORDER *order = m_hash_output_order; order != nullptr; order = order->next) {
    HashOutputOrderField out;
    if (order->item != nullptr && *order->item != nullptr) {
      Item *item = (*order->item)->real_item();
      if (item != nullptr && item->type() == Item::FIELD_ITEM) {
        out.field = down_cast<Item_field *>(item)->field;
        out.bytes = out.field != nullptr ? out.field->pack_length() : 0;
      }
    }

    out.desc = order->direction == ORDER_DESC;
    m_hash_output_fields.push_back(out);
  }
}

bool VectorizedAggregateIterator::CaptureHashGroupOrderValues(GroupState *group) {
  group->order_offset = SIZE_MAX;
  group->order_count = 0;
  if (m_scalar_keys || m_hash_output_order == nullptr) return false;

  if (group == nullptr || m_hash_arena == nullptr) return true;

  if (m_hash_output_fields.empty()) ResolveHashOutputOrderFields();

  size_t count{0};
  size_t total{0};
  for (const HashOutputOrderField &out : m_hash_output_fields) {
    if (out.field == nullptr) return true;

    const bool is_null = out.field->is_null();
    if (total > SIZE_MAX - out.bytes - 1) return true;

    total += 1 + (is_null ? 0 : out.bytes);
    ++count;
  }

  if (count == 0) return false;

  const size_t start = m_hash_arena->order_data.size();
  if (!ShannonBase::Utils::Allocation([&] { m_hash_arena->order_data.resize(start + total); })) return true;
  uchar *data = m_hash_arena->order_data.data() + start;
  size_t pos{0};
  for (const HashOutputOrderField &out : m_hash_output_fields) {
    const bool is_null = out.field->is_null();
    data[pos++] = is_null ? 1 : 0;
    if (!is_null) {
      std::memcpy(data + pos, out.field->field_ptr(), out.bytes);
      pos += out.bytes;
    }
  }

  group->order_offset = start;
  group->order_count = static_cast<uint32_t>(count);
  return false;
}

bool VectorizedAggregateIterator::AppendGroupOrderValues(GroupState *group,
                                                         const std::pmr::vector<SpillOrderValue> &values) {
  group->order_offset = SIZE_MAX;
  group->order_count = 0;
  if (values.empty()) return false;

  if (m_hash_arena == nullptr) return true;

  size_t total{0};
  for (const SpillOrderValue &value : values) {
    if (total > SIZE_MAX - value.data.size() - 1) return true;

    total += 1 + (value.is_null ? 0 : value.data.size());
  }

  const size_t start = m_hash_arena->order_data.size();
  if (!ShannonBase::Utils::Allocation([&] { m_hash_arena->order_data.resize(start + total); })) return true;
  uchar *data = m_hash_arena->order_data.data() + start;
  size_t pos{0};
  for (const SpillOrderValue &value : values) {
    data[pos++] = value.is_null ? 1 : 0;
    if (!value.is_null) {
      if (!value.data.empty()) std::memcpy(data + pos, value.data.data(), value.data.size());
      pos += value.data.size();
    }
  }

  group->order_offset = start;
  group->order_count = static_cast<uint32_t>(values.size());
  return false;
}

void VectorizedAggregateIterator::SortHashGroupsForOutput() {
  if ((!m_hash_output_order && !m_parallel_output) || m_hash_arena == nullptr || m_hash_arena->groups.size() < 2) {
    return;
  }

  if (!m_scalar_keys && m_hash_output_order && m_hash_output_fields.empty()) ResolveHashOutputOrderFields();

  auto &groups = m_hash_arena->groups;
  const uchar *order_data = m_hash_arena->order_data.data();
  const bool ordered = m_hash_output_order != nullptr;

  // std::sort, not stable_sort: it must not allocate outside the arena.
  // The canonical key breaks ORDER BY ties deterministically.
  std::sort(groups.begin(), groups.end(), [this, order_data, ordered](const GroupState &left, const GroupState &right) {
    if (!ordered && left.first_ordinal != right.first_ordinal) return left.first_ordinal < right.first_ordinal;

    if (ordered && left.order_offset != SIZE_MAX && right.order_offset != SIZE_MAX &&
        m_hash_output_fields.size() == left.order_count && left.order_count == right.order_count) {
      size_t loff = left.order_offset, roff = right.order_offset;
      for (const HashOutputOrderField &out : m_hash_output_fields) {
        const bool lnull = order_data[loff++] != 0;
        const bool rnull = order_data[roff++] != 0;
        int cmp{0};
        if (lnull != rnull) {
          cmp = lnull ? -1 : 1;
        } else if (!lnull) {
          cmp = out.field->cmp(order_data + loff, order_data + roff);
          loff += out.bytes;
          roff += out.bytes;
        }

        if (cmp == 0) continue;

        return out.desc ? cmp > 0 : cmp < 0;
      }
    }

    return GroupKeyLess({left.key.data(), left.key.size()}, {right.key.data(), right.key.size()});
  });
}

int VectorizedAggregateIterator::UpdateHashGroup(GroupState *group) {
  // The current row is in the table buffers, so derive expression aggregates first.
  if (EvaluateExpressionFields()) return kFatalError;

  const size_t aggregate_count = m_vectorizer.aggregate_infos.size();

  // Reserve the variable-size states before changing any aggregate, so a refusal
  // can spill and replay the row without snapshotting the group.
  for (size_t index = 0; index < aggregate_count; ++index) {
    const auto &info = m_vectorizer.aggregate_infos[index];
    const bool is_extremum = info.type == Item_sum::MIN_FUNC || info.type == Item_sum::MAX_FUNC;
    if (!is_extremum || info.source_field == nullptr || info.source_field->is_null()) continue;

    if (!ShannonBase::Utils::Reserve(group->aggregates[index].extremum, info.source_field->pack_length()))
      return HashMemoryLimitExceeded();
  }

  for (size_t index = 0; index < aggregate_count; ++index) {
    const auto &info = m_vectorizer.aggregate_infos[index];
    HashAggregateState &state = group->aggregates[index];
    Field *field = info.source_field;
    const bool is_null = field != nullptr && field->is_null();

    // COUNT(*) and COUNT(field) both count every row except NULL arguments.
    if (info.type == Item_sum::COUNT_FUNC) {
      if (field == nullptr || !is_null) ++state.count;
      continue;
    }

    if (is_null) continue;

    if (info.type == Item_sum::MIN_FUNC || info.type == Item_sum::MAX_FUNC) {
      state.extremum_code = UINT32_MAX;
      state.extremum_scaled_valid = false;

      const uchar *value = field->field_ptr();
      const size_t bytes = field->pack_length();
      if (!state.has_value) {
        state.extremum.assign(value, value + bytes);
        state.has_value = true;
        continue;
      }

      const int cmp = field->cmp(value, state.extremum.data());
      const bool better = info.type == Item_sum::MIN_FUNC ? cmp < 0 : cmp > 0;
      if (better) state.extremum.assign(value, value + bytes);
      continue;
    }

    // SUM/AVG keep the exact value; the count of non-NULL rows is tracked too.
    state.has_value = true;
    ++state.count;

    switch (field->type()) {
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_LONGLONG:
      case MYSQL_TYPE_NEWDECIMAL: {
        my_decimal value;
        field->val_decimal(&value);
        if (state.AddDecimalValue(value)) return kFatalError;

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

  return SHANNON_SUCCESS;
}

bool VectorizedAggregateIterator::ValidateBatchAggregateAccess(size_t rows, size_t max_row) const {
  if (rows == 0) return true;

  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.source_field == nullptr) continue;

    if (info.value_expr != nullptr && info.expression_batch_ready) continue;

    if (info.batch_chunk_idx == kInvalidChunkIndex || info.batch_chunk_idx >= m_batch_col_chunks.size()) return false;

    const ColumnChunk &chunk = m_batch_col_chunks[info.batch_chunk_idx];
    if (!chunk.valid() || chunk.size() <= max_row) return false;
  }

  return true;
}

int VectorizedAggregateIterator::UpdateHashGroupFromBatch(HashAggregateState *aggregates, size_t row_idx,
                                                          size_t group_index, const uint64_t *code) {
  if (aggregates == nullptr) return kFatalError;

  const size_t aggregate_count = m_hash_arena->shared_sum ? 1 : m_vectorizer.aggregate_infos.size();

  // Extremum buffers grow before any aggregate state changes.
  if (m_has_extremum) {
    for (size_t index = 0; index < aggregate_count; ++index) {
      const auto &info = m_vectorizer.aggregate_infos[index];
      const bool is_extremum = info.type == Item_sum::MIN_FUNC || info.type == Item_sum::MAX_FUNC;
      if (!is_extremum || info.source_field == nullptr) continue;

      const ColumnChunk &chunk = m_batch_col_chunks[info.batch_chunk_idx];
      if (chunk.nullable_fast(row_idx)) continue;

      if (!ShannonBase::Utils::Reserve(aggregates[index].extremum, info.source_field->pack_length()))
        return HashMemoryLimitExceeded();
    }
  }

  // Charge the optional code lookup to the arena before any state change.
  if (code != nullptr && group_index != SIZE_MAX &&
      m_hash_arena->code_index.size() < m_hash_memory_limit / kCodeIndexBytesPerEntry &&
      !ShannonBase::Utils::Emplace(m_hash_arena->code_index, *code, group_index)) {
    return HashMemoryLimitExceeded();
  }

  auto add_decimal = [&](HashAggregateState *state, const my_decimal &value) -> bool {
    ++m_stats.hash_scalar_decimal_values;
    state->decimal_value = true;
    return state->AddDecimalValue(value);
  };

  for (size_t index = 0; index < aggregate_count; ++index) {
    const auto &info = m_vectorizer.aggregate_infos[index];
    HashAggregateState &state = aggregates[index];
    Field *field = info.source_field;

    if (field == nullptr) {
      if (info.type == Item_sum::COUNT_FUNC) {
        ++state.count;
        continue;
      }

      return kFatalError;
    }

    const bool use_expression = info.value_expr != nullptr && info.expression_batch_ready;
    const ColumnChunk *chunk_ptr{nullptr};
    bool is_null{false};
    int128_t expression_value{0};
    unsigned expression_scale{0};
    if (use_expression) {
      is_null = info.expression_nulls[row_idx] != 0;
      expression_value = info.expression_values[row_idx];
      expression_scale = info.expression_scale;
    } else {
      chunk_ptr = &m_batch_col_chunks[info.batch_chunk_idx];
      is_null = chunk_ptr->nullable_fast(row_idx);
    }

    if (info.type == Item_sum::COUNT_FUNC) {
      if (!is_null) ++state.count;
      continue;
    }

    if (is_null) continue;

    if (info.type == Item_sum::MIN_FUNC || info.type == Item_sum::MAX_FUNC) {
      const ColumnChunk &chunk = *chunk_ptr;
      // Dictionary codes compare by rank, which avoids materialising the field.
      uint32_t dict_code{UINT32_MAX};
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

      int64_t scaled_value{0};
      bool fast_decimal{false};
      if (!use_expression && field->type() == MYSQL_TYPE_NEWDECIMAL && info.decimal_width != 0 &&
          chunk.width() == info.decimal_width) {
        fast_decimal = Utils::Decimal::Load64(chunk.data_fast(row_idx), info.decimal_width, &scaled_value);
      }
      if (fast_decimal) {
        if (state.has_value && !state.extremum_scaled_valid) {
          const auto *decimal_field = down_cast<const Field_new_decimal *>(field);
          int128_t cached{0};
          if (state.extremum.size() == field->pack_length() &&
              Utils::Decimal::DecodePackedToScaled(state.extremum.data(), state.extremum.size(),
                                                   decimal_field->precision, decimal_field->decimals(), &cached) &&
              cached >= std::numeric_limits<int64_t>::min() && cached <= std::numeric_limits<int64_t>::max()) {
            state.extremum_scaled = static_cast<int64_t>(cached);
            state.extremum_scaled_valid = true;
          }
        }
        if (!state.has_value || state.extremum_scaled_valid) {
          if (state.has_value) {
            const bool better = info.type == Item_sum::MIN_FUNC ? scaled_value < state.extremum_scaled
                                                                : scaled_value > state.extremum_scaled;
            if (!better) continue;
          }

          if (RestoreBatchField(field, row_idx)) return kFatalError;

          const size_t bytes = field->pack_length();
          state.extremum.assign(field->field_ptr(), field->field_ptr() + bytes);
          state.extremum_scaled = scaled_value;
          state.extremum_scaled_valid = true;
          state.extremum_code = dict_code;
          state.has_value = true;
          continue;
        }
        // Fall back to the native compare if the cached extremum could not be decoded.
        if (RestoreBatchField(field, row_idx)) return kFatalError;

        const size_t bytes = field->pack_length();
        const int cmp = field->cmp(field->field_ptr(), state.extremum.data());
        const bool better = info.type == Item_sum::MIN_FUNC ? cmp < 0 : cmp > 0;
        if (!better) continue;

        state.extremum.assign(field->field_ptr(), field->field_ptr() + bytes);
        state.extremum_scaled = scaled_value;
        state.extremum_scaled_valid = true;
        state.extremum_code = dict_code;
        continue;
      }

      // The chunk holds IMCS-normalized bytes, so convert this one field first.
      if (RestoreBatchField(field, row_idx)) return kFatalError;

      const size_t bytes = field->pack_length();
      const uchar *value = field->field_ptr();
      if (!state.has_value) {
        state.extremum.assign(value, value + bytes);
        state.extremum_scaled_valid = false;
        state.extremum_code = dict_code;
        state.has_value = true;
        continue;
      }

      const int cmp = field->cmp(value, state.extremum.data());
      const bool better = info.type == Item_sum::MIN_FUNC ? cmp < 0 : cmp > 0;
      if (!better) continue;

      state.extremum.assign(value, value + bytes);
      state.extremum_scaled_valid = false;
      state.extremum_code = dict_code;
      continue;
    }

    // SUM/AVG accumulate the same way; AVG gets the count from the branch above.
    state.has_value = true;
    ++state.count;

    if (use_expression) {
      if (!m_scaled_aggregate) return kFatalError;

      if (state.AddDecimalScaled(expression_value, expression_scale)) return kFatalError;

      state.decimal_value = true;
      ++m_stats.hash_scaled_values;
      continue;
    }

    const ColumnChunk &chunk = *chunk_ptr;
    switch (field->type()) {
      case MYSQL_TYPE_LONG: {
        if (field->is_unsigned() || chunk.width() != sizeof(int32_t)) return kFatalError;

        int32_t value;
        std::memcpy(&value, chunk.data_fast(row_idx), sizeof(value));

        if (m_scaled_aggregate) {
          if (state.AddDecimalScaled(value, 0)) return kFatalError;

          state.decimal_value = true;
          ++m_stats.hash_scaled_values;
          break;
        }

        my_decimal decimal;
        longlong2decimal(static_cast<longlong>(value), &decimal);
        if (add_decimal(&state, decimal)) return kFatalError;
      } break;
      case MYSQL_TYPE_LONGLONG: {
        if (field->is_unsigned() || chunk.width() != sizeof(int64_t)) return kFatalError;

        int64_t value;
        std::memcpy(&value, chunk.data_fast(row_idx), sizeof(value));

        if (m_scaled_aggregate) {
          if (state.AddDecimalScaled(value, 0)) return kFatalError;

          state.decimal_value = true;
          ++m_stats.hash_scaled_values;
          break;
        }

        my_decimal decimal;
        longlong2decimal(static_cast<longlong>(value), &decimal);
        if (add_decimal(&state, decimal)) return kFatalError;
      } break;
      case MYSQL_TYPE_NEWDECIMAL: {
        int128_t scaled{0};
        if (m_scaled_aggregate && Utils::Decimal::DecodeSlot(field, chunk.data_fast(row_idx), chunk.width(), &scaled)) {
          if (state.AddDecimalScaled(scaled, field->decimals())) return kFatalError;

          state.decimal_value = true;
          ++m_stats.hash_scaled_values;
          break;
        }
        // Precision > 38 keeps the packed MySQL image; DecodeSlot above handles it.

        // Synthetic expression fields are not in the table field map, but their
        // chunk is already resolved, so decode this one field directly.
        if (RestoreFieldFromChunk(field, chunk, row_idx)) return kFatalError;

        my_decimal value;
        field->val_decimal(&value);
        if (add_decimal(&state, value)) return kFatalError;
      } break;
      case MYSQL_TYPE_FLOAT: {
        if (chunk.width() != sizeof(float)) return kFatalError;

        float value;
        std::memcpy(&value, chunk.data_fast(row_idx), sizeof(value));
        state.real_sum += static_cast<double>(value);
      } break;
      case MYSQL_TYPE_DOUBLE: {
        if (chunk.width() != sizeof(double)) return kFatalError;

        double value;
        std::memcpy(&value, chunk.data_fast(row_idx), sizeof(value));
        state.real_sum += value;
      } break;
      default:
        return kFatalError;
    }
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::MaterializeHashGroup(const GroupState &group) {
  // A global aggregate over a projection with no columns (e.g. COUNT(*))
  // has no representative row to restore; grouped aggregation needs one.
  if (group.representative_row.empty()) {
    if (m_join != nullptr && !m_join->group_fields.is_empty()) return kFatalError;
  } else {
    LoadIntoTableBuffers(m_tables, group.representative_row.data());
  }

  (void)update_item_cache_if_changed(m_join->group_fields);
  SetRollupLevel(m_join->send_group_parts);

  my_decimal total;
  const HashAggregateState *previous = nullptr;
  for (size_t index = 0; index < m_vectorizer.aggregate_infos.size(); ++index) {
    const auto &info = m_vectorizer.aggregate_infos[index];
    const HashAggregateState &state = group.aggregates[m_hash_arena->shared_sum ? 0 : index];

    // SELECT and HAVING can have independent SUM slots for the same
    // expression. Convert equal, exact scaled totals only once per group.
    if (state.decimal_value) {
      if (!previous || state.decimal_wide_sum || previous->decimal_scale != state.decimal_scale ||
          previous->decimal_scaled_sum != state.decimal_scaled_sum) {
        if (!state.decimal_wide_sum && state.decimal_scale <= DECIMAL_MAX_SCALE)
          total = DecimalFromScaledInt128(state.decimal_scaled_sum, state.decimal_scale);
        else if (state.GetDecimalValue(&total))
          return kFatalError;
      }
      previous = state.decimal_wide_sum ? nullptr : &state;
    }

    AccumulatedAggregate accumulated;
    accumulated.count = state.count;
    accumulated.has_value = state.has_value;
    accumulated.decimal_value = state.decimal_value;
    accumulated.real_sum = state.real_sum;
    accumulated.decimal_total = &total;
    accumulated.extremum = state.extremum.data();
    accumulated.extremum_size = state.extremum.size();

    if (EmitAggregateState(info, accumulated) != SHANNON_SUCCESS) return kFatalError;
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessCurrentGroupTraditional() {
  if (m_vectorization_enabled && m_vectorizer.can_vectorize_curr_grp && !m_rollup) return ProcessGroupVectorized();

  return ProcessGroupScalar();
}

int VectorizedAggregateIterator::ReadGroupChunk(bool use_batch, bool do_group_by, size_t *rows_read, bool *is_eof,
                                                bool *next_group_row) {
  *rows_read = 0;
  *is_eof = false;
  *next_group_row = false;

  if (use_batch) {
    if (m_streaming_batch_pos == m_streaming_batch_rows && !m_streaming_batch_eof) {
      if (!EnsureBatchCapacity(m_vectorizer.opt_batch_size)) return kFatalError;

      for (auto &chunk : m_batch_col_chunks) chunk.clear();
      m_streaming_batch_pos = m_streaming_batch_rows = 0;

      const int err = ReadSourceBatch(m_streaming_batch_rows, false);
      m_streaming_batch_eof = (err == HA_ERR_END_OF_FILE);
      if (err != 0 && !m_streaming_batch_eof) return kFatalError;

      // Counts newly read rows only; a retained group tail is not new input.
      RAPID_COUNT(query_vectorized_aggregate_batch_rows_total, m_streaming_batch_rows);
    }

    *rows_read = m_streaming_batch_rows - m_streaming_batch_pos;
    *is_eof = m_streaming_batch_eof;
    return SHANNON_SUCCESS;
  }

  m_vectorizer.current_batch.clear();

  for (;;) {
    const int err = m_source->Read();
    if (err == SHANNON_EOF) {
      *is_eof = true;
      break;
    }

    if (err == 1) return kFatalError;

    // The row is still in table->field: snapshot it now, before the flush below
    // reuses the aggregate-source fields.
    if (do_group_by && update_item_cache_if_changed(m_join->group_fields) >= 0) {
      *next_group_row = true;
      if (SaveNextGroupRow()) return kFatalError;

      break;
    }

    if (AppendCurrentRowToChunks()) return kFatalError;

    ++*rows_read;

    if (m_vectorizer.current_batch.full()) break;
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::FindGroupBoundary(bool use_batch, bool do_group_by, size_t rows_read,
                                                   size_t *boundary) {
  // Default: the whole chunk belongs to the current group.
  *boundary = rows_read;
  if (!use_batch || !do_group_by) return SHANNON_SUCCESS;

  // Inside a retained ordered batch the preceding row belongs to this
  // group. Equal fixed-width keys need no TABLE restore or Cached_item call.
  const bool direct =
      m_group_key_fields_resolved && !m_group_key_fields.empty() &&
      std::all_of(m_group_key_fields.begin(), m_group_key_fields.end(), [](const auto &key) {
        return key.encoding == GroupKeyField::Encoding::kInt32 || key.encoding == GroupKeyField::Encoding::kInt64;
      });
  for (size_t row = 0; row < rows_read; ++row) {
    const size_t pos = m_streaming_batch_pos + row;
    if (direct && pos > 0) {
      bool same{true};
      for (const auto &key : m_group_key_fields) {
        const auto &column = m_batch_col_chunks[key.chunk_idx];
        const bool null = column.nullable_fast(pos);
        if (null != column.nullable_fast(pos - 1) ||
            (!null && std::memcmp(column.data_fast(pos), column.data_fast(pos - 1), key.width))) {
          same = false;
          break;
        }
      }

      if (same) continue;
    }

    if (RestoreGroupKeyField(pos)) return kFatalError;

    if (update_item_cache_if_changed(m_join->group_fields) >= 0) {
      *boundary = row;
      break;
    }
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessGroupRows(bool use_batch, size_t boundary) {
  const auto started = std::chrono::steady_clock::now();

  int result{-1};
  if (use_batch) {
    result = ReduceSingleAggregateRange(m_batch_col_chunks, m_streaming_batch_pos, boundary);
  }

  if (result < 0 && use_batch && m_streaming_batch_pos != 0) {
    // Copy this group's rows once; the unread tail stays in the batch.
    if (m_streaming_group_chunks.empty()) {
      if (!ShannonBase::Utils::Reserve(m_streaming_group_chunks, m_batch_col_chunks.size())) {
        AllocationError("Rapid aggregate streaming descriptors allocation failed");
        return kFatalError;
      }

      for (const auto &chunk : m_batch_col_chunks)
        // Copies normalized source slots, so keep the default normalized width
        // and native-slot encoding instead of taking the explicit-width path.
        m_streaming_group_chunks.emplace_back(chunk.valid() ? chunk.source_field() : nullptr,
                                              chunk.valid() ? boundary : 0, &m_aux_memory);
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
      if (target.capacity() < boundary && !target.grow(std::max(boundary, target.capacity() * 2))) return kFatalError;

      if (!target.append_range_from(source, m_streaming_batch_pos, boundary)) return kFatalError;

      m_stats.bytes_copied += source.count_non_null(m_streaming_batch_pos, boundary) * source.width();
    }

    result = ProcessVectorizedAggregates(m_streaming_group_chunks, boundary);
  } else if (result < 0) {
    result = use_batch ? ProcessVectorizedAggregates(m_batch_col_chunks, boundary) : ProcessVectorizedAggregates();
  }

  if (result != 0) return kFatalError;

  m_stats.total_batches_processed++;
  m_stats.total_rows_vectorized += boundary;
  m_stats.rows_in += boundary;

  const double elapsed_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  m_stats.total_vectorized_time_ms += elapsed_ms;
  m_stats.avg_batch_processing_time_ms =
      m_stats.total_vectorized_time_ms / static_cast<double>(m_stats.total_batches_processed);
  UpdateBatchSizeFromPerformance(elapsed_ms);

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::FinishGroupInput() {
  m_seen_eof = true;
  if (SaveNextGroupRow()) return kFatalError;

  LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_this_grp.ptr()));
  SetRollupLevel(m_join->send_group_parts);
  m_state = DONE_OUTPUTTING_ROWS;
  ++m_stats.rows_out;

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessGroupVectorized(bool include_first) {
  // Batch input fills m_batch_col_chunks in one call, so GROUP BY boundaries are
  // detected afterwards; row input appends one row per Read().
  const bool do_group_by = !m_join->group_fields.is_empty();
  if (!m_batch_chunks_initialized && SetupBatchChunks()) return 1;

  // Batch input also serves STREAMING, but only when every representative row can
  // be rebuilt from the fixed-width batch columns.
  if (!m_vectorizer.batch_use_ready) {
    m_vectorizer.batch_use =
        m_batch_source != nullptr && (!do_group_by || CanUseBatchGrouping()) && CanEvaluateExpressionsFromBatch();
    m_vectorizer.batch_use_ready = true;
  }

  const bool use_batch = m_vectorizer.batch_use;

  if (!include_first) ++m_stats.rows_in;  // Already consumed by reset_and_add().

  for (;;) {
    size_t rows_read{0};
    bool is_eof{false};
    bool next_group_row{false};
    if (ReadGroupChunk(use_batch, do_group_by, &rows_read, &is_eof, &next_group_row) != SHANNON_SUCCESS)
      return kFatalError;

    if (rows_read == 0) {
      if (is_eof) return FinishGroupInput();

      if (next_group_row) {
        LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_this_grp.ptr()));
        m_last_unchanged_grp_item_idx = 0;
        m_state = LAST_ROW_STARTED_NEW_GROUP;
        return SHANNON_SUCCESS;
      }

      continue;  // Nothing consumed and not at EOF; retry.
    }

    size_t boundary{0};
    if (FindGroupBoundary(use_batch, do_group_by, rows_read, &boundary) != SHANNON_SUCCESS) return kFatalError;

    if (include_first) {
      // The boundary search starts after the already cached group key.
      // Include that row exactly once, even for a singleton or split group.
      --m_streaming_batch_pos;
      ++rows_read;
      ++boundary;
      include_first = false;
    }
    if (boundary > 0 && ProcessGroupRows(use_batch, boundary) != SHANNON_SUCCESS) return kFatalError;

    // A boundary inside the chunk means the next group starts at that row.
    if (use_batch ? boundary < rows_read : next_group_row) {
      if (use_batch) {
        const size_t boundary_row = m_streaming_batch_pos + boundary;
        if (RestoreBoundaryRowToTableFields(boundary_row)) return kFatalError;

        if (SaveNextGroupRow()) return kFatalError;

        m_streaming_batch_pos = boundary_row + 1;
      }

      LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_first_row_this_grp.ptr()));
      m_last_unchanged_grp_item_idx = 0;
      m_state = LAST_ROW_STARTED_NEW_GROUP;
      ++m_stats.rows_out;
      return SHANNON_SUCCESS;
    }

    if (use_batch) m_streaming_batch_pos = m_streaming_batch_rows;
    if (is_eof) return FinishGroupInput();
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

    int first_changed_idx{-1};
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

    // COUNT(*)/COUNT(1) have no source field and count the whole batch.
    if (!info.source_field) {
      if (info.type == Item_sum::COUNT_FUNC) down_cast<Item_sum_count *>(info.item)->add_value(row_count);
      continue;
    }

    if (info.batch_chunk_idx == kInvalidChunkIndex || info.batch_chunk_idx >= col_chunks.size() ||
        !col_chunks[info.batch_chunk_idx].valid())
      continue;

    const ColumnChunk &chunk = col_chunks[info.batch_chunk_idx];

    // The producer already reduced the column in storage.
    if (chunk.has_reduction()) {
      if (AddReducedBatch(chunk.reduction(), info) != SHANNON_SUCCESS) return kFatalError;

      continue;
    }

    size_t non_null{0};
    const auto device_count = Dpu::DeviceCount(chunk, row_count, non_null, m_aux_memory);
    if (device_count == Dpu::Status::ERROR) return kFatalError;

    if (device_count == Dpu::Status::UNCLAIMED) non_null = chunk.CountNonNull(row_count);

    switch (info.type) {
      case Item_sum::COUNT_FUNC:
        down_cast<Item_sum_count *>(info.item)->add_value(non_null);
        break;
      case Item_sum::SUM_FUNC: {
        Item_sum_sum *sum_item = down_cast<Item_sum_sum *>(info.item);

        // Replays the batch row by row through aggregator_add().
        auto add_scalar_rows = [&]() -> int {
          for (size_t row = 0; row < row_count; ++row) {
            if (chunk.nullable_fast(row)) {
              info.source_field->set_null();
            } else {
              info.source_field->set_notnull();
              if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(info.source_field) != 0) {
                if (!Utils::Decimal::StoreSlotToField(info.source_field, chunk.data_fast(row), chunk.width()))
                  return kFatalError;
              } else {
                info.source_field->pack(const_cast<uchar *>(info.source_field->data_ptr()), chunk.data_fast(row),
                                        chunk.width());
              }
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

            my_decimal delta = chunk.Sum<my_decimal>(row_count);
            if (m_vectorizer.Sum(sum_item, info.source_field, delta)) return kFatalError;
          } break;
          case MYSQL_TYPE_LONG: {
            if (non_null == 0) break;

            my_decimal delta = chunk.Sum<my_decimal>(row_count);
            if (m_vectorizer.Sum(sum_item, info.source_field, delta)) return kFatalError;
          } break;
          case MYSQL_TYPE_FLOAT:
          case MYSQL_TYPE_DOUBLE:
            if (non_null == 0) break;

            // Floating SUM is order-sensitive in MySQL, so stay row-wise.
            if (add_scalar_rows() != 0) return kFatalError;

            break;
          case MYSQL_TYPE_NEWDECIMAL: {
            if (non_null == 0) break;

            my_decimal value = chunk.Sum<my_decimal>(row_count);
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

        // Strings compare through the dictionary ranks when one is available.
        if (Utils::Util::is_string(info.source_field->type())) {
          size_t best{SIZE_MAX};
          uint32_t best_rank{0};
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

        bool reduced{true};
        bool fixed_width_simd_candidate{false};

        // Field::store() needs a write bit the input column does not have.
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
            int32_t value{0};
            const auto status = Dpu::DeviceMinMax(chunk, row_count, is_min, value, m_aux_memory);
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
            int64_t value{0};
            const auto status = Dpu::DeviceMinMax(chunk, row_count, is_min, value, m_aux_memory);
            if (status == Dpu::Status::ERROR) return kFatalError;

            if (status == Dpu::Status::UNCLAIMED)
              value = is_min ? Kernels::Min<int64_t>(data, chunk.get_null_mask()->data, row_count)
                             : Kernels::Max<int64_t>(data, chunk.get_null_mask()->data, row_count);

            if (store_reduced_value([&] { return info.source_field->store(static_cast<longlong>(value), false); }))
              return kFatalError;

            fixed_width_simd_candidate = true;
          } break;
          case MYSQL_TYPE_NEWDECIMAL: {
            my_decimal value = is_min ? chunk.Min<my_decimal>(row_count) : chunk.Max<my_decimal>(row_count);
            if (store_reduced_value([&] { return info.source_field->store_decimal(&value); })) return kFatalError;
          } break;
          default:
            // FLOAT/DOUBLE keep MySQL's NaN and signed-zero comparison semantics.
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

        // Field-local fallback: replay the column row by row.
        for (size_t row = 0; row < row_count; ++row) {
          bool is_null = chunk.nullable(row);
          if (is_null) {
            info.source_field->set_null();
          } else {
            info.source_field->set_notnull();
            if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(info.source_field) != 0) {
              if (!Utils::Decimal::StoreSlotToField(info.source_field, chunk.data(row), chunk.width()))
                return kFatalError;
            } else {
              info.source_field->pack(const_cast<uchar *>(info.source_field->data_ptr()), chunk.data(row),
                                      chunk.width());
            }
            m_stats.bytes_copied += chunk.width();
          }

          if (info.item->aggregator_add()) return kFatalError;
        }

        m_stats.scalar_fallback_rows += row_count;
        break;
      }
      case Item_sum::AVG_FUNC: {
        // Item_sum_avg accumulates both sum and count, so a batch sum plus its
        // non-NULL count reproduces the row-by-row state exactly.
        Item_sum_avg *avg_item = down_cast<Item_sum_avg *>(info.item);

        auto avg_scalar_rows = [&]() -> int {
          for (size_t row = 0; row < row_count; ++row) {
            if (chunk.nullable_fast(row)) {
              info.source_field->set_null();
            } else {
              info.source_field->set_notnull();
              if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(info.source_field) != 0) {
                if (!Utils::Decimal::StoreSlotToField(info.source_field, chunk.data_fast(row), chunk.width()))
                  return kFatalError;
              } else {
                info.source_field->pack(const_cast<uchar *>(info.source_field->data_ptr()), chunk.data_fast(row),
                                        chunk.width());
              }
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
            my_decimal delta = chunk.Sum<my_decimal>(row_count);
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
            if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(info.source_field) != 0) {
              if (!Utils::Decimal::StoreSlotToField(info.source_field, chunk.data_fast(row), chunk.width()))
                return kFatalError;
            } else {
              info.source_field->pack(const_cast<uchar *>(info.source_field->data_ptr()), chunk.data_fast(row),
                                      chunk.width());
            }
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

// Returns 0 on success, 1 on error, and -1 when the generic path must run.
int VectorizedAggregateIterator::ReduceSingleAggregateRange(const std::pmr::vector<ColumnChunk> &col_chunks,
                                                            size_t start, size_t row_count) {
  if (m_vectorizer.aggregate_infos.size() != 1 || row_count == 0) return -1;

  const auto &info = m_vectorizer.aggregate_infos.front();
  if (!info.vectorizable) return -1;

  if (info.type == Item_sum::COUNT_FUNC && info.source_field == nullptr) {
    down_cast<Item_sum_count *>(info.item)->add_value(row_count);
    return 0;
  }

  if (info.source_field == nullptr || info.batch_chunk_idx == kInvalidChunkIndex ||
      info.batch_chunk_idx >= col_chunks.size())
    return -1;

  // A single streaming expression already has exact scaled values. Consume
  // the live range before the child reuses its batch, including split groups.
  if (info.expression_batch_ready) {
    HashAggregateState state(&m_aux_memory);
    for (size_t row = start; row < start + row_count; ++row) {
      if (info.expression_nulls[row]) continue;
      if (state.AddDecimalScaled(info.expression_values[row], info.expression_scale)) return kFatalError;
      ++state.count;
    }
    if (!state.count) return SHANNON_SUCCESS;
    my_decimal total;
    if (state.GetDecimalValue(&total) ||
        m_vectorizer.Sum(down_cast<Item_sum_sum *>(info.item), info.source_field, total))
      return kFatalError;
    if (info.type == Item_sum::AVG_FUNC) down_cast<Item_sum_avg *>(info.item)->add_count(state.count);
    return SHANNON_SUCCESS;
  }

  const ColumnChunk &chunk = col_chunks[info.batch_chunk_idx];
  if (!chunk.valid() || chunk.has_reduction() || start + row_count > chunk.size()) return -1;

  if (info.type == Item_sum::COUNT_FUNC) {
    size_t non_null = row_count;
    if (chunk.get_null_mask() != nullptr) {
      non_null = 0;
      for (size_t i = 0; i < row_count; ++i) {
        if (!chunk.nullable_fast(start + i)) ++non_null;
      }
    }

    down_cast<Item_sum_count *>(info.item)->add_value(non_null);
    return 0;
  }

  if ((info.type == Item_sum::SUM_FUNC || info.type == Item_sum::AVG_FUNC) &&
      info.source_field->type() == MYSQL_TYPE_NEWDECIMAL && info.decimal_width != 0 &&
      chunk.width() == info.decimal_width) {
    int128_t total{0};
    size_t non_null{0};
    for (size_t i = 0; i < row_count; ++i) {
      const size_t row = start + i;
      if (chunk.nullable_fast(row)) continue;

      int64_t value{0};
      if (!Utils::Decimal::Load64(chunk.data_fast(row), info.decimal_width, &value)) return -1;

      total += value;
      ++non_null;
    }

    if (non_null == 0) return 0;

    my_decimal value = DecimalFromScaledInt128(total, info.source_field->decimals());
    if (info.type == Item_sum::SUM_FUNC) {
      if (m_vectorizer.Sum(down_cast<Item_sum_sum *>(info.item), info.source_field, value)) return 1;

      return 0;
    }

    auto *avg = down_cast<Item_sum_avg *>(info.item);
    if (m_vectorizer.Sum(avg, info.source_field, value)) return 1;

    avg->add_count(non_null);
    return 0;
  }

  return -1;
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
      const auto status = Dpu::DeviceCount(chunk, m_vectorizer.current_batch.row_count, count, m_aux_memory);
      if (status == Dpu::Status::ERROR) return kFatalError;

      if (status == Dpu::Status::UNCLAIMED) count = chunk.CountNonNull(m_vectorizer.current_batch.row_count);
    }

    down_cast<Item_sum_count *>(info.item)->add_value(count);
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessSumAggregates(const std::pmr::vector<size_t> &sum_indices) {
  const size_t rows = m_vectorizer.current_batch.row_count;

  for (size_t idx : sum_indices) {
    const auto &info = m_vectorizer.aggregate_infos[idx];
    const auto &chunk = m_vectorizer.current_batch.column_chunks[idx];
    Item_sum_sum *sum_item = down_cast<Item_sum_sum *>(info.item);
    Field *field = info.source_field;

    if (chunk.CountNonNull(rows) == 0) continue;

    // Replays the batch row by row; used where a batch sum would reorder floats.
    auto add_scalar_rows = [&]() -> int {
      for (size_t row = 0; row < rows; ++row) {
        RestoreRowFromBatch(row, idx);
        if (info.item->aggregator_add()) return kFatalError;
      }

      m_stats.scalar_fallback_rows += rows;
      return SHANNON_SUCCESS;
    };

    field->set_notnull();
    switch (field->type()) {
      case MYSQL_TYPE_LONG: {
        my_decimal delta = chunk.Sum<my_decimal>(rows);
        if (m_vectorizer.Sum(sum_item, field, delta)) return kFatalError;
      } break;
      case MYSQL_TYPE_LONGLONG: {
        my_decimal delta = chunk.Sum<my_decimal>(rows);
        if (m_vectorizer.Sum(sum_item, field, delta)) return kFatalError;
      } break;
      case MYSQL_TYPE_FLOAT:
      case MYSQL_TYPE_DOUBLE:
        if (add_scalar_rows() != 0) return kFatalError;

        break;
      case MYSQL_TYPE_NEWDECIMAL: {
        auto sum_decimal = chunk.Sum<my_decimal>(rows);
        if (m_vectorizer.Sum(sum_item, field, sum_decimal)) return kFatalError;
      } break;
      default:
        for (size_t row = 0; row < rows; ++row) {
          RestoreRowFromBatch(row, idx);
          if (info.item->aggregator_add()) return kFatalError;
        }

        break;
    }
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessMinMaxAggregates(const std::pmr::vector<size_t> &minmax_indices) {
  const size_t rows = m_vectorizer.current_batch.row_count;

  for (size_t idx : minmax_indices) {
    const auto &info = m_vectorizer.aggregate_infos[idx];
    auto &chunk = m_vectorizer.current_batch.column_chunks[idx];
    Field *field = info.source_field;

    // MIN/MAX always have an argument field.
    if (field == nullptr) return kFatalError;

    if (chunk.CountNonNull(rows) == 0) continue;

    const bool is_min = info.type == Item_sum::MIN_FUNC;
    bool reduced{true};

    // Field::store() needs a write bit the input column does not have.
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
        int32_t value{0};
        const auto status = Dpu::DeviceMinMax(chunk, rows, is_min, value, m_aux_memory);
        if (status == Dpu::Status::ERROR) return kFatalError;

        if (status == Dpu::Status::UNCLAIMED)
          value = is_min ? Kernels::Min<int32_t>(data, chunk.get_null_mask()->data, rows)
                         : Kernels::Max<int32_t>(data, chunk.get_null_mask()->data, rows);

        if (store_reduced_value([&] { return field->store(static_cast<longlong>(value), false); })) return kFatalError;
      } break;
      case MYSQL_TYPE_LONGLONG: {
        if (chunk.width() != sizeof(int64_t)) {
          reduced = false;
          break;
        }

        const auto *data = reinterpret_cast<const int64_t *>(chunk.data_fast(0));
        int64_t value{0};
        const auto status = Dpu::DeviceMinMax(chunk, rows, is_min, value, m_aux_memory);
        if (status == Dpu::Status::ERROR) return kFatalError;

        if (status == Dpu::Status::UNCLAIMED)
          value = is_min ? Kernels::Min<int64_t>(data, chunk.get_null_mask()->data, rows)
                         : Kernels::Max<int64_t>(data, chunk.get_null_mask()->data, rows);

        if (store_reduced_value([&] { return field->store(static_cast<longlong>(value), false); })) return kFatalError;
      } break;
      case MYSQL_TYPE_NEWDECIMAL: {
        my_decimal value = is_min ? chunk.Min<my_decimal>(rows) : chunk.Max<my_decimal>(rows);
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

    // FLOAT/DOUBLE keep MySQL's NaN and signed-zero comparison semantics.
    for (size_t row = 0; row < rows; ++row) {
      if (chunk.nullable_fast(row)) continue;

      RestoreRowFromBatch(row, idx);
      if (info.item->aggregator_add()) return kFatalError;
    }
  }

  return SHANNON_SUCCESS;
}

int VectorizedAggregateIterator::ProcessAvgAggregates(const std::pmr::vector<size_t> &avg_indices) {
  // Item_sum_avg accumulates sum and count, so one batch sum plus its non-NULL
  // count replaces a row-by-row replay; FLOAT/DOUBLE stay row-wise as in SUM.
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

    // AVG ignores NULLs, so an all-NULL batch contributes nothing.
    const size_t non_null = chunk.CountNonNull(rows);
    if (non_null == 0) continue;

    Item_sum_avg *avg_item = down_cast<Item_sum_avg *>(info.item);
    field->set_notnull();

    switch (field->type()) {
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_LONGLONG:
      case MYSQL_TYPE_NEWDECIMAL: {
        my_decimal delta = chunk.Sum<my_decimal>(rows);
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
    return true;

  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.vectorizable && info.source_field) {
      const size_t limit = m_aux_memory.limit();
      DBUG_EXECUTE_IF("rapid_aggregate_column_allocation_failure", { m_aux_memory.set_limit(m_aux_memory.used()); });

      m_vectorizer.current_batch.column_chunks.emplace_back(info.source_field, m_vectorizer.current_batch.capacity,
                                                            info.source_field->pack_length(), &m_aux_memory);
      m_aux_memory.set_limit(limit);
      if (m_vectorizer.current_batch.column_chunks.back().failed()) return true;
    } else {
      // Placeholder for non-vectorizable aggregate slots.
      m_vectorizer.current_batch.column_chunks.emplace_back(nullptr, m_vectorizer.current_batch.capacity);
    }
  }

  m_vectorizer.current_batch.initialized = true;
  return false;
}

bool VectorizedAggregateIterator::CollectBatchFields(std::pmr::vector<Field *> *required_fields) {
  bool allocation_failed{false};

  const auto add = [&](Field *field) {
    if (field == nullptr || field->is_flag_set(NOT_SECONDARY_FLAG)) return;

    if (std::find(required_fields->begin(), required_fields->end(), field) != required_fields->end()) return;

    if (!ShannonBase::Utils::Grow(*required_fields, required_fields->size() + 1)) {
      allocation_failed = true;
      return;
    }

    required_fields->push_back(field);
  };

  for (const pack_rows::Table &table : m_tables.tables()) {
    for (const pack_rows::Column &column : table.columns) add(column.field);
  }

  List_iterator<Cached_item> group_fields(m_join->group_fields);
  Cached_item *cached;
  while ((cached = group_fields++)) {
    Item *item = cached->get_item();
    if (!item || item->type() != Item::FIELD_ITEM) continue;

    add(down_cast<Item_field *>(item)->field);
  }

  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.value_expr == nullptr) add(info.source_field);
  }

  return !allocation_failed;
}

bool VectorizedAggregateIterator::BuildBatchChunks(const std::pmr::vector<Field *> &required_fields,
                                                   const char **error) {
  const size_t aggregate_count = m_vectorizer.aggregate_infos.size();
  *error = nullptr;

  if (m_tables.tables().size() == 1) {
    // A single table keeps schema order, with empty slots for unread columns.
    TABLE *table = m_tables.tables()[0].table;
    if (!ShannonBase::Utils::Reserve(m_batch_col_chunks, table->s->fields + aggregate_count)) {
      *error = "Rapid aggregate input descriptors allocation failed";
      return false;
    }

    for (uint field_idx = 0; field_idx < table->s->fields; ++field_idx) {
      Field *field = table->field[field_idx];
      const bool required = bitmap_is_set(table->read_set, field_idx) ||
                            std::find(required_fields.begin(), required_fields.end(), field) != required_fields.end();

      if (!required || field->is_flag_set(NOT_SECONDARY_FLAG)) {
        m_batch_col_chunks.emplace_back(nullptr, 0);
        continue;
      }

      if (!ShannonBase::Utils::Emplace(m_field_to_batch_chunk_idx, field, field_idx)) {
        *error = "Rapid aggregate field index allocation failed";
        return false;
      }

      m_batch_col_chunks.emplace_back(field, m_vectorizer.opt_batch_size, &m_aux_memory);
      if (m_batch_col_chunks.back().failed()) {
        *error = "Rapid aggregate input column allocation failed";
        return false;
      }
    }

    return true;
  }

  // field_index() is table-local, so joined rows need a compact layout keyed by
  // (TABLE*, field_index) instead of a schema-wide vector.
  if (!ShannonBase::Utils::Reserve(m_batch_col_chunks, required_fields.size() + aggregate_count)) {
    *error = "Rapid aggregate input descriptors allocation failed";
    return false;
  }

  for (Field *field : required_fields) {
    if (!ShannonBase::Utils::Emplace(m_field_to_batch_chunk_idx, field, m_batch_col_chunks.size())) {
      *error = "Rapid aggregate field index allocation failed";
      return false;
    }

    m_batch_col_chunks.emplace_back(field, m_vectorizer.opt_batch_size, &m_aux_memory);
    if (m_batch_col_chunks.back().failed()) {
      *error = "Rapid aggregate input column allocation failed";
      return false;
    }
  }

  return true;
}

bool VectorizedAggregateIterator::SetupBatchChunks() {
  ut_a(!m_batch_chunks_initialized);

  std::pmr::vector<Field *> required_fields(&m_aux_memory);
  if (!CollectBatchFields(&required_fields))
    return AllocationError("Rapid aggregate required fields allocation failed");

  const size_t expression_count =
      std::count_if(m_vectorizer.aggregate_infos.begin(), m_vectorizer.aggregate_infos.end(),
                    [](const auto &info) { return info.value_expr != nullptr && info.source_field != nullptr; });

  // Shrink the batch until every chunk fits the auxiliary budget.
  while (true) {
    m_batch_col_chunks.clear();
    m_field_to_batch_chunk_idx.clear();
    m_expression_chunk_scratch.clear();
    m_batch_dictionaries.clear();
    m_source_batch_columns = 0;

    const char *error{nullptr};
    if (!BuildBatchChunks(required_fields, &error)) {
      // `error` already names the failed allocation.
    } else {
      m_source_batch_columns = m_batch_col_chunks.size();

      if (!ShannonBase::Utils::Reserve(m_expression_chunk_scratch, expression_count)) {
        error = "Rapid aggregate expression descriptors allocation failed";
      } else {
        for (auto &info : m_vectorizer.aggregate_infos) {
          if (!info.source_field) continue;

          auto it = m_field_to_batch_chunk_idx.find(info.source_field);
          info.batch_chunk_idx = (it != m_field_to_batch_chunk_idx.end()) ? it->second : kInvalidChunkIndex;
        }

        // An expression chunk is filled by this operator; the source has no column for it.
        for (auto &info : m_vectorizer.aggregate_infos) {
          if (info.value_expr == nullptr || info.source_field == nullptr || info.batch_chunk_idx != kInvalidChunkIndex)
            continue;

          info.batch_chunk_idx = m_batch_col_chunks.size();
          m_batch_col_chunks.emplace_back(info.source_field, m_vectorizer.opt_batch_size, &m_aux_memory);
          if (m_batch_col_chunks.back().failed()) {
            error = "Rapid aggregate input column allocation failed";
            break;
          }
        }
      }
    }

    // An encoded batch is only meaningful with the dictionary that produced its IDs.
    if (error == nullptr && m_batch_source != nullptr) {
      for (const auto &[field, chunk_idx] : m_field_to_batch_chunk_idx) {
        if (!Utils::Util::is_string(field->type()) || Utils::Util::is_off_page(field)) continue;

        auto dictionary = m_batch_source->Dictionary(field);
        if (dictionary == nullptr || m_batch_col_chunks[chunk_idx].width() != sizeof(uint32_t)) continue;

        if (!ShannonBase::Utils::Emplace(m_batch_dictionaries, field, std::move(dictionary))) {
          error = "Rapid aggregate dictionary index allocation failed";
          break;
        }
      }
    }

    if (error == nullptr && !m_vectorizer.current_batch.initialized && SetupColumnChunks())
      error = "Rapid aggregate column allocation failed";

    if (error == nullptr) break;

    if (m_aux_memory.last_failure() != ResMgmt::AllocationFailure::kBudgetExhausted ||
        m_vectorizer.opt_batch_size <= m_min_batch_size)
      return AllocationError(error);

    m_vectorizer.opt_batch_size = std::max(m_min_batch_size, m_vectorizer.opt_batch_size / 2);
  }

  for (auto &info : m_vectorizer.aggregate_infos) {
    if (!info.value_expr) continue;
    for (Field *field : info.expression_fields) {
      auto it = m_batch_dictionaries.find(field);
      if (it != m_batch_dictionaries.end() && info.expression.CompileDictionaryCase(info.value_expr, *it->second))
        break;
    }
  }

  // A column consumed only by COUNT/SUM/MIN/MAX can be reduced by the scan.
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

my_decimal DecimalFromScaledInt128(int128_t value, unsigned scale) {
  // Ordered aggregation can finish hundreds of thousands of short groups.
  // Move the decimal point directly when the subtotal fits in a signed word.
  // decimal_shift strips trailing zeros. Restore the declared scale in
  // place so whole-valued subtotals need no text formatting or parsing.
  if (value >= INT64_MIN && value <= INT64_MAX) {
    my_decimal result;
    if (int2my_decimal(E_DEC_OK, static_cast<int64_t>(value), false, &result) == E_DEC_OK &&
        decimal_shift(&result, -static_cast<int>(scale)) == E_DEC_OK &&
        (result.frac == static_cast<int>(scale) ||
         (result.frac < static_cast<int>(scale) &&
          decimal_round(&result, &result, static_cast<int>(scale), TRUNCATE) == E_DEC_OK)))
      return result;
  }

  uint128_t magnitude = value < 0 ? -static_cast<uint128_t>(value) : static_cast<uint128_t>(value);
  char digits[48 + DECIMAL_MAX_SCALE];
  char *begin = digits + sizeof(digits);
  *--begin = '\0';
  unsigned written{0};
  do {
    if (scale != 0 && written == scale) *--begin = '.';
    *--begin = static_cast<char>('0' + static_cast<int>(magnitude % 10));
    magnitude /= 10;
    ++written;
  } while (magnitude != 0 || written <= scale);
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
  if (m_try_distinct || !m_batch_source->SupportsPackedReduction()) return;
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
    for (auto &w : wants) {
      if (w.chunk_idx == chunk_idx) return w;
    }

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
    uint8_t bits{0};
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
    // A packed native DECIMAL code is a scaled integer; the reduction reports
    // it without the column scale, so take the value path instead.
    if (bits != 0 && Utils::Decimal::WidthForField(info.source_field) != 0) bits = 0;

    Want &want = want_for(info.batch_chunk_idx);
    if (bits == 0)
      want.blocked = true;
    else
      want.mask |= bits;
  }

  for (const Want &want : wants) {
    if (!want.blocked && m_batch_col_chunks[want.chunk_idx].valid())
      m_batch_col_chunks[want.chunk_idx].set_reduce_mask(want.mask);
  }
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

// Hoists the per-batch constants of BuildHashGroupKeyFromBatch() out of its row loop.
void VectorizedAggregateIterator::ResolveGroupKeyFields() {
  m_group_key_fields.clear();
  m_group_key_fields_resolved = false;
  m_cache_dictionary_group_codes = false;

  // Bind only the input columns referenced by the expression tree. A batch
  // may have sparse positions and repeated references to the same field.
  if (m_scalar_keys) {
    for (ORDER *order = m_hash_output_order; order; order = order->next) {
      Item *expression = (*order->item)->real_item();
      auto *extract = dynamic_cast<Item_extract *>(expression);
      const bool year =
          extract && extract->int_type == INTERVAL_YEAR && extract->arguments()[0]->type() == Item::FIELD_ITEM;
      if (WalkItem(expression, enum_walk::PREFIX, [&](Item *item) {
            if (item->type() != Item::FIELD_ITEM) return false;
            Field *field = down_cast<Item_field *>(item)->field;
            auto it = m_field_to_batch_chunk_idx.find(field);
            if (it == m_field_to_batch_chunk_idx.end() || it->second >= m_batch_col_chunks.size()) return true;
            for (auto &key : m_group_key_fields) {
              if (key.field != field) continue;
              // Any other use of the same date requires its full image.
              key.year_only &= year;
              return false;
            }
            if (!Utils::Grow(m_group_key_fields, m_group_key_fields.size() + 1)) return true;
            m_group_key_fields.push_back({field, it->second});
            m_group_key_fields.back().year_only = year && field->real_type() == MYSQL_TYPE_NEWDATE;
            return false;
          }))
        return;
    }
    m_group_key_fields_resolved = true;
    return;
  }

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
    if (Utils::Util::is_string(gk.type) && m_batch_dictionaries.find(field) != m_batch_dictionaries.end() &&
        width == sizeof(uint32_t))
      gk.encoding = GroupKeyField::Encoding::kDictionary;
    else if (!field->is_unsigned() && gk.type == MYSQL_TYPE_LONG && width == sizeof(int32_t))
      gk.encoding = GroupKeyField::Encoding::kInt32;
    else if (!field->is_unsigned() && gk.type == MYSQL_TYPE_LONGLONG && width == sizeof(int64_t))
      gk.encoding = GroupKeyField::Encoding::kInt64;
    else if (IsRawBytesGroupKeyType(gk.type) &&
             width == (Utils::Decimal::WidthForField(field) != 0
                           ? static_cast<size_t>(Utils::Decimal::WidthForField(field))
                           : field->pack_length()))
      gk.encoding = GroupKeyField::Encoding::kRawBytes;
    else
      gk.encoding = GroupKeyField::Encoding::kGeneric;

    if (!ShannonBase::Utils::Grow(m_group_key_fields, m_group_key_fields.size() + 1)) {
      AllocationError("Rapid aggregate group key descriptors allocation failed");
      return;
    }

    m_group_key_fields.push_back(gk);
  }

  // Each dictionary belongs to its column. For this fixed grouping layout a
  // pair of codes fits losslessly in one lookup key. Distinct tuples still
  // pass through the canonical collation encoder on their first occurrence.
  m_cache_dictionary_group_codes =
      !m_group_key_fields.empty() && m_group_key_fields.size() <= 2 &&
      std::all_of(m_group_key_fields.begin(), m_group_key_fields.end(),
                  [](const GroupKeyField &field) { return field.encoding == GroupKeyField::Encoding::kDictionary; });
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
  if (m_group_key_fields_resolved && !m_group_key_fields.empty()) {
    for (const GroupKeyField &key : m_group_key_fields) {
      if (key.field == nullptr || key.chunk_idx >= m_batch_col_chunks.size()) return true;

      const ColumnChunk &chunk = m_batch_col_chunks[key.chunk_idx];
      if (!chunk.valid() || row_idx >= chunk.size()) return true;

      if (RestoreFieldFromChunk(key.field, chunk, row_idx)) return true;
    }

    return false;
  }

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

bool VectorizedAggregateIterator::TryCreateExpressionField(Item_sum *item,
                                                           VectorizedGroupProcessor::AggregateInfo *info) {
  Item *expr = GetAggregateValueExpr(item);
  if (expr == nullptr) return false;

  Field *expr_field = CreateExpressionField(expr);
  if (expr_field == nullptr) return false;

  info->value_expr = expr;
  info->source_field = expr_field;
  info->expression.Compile(expr);

  // Collect the base columns the expression reads from the batch.
  bool failed{false};
  WalkItem(expr, enum_walk::PREFIX, [&](Item *walked) {
    if (walked->type() != Item::FIELD_ITEM) return false;

    Field *field = down_cast<Item_field *>(walked)->field;
    if (std::find(info->expression_fields.begin(), info->expression_fields.end(), field) !=
        info->expression_fields.end())
      return false;

    if (!ShannonBase::Utils::Grow(info->expression_fields, info->expression_fields.size() + 1)) {
      failed = true;
      return true;
    }

    info->expression_fields.push_back(field);
    return false;
  });

  if (!failed) return true;

  AllocationError("Rapid aggregate expression fields allocation failed");
  return false;
}

bool VectorizedAggregateIterator::AnalyzeAggregatesForVectorization() {
  m_vectorizer.aggregate_infos.clear();
  m_has_extremum = false;

  bool has_aggregates{false};
  bool all_vectorizable{true};

  for (Item_sum **item = m_join->sum_funcs; *item != nullptr; ++item) {
    VectorizedGroupProcessor::AggregateInfo info(&m_aux_memory);
    info.item = *item;
    info.type = (*item)->sum_func();
    if (info.type == Item_sum::MIN_FUNC || info.type == Item_sum::MAX_FUNC) m_has_extremum = true;

    info.vectorizable = IsSimpleAggregate(*item);
    info.source_field = GetPrimaryFieldForAggregate(*item);
    if (m_try_distinct && info.type == Item_sum::COUNT_DISTINCT_FUNC && info.source_field) {
      info.type = Item_sum::COUNT_FUNC;
      info.vectorizable = true;
    }

    // SUM/AVG/COUNT over an expression: evaluate it into a synthetic field so the
    // rest of the pipeline treats it like a column.
    if (info.source_field == nullptr && !TryCreateExpressionField(*item, &info) && thd()->is_error()) return false;

    info.source_field_table_index = info.source_field ? static_cast<uint16_t>(info.source_field->field_index()) : 0;
    info.field_index = m_vectorizer.aggregate_infos.size();
    info.decimal_width = 0;
    if (info.source_field != nullptr && info.source_field->type() == MYSQL_TYPE_NEWDECIMAL) {
      const auto *decimal_field = down_cast<Field_new_decimal *>(info.source_field);
      const uint8_t native_width = Utils::Decimal::WidthForPrecision(decimal_field->precision);
      if (native_width != 0 && native_width <= sizeof(int64_t)) info.decimal_width = native_width;
    }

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

  // SUM/AVG/COUNT over an expression argument; the admissible shapes (and why
  // MIN/MAX are excluded) live in VectorizableAggregateValueExpr().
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
// Scale the decimal arithmetic really produces, or -1 when unknown. It differs
// from item->decimals wherever MySQL clamps the declared scale at DECIMAL_MAX_SCALE.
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

// Whether this is an arithmetic tree we may evaluate into a synthetic field:
// +, -, * and negate over columns and constants, with a provable exact scale.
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
      // Division is excluded: my_decimal_div rounds to div_precision_increment.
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
  // SUM/AVG/COUNT only: their vectorized routes feed add_value()/add_count()
  // directly instead of re-driving aggregator_add() on args[0].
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

  // A bare column takes the fast path above; a constant needs no per-row work.
  if (item->arg_count != 1) return nullptr;

  Item *arg = item->get_arg(0);
  if (arg == nullptr) return nullptr;

  Item *expr = arg->real_item();
  if (expr == nullptr || expr->type() == Item::FIELD_ITEM) return nullptr;

  if (arg->const_item()) return nullptr;

  if (VectorizedExpression::SupportsCase(expr)) return expr;
  if (!IsStorableArithmeticTree(expr)) return nullptr;

  // The exact result scale must equal the declared one, or store_decimal()
  // would round a value MySQL accumulates unrounded.
  if (expr->result_type() == DECIMAL_RESULT) {
    const int exact_scale = ExactDecimalScale(expr);
    if (exact_scale < 0 || exact_scale != static_cast<int>(expr->decimals)) return nullptr;
  }

  // Exact result types only: a REAL expression would fall back to the scalar
  // row path, which re-evaluates args[0] from whatever row is loaded.
  switch (expr->result_type()) {
    case DECIMAL_RESULT:
    case INT_RESULT:
      break;
    default:
      return nullptr;
  }

  if (expr->unsigned_flag) return nullptr;  // matches the bare-column restriction

  return expr;
}

Field *VectorizedAggregateIterator::CreateExpressionField(Item *expr) const {
  if (expr == nullptr) return nullptr;

  // A DECIMAL field even for integer expressions: Field_longlong needs a TABLE,
  // Field_new_decimal does not, and integers convert to decimal exactly.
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

  // No table: a synthetic field has no slot in read_set/write_set, and the
  // column-marked asserts short-circuit on a null table.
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
          !m_batch_col_chunks[it->second].valid() ||
          (Utils::Util::is_string(field->type()) && !info.expression.compiled()) || Utils::Util::is_off_page(field) ||
          m_batch_col_chunks[it->second].width() != Utils::Util::normalized_length(field))
        return false;
    }
  }

  return true;
}

int VectorizedAggregateIterator::ReadChildBatch(size_t &rows, bool selected) {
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

  return result;
}

int VectorizedAggregateIterator::ReadSourceBatch(size_t &rows, bool selected) {
  m_join_key_set_discarded_batch = false;
  for (auto &info : m_vectorizer.aggregate_infos) {
    info.expression_batch_ready = false;
    info.expression_values = nullptr;
    info.expression_nulls = nullptr;
  }

  int result = 0;
  if (m_buffered_input) {
    m_hash_batch_selection.clear();
    rows = std::min(m_vectorizer.opt_batch_size, m_buffered_rows - m_buffered_pos);
    for (size_t i = 0; i < m_source_batch_columns; ++i) {
      auto &chunk = m_batch_col_chunks[i];
      if (chunk.valid() && rows && !chunk.append_range_from((*m_buffered_input)[i], m_buffered_pos, rows))
        return AllocationError("Rapid could not replay buffered aggregate input");
    }
    m_buffered_pos += rows;
    if (m_buffered_pos == m_buffered_rows) {
      m_buffered_input.reset();
      if (m_buffered_eof) result = HA_ERR_END_OF_FILE;
    }
  } else {
    result = ReadChildBatch(rows, selected);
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

  if (rows && m_join_key_set != nullptr && m_strategy == AggregateStrategy::HASH) FilterBatchByJoinKeySet(rows);
  return result;
}

// Compose the source selection with the join key set. Keep physical row IDs
// so expression inputs, group keys and first-appearance ordinals stay aligned.
static bool GetRowsByJoinKeySet(const RuntimeJoinKeySet &key_set, const ColumnChunk &chunk, size_t rows,
                                const std::pmr::vector<uint32_t> &input, std::pmr::vector<uint32_t> &output) {
  output.clear();
  if (!chunk.valid() || (chunk.width() != sizeof(int32_t) && chunk.width() != sizeof(int64_t)) ||
      (!input.empty() && input.size() != rows) || rows > output.capacity())
    return false;

  for (size_t logical = 0; logical < rows; ++logical) {
    const size_t row = input.empty() ? logical : input[logical];
    if (row >= chunk.size()) return false;

    if (chunk.nullable_fast(row)) continue;

    int64_t key;
    if (chunk.width() == sizeof(int32_t)) {
      int32_t value;
      std::memcpy(&value, chunk.data_fast(row), sizeof(value));
      key = value;
    } else {
      std::memcpy(&key, chunk.data_fast(row), sizeof(key));
    }

    if (key_set.Contains(key)) output.push_back(static_cast<uint32_t>(row));
  }

  return true;
}

void VectorizedAggregateIterator::FilterBatchByJoinKeySet(size_t &rows) {
  m_join_key_set_discarded_batch = false;
  if (m_join_key_set == nullptr || m_join_key_set_field == nullptr || rows == 0) return;

  const size_t rows_before = rows;
  auto note = [&](const char *outcome) {
    if (m_join_key_set_traced || !thd()->opt_trace.is_started()) return;

    if (std::strcmp(outcome, "not_ready") != 0) m_join_key_set_traced = true;
    Opt_trace_object trace(&thd()->opt_trace);
    trace.add_alnum("decision", "rapid_join_key_set_filter")
        .add_alnum("outcome", outcome)
        .add("key_set_size", m_join_key_set->size())
        .add("rows_before", rows_before)
        .add("rows_after", rows);
  };
  if (!m_join_key_set->IsReady()) {
    note("not_ready");
    return;
  }

  if (m_join_key_set->IsDisabled()) {
    note("disabled");
    return;
  }

  const ColumnChunk *key_set_chunk{nullptr};
  for (const ColumnChunk &chunk : m_batch_col_chunks) {
    if (chunk.valid() && chunk.source_field() == m_join_key_set_field) {
      key_set_chunk = &chunk;
      break;
    }
  }

  if (key_set_chunk == nullptr) {
    m_join_key_set->Disable();
    note("chunk_missing");
    return;
  }

  if (!ShannonBase::Utils::Reserve(m_join_key_set_selection, rows)) {
    m_join_key_set->Disable();
    note("selection_alloc_failed");
    return;
  }

  const bool has_input_selection = !m_hash_batch_selection.empty();
  if (!GetRowsByJoinKeySet(*m_join_key_set, *key_set_chunk, rows, m_hash_batch_selection, m_join_key_set_selection)) {
    m_join_key_set->Disable();
    note("invalid_batch");
    return;
  }

  if (m_join_key_set_selection.empty()) {
    m_hash_batch_selection.clear();
    m_join_key_set_discarded_batch = true;
    rows = 0;
    note("filtered_all");
    return;
  }

  if (m_join_key_set_selection.size() == rows && !has_input_selection) {
    m_join_key_set_selection.clear();
    note("kept_all");
    return;
  }

  m_hash_batch_selection.clear();
  m_hash_batch_selection.swap(m_join_key_set_selection);
  rows = m_hash_batch_selection.size();
  note("filtered");
}

bool VectorizedAggregateIterator::BuildExpressionChunksFromBatch(size_t rows) {
  for (auto &info : m_vectorizer.aggregate_infos) {
    if (info.value_expr == nullptr || info.source_field == nullptr) continue;

    if (info.batch_chunk_idx == static_cast<size_t>(-1) || info.batch_chunk_idx >= m_batch_col_chunks.size())
      return true;

    ColumnChunk &target = m_batch_col_chunks[info.batch_chunk_idx];
    if (!target.valid()) return true;

    // Only a live view from this batch can supply a complete result or a subtree. Each aggregate still owns its
    // accumulator and NULL semantics.
    const VectorizedExpression *prefix = nullptr;
    size_t longest = 0;
    for (const auto &prior : m_vectorizer.aggregate_infos) {
      if (&prior == &info) break;
      if (!prior.expression_batch_ready) continue;
      const size_t length = info.expression.PrefixLength(prior.expression);
      if (length <= longest) continue;
      if (info.expression.row_bytes() == prior.expression.row_bytes()) {
        info.expression_values = prior.expression_values;
        info.expression_nulls = prior.expression_nulls;
        info.expression_scale = prior.expression_scale;
        info.expression_batch_ready = true;
        break;
      }
      prefix = &prior.expression;
      longest = length;
    }
    if (info.expression_batch_ready) continue;
    if (info.expression.EvaluateWithPrefix(m_batch_col_chunks, rows, nullptr, prefix)) {
      const bool reduce_directly = m_strategy == AggregateStrategy::HASH ||
                                   (m_vectorizer.aggregate_infos.size() == 1 && info.vectorizable &&
                                    (info.type == Item_sum::SUM_FUNC || info.type == Item_sum::AVG_FUNC));
      if (reduce_directly && m_scaled_aggregate &&
          info.expression.GetResultView(&info.expression_values, &info.expression_nulls, &info.expression_scale) &&
          (m_strategy == AggregateStrategy::HASH || info.expression_scale == info.source_field->decimals())) {
        info.expression_batch_ready = true;
        m_stats.expression_batch_rows += rows;
        RAPID_COUNT(query_vectorized_expression_rows_total, rows);
        continue;
      }
      if (info.expression.Store(&target, rows)) {
        m_stats.expression_batch_rows += rows;
        RAPID_COUNT(query_vectorized_expression_rows_total, rows);
        continue;
      }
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

      bool is_null{false};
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
  // Only real columns: the caller follows with aggregator_add(), which re-reads args[0].
  ut_a(info.value_expr == nullptr);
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

  double avg_time{0.0};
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
  // An aggregated row cannot be unlocked: HAVING may have failed, and the row
  // belongs to no single group anymore.
}

void VectorizedAggregateIterator::SetRollupLevel(int level) {
  if (m_rollup && m_current_rollup_pos != level) {
    m_current_rollup_pos = level;
    for (Item_rollup_group_item *item : m_join->rollup_group_items) item->set_current_rollup_level(level);
    for (Item_rollup_sum_switcher *item : m_join->rollup_sums) item->set_current_rollup_level(level);
  }
}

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

    // Rapid already aggregated this group, so only store the finished values.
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
    // A duplicate key means grouping on a DST-affected TIMESTAMP; mirror core MySQL.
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

  // insert_last_record=true makes create_ondisk_from_heap write record[0] itself.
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

// A serial join can still feed parallel grouping. Read only complete batches into a bounded column block. If the block
// fills before EOF, the serial consumer replays the prefix and continues from the same child cursor.
int VectorizedAggregateIterator::BufferHashInput(size_t row_bytes) {
  constexpr size_t minimum = 2 * Parallel::kMinWindowsPerWorker * Parallel::ParallelSource::kBatchRows;
  if (m_strategy != AggregateStrategy::HASH || m_hash_input_mode != HashInputMode::BATCH || m_join_key_set ||
      m_expected_hash_groups < minimum || m_group_key_fields.size() != 1 || !row_bytes ||
      m_group_key_fields.front().encoding != GroupKeyField::Encoding::kInt32 || !HasExpressionAggregate() ||
      !m_vectorizer.can_vectorize_curr_grp || !m_vectorizer.opt_batch_size)
    return -1;

  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.type != Item_sum::SUM_FUNC || !info.expression.compiled()) return -1;
  }

  for (size_t i = 0; i < m_source_batch_columns; ++i) {
    if (m_batch_col_chunks[i].varlen_capable()) return -1;
  }

  // Leave auxiliary space for the output directory, expression scratch and spill.
  const size_t desired = static_cast<size_t>(std::min<double>(4 * m_expected_hash_groups, 128 * SHANNON_KB));
  while (desired > (m_aux_memory.limit() - m_aux_memory.used()) / row_bytes / 2) {
    if (!GrowHashBudget(true)) break;
  }
  const size_t available = m_aux_memory.limit() - m_aux_memory.used();
  const size_t capacity = std::min(desired, (available - available / 4) / row_bytes);
  if (capacity < minimum) return -1;

  using Block = std::pmr::vector<ColumnChunk>;
  std::shared_ptr<Block> block;
  if (!Utils::Allocation([&] {
        block = std::allocate_shared<Block>(std::pmr::polymorphic_allocator<Block>(&m_aux_memory));
        block->reserve(m_source_batch_columns);
        for (size_t i = 0; i < m_source_batch_columns; ++i) {
          Field *field = m_batch_col_chunks[i].source_field();
          block->emplace_back(field, field ? capacity : 0, &m_aux_memory);
          if (block->back().failed()) break;
        }
      }) ||
      block->size() != m_source_batch_columns || block->back().failed())
    return -1;

  while (capacity - m_buffered_rows >= m_vectorizer.opt_batch_size) {
    for (auto &chunk : m_batch_col_chunks) chunk.clear();

    size_t rows = 0;
    const int result = ReadChildBatch(rows, false);
    if (result != 0 && result != HA_ERR_END_OF_FILE) return 1;

    for (size_t i = 0; rows && i < block->size(); ++i) {
      auto &column = (*block)[i];
      if (column.valid() && !column.append_range_from(m_batch_col_chunks[i], 0, rows))
        return AllocationError("Rapid could not buffer aggregate input");
    }
    m_buffered_rows += rows;
    m_buffered_eof = result == HA_ERR_END_OF_FILE || rows == 0;
    if (m_buffered_eof) break;
  }
  m_buffered_input = std::move(block);
  return m_buffered_eof && m_buffered_rows >= minimum ? 0 : -1;
}

int VectorizedAggregateIterator::BuildParallelGroups() {
  // Item evaluation and its TABLE buffers belong to the coordinator.
  if (m_scalar_keys) return -1;
  const auto isolation = ResMgmt::work_governor().mode();
  // SYSTEM workers cannot join a USER AP group, and AUTO binds background
  // workers to TP CPUs, so both keep the serial path.
  if (Parallel::MaxThreads(thd()) <= 1 || !m_batch_source || m_rollup || !Parallel::WorkersAllowed(isolation))
    return -1;

  // SetupBatchChunks() sizes the layout from aggregate_infos, so describe the
  // aggregates first; bailing out below leaves the serial path on that layout.
  if (!m_vectorizer.analysis_complete) {
    m_vectorizer.can_vectorize_curr_grp = AnalyzeAggregatesForVectorization();
    m_vectorizer.analysis_complete = true;
    if (thd()->is_error()) return 1;
  }

  if (!m_batch_chunks_initialized && SetupBatchChunks()) return 1;

  if (!m_group_key_fields_resolved || !CanMaterializeBatchRows()) return -1;

  // Native-plan metadata is speculative too; once a merge has changed the
  // foreground groups, a failure must abort the statement instead.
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
  struct AggregateInput {
    size_t count_column;
    size_t program;
    size_t prefix;
  };
  std::pmr::vector<AggregateInput> inputs(&m_aux_memory);
  const size_t aux_limit = m_aux_memory.limit();

  DBUG_EXECUTE_IF("rapid_parallel_plan_budget", { m_aux_memory.set_limit(m_aux_memory.used()); });

  const bool fields_reserved = Utils::Reserve(fields, m_source_batch_columns);
  m_aux_memory.set_limit(aux_limit);
  if (!fields_reserved || !Utils::Reserve(field_widths, m_source_batch_columns)) return allocation_error();

  size_t row_bytes{0}, scratch_bytes = 512 * SHANNON_KB;

  // One representative per group: a null flag plus the packed value per column.
  for (size_t i = 0; i < m_source_batch_columns; ++i) {
    Field *field = m_batch_col_chunks[i].source_field();
    if (!field) continue;

    const size_t width = m_batch_col_chunks[i].width();
    fields.push_back(field);
    field_widths.push_back(width);
    row_bytes += 1 + width;
    scratch_bytes += 2 * SHANNON_KB * (width + 1);
  }

  // The join finishes publishing the key set before it initializes this
  // aggregate. Workers only read it and keep their own selection buffers.
  double expected_groups = m_expected_hash_groups;
  size_t key_set_column{SIZE_MAX};
  if (m_strategy == AggregateStrategy::HASH && m_join_key_set && m_join_key_set->IsReady() &&
      !m_join_key_set->IsDisabled()) {
    auto it = std::find(fields.begin(), fields.end(), m_join_key_set_field);
    if (it == fields.end()) return -1;

    // For a single key the captured domain bounds group count exactly.
    // For composite groups assume uniform coverage for sizing only. Skew
    // remains safe because allocations are bounded and can spill or retry.
    if (m_group_key_fields.size() == 1) {
      expected_groups = std::min(expected_groups, static_cast<double>(m_join_key_set->size()));
    } else {
      Optimizer::ColumnEstimate stats;
      if (Optimizer::PlanningStatistics::Column(thd(), m_join_key_set_field, &stats) &&
          stats.non_null_distinct_values > 0) {
        const double coverage = std::min(1.0, m_join_key_set->size() / stats.non_null_distinct_values);
        expected_groups = std::ceil(expected_groups * coverage);
      }
      if (thd()->is_error()) return 1;
    }
    key_set_column = it - fields.begin();
    scratch_bytes += Parallel::ParallelSource::kBatchRows * sizeof(uint32_t);
  }

  // Check the source's claim count before compiling expression programs.
  std::unique_ptr<Parallel::ParallelSource> source;
  if (!Utils::Allocation([&] { source = m_batch_source->CreateParallelSource(&m_aux_memory, fields); }))
    return allocation_error();

  if (thd()->is_error()) return 1;

  if (!source) {
    const int buffered = BufferHashInput(row_bytes);
    if (buffered != 0) return buffered;
    if (!Utils::Allocation([&] {
          source =
              std::make_unique<Parallel::MaterializedSource>(&m_aux_memory, m_buffered_input, m_buffered_rows, fields);
        }))
      return allocation_error();
    expected_groups = m_buffered_rows;
  }
  if (!source || source->MaxThreads() < 2) return -1;

  const size_t available_workers = Parallel::WorkersForSource(
      *source, std::min<size_t>(Parallel::MaxThreads(thd()), ResMgmt::work_governor().parallel_limit()));
  if (available_workers < 2) return -1;

  if (!m_vectorizer.can_vectorize_curr_grp || thd()->is_error()) return thd()->is_error() ? 1 : -1;

  if (!Utils::Reserve(group_columns, m_group_key_fields.size()) || !Utils::Reserve(ranks, m_group_key_fields.size()) ||
      !Utils::Reserve(programs, m_vectorizer.aggregate_infos.size()) ||
      !Utils::Reserve(inputs, m_vectorizer.aggregate_infos.size()))
    return allocation_error();

  // Group columns: dictionary-coded columns are ordered by their rank table.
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

  // Aggregate programs: COUNT(field) can read the column directly.
  for (const auto &info : m_vectorizer.aggregate_infos) {
    if (info.type != Item_sum::COUNT_FUNC && info.type != Item_sum::SUM_FUNC && info.type != Item_sum::AVG_FUNC)
      return -1;

    programs.emplace_back(&m_aux_memory);
    size_t count_col{SIZE_MAX};
    // COUNT(field) supports encoded strings without evaluating them as numbers.
    if (info.type == Item_sum::COUNT_FUNC && info.source_field && !info.value_expr) {
      auto it = std::find(fields.begin(), fields.end(), info.source_field);
      if (it == fields.end()) return -1;

      count_col = it - fields.begin();
    }

    // SUM and AVG of the same bare field share its decoded batch. Keep
    // distinct aggregate slots for merging, spilling and finalization.
    const size_t index = inputs.size();
    size_t program = index;
    if (info.type != Item_sum::COUNT_FUNC && info.source_field && !info.value_expr) {
      for (size_t prior = 0; prior < index; ++prior) {
        const auto &other = m_vectorizer.aggregate_infos[prior];
        if (other.type != Item_sum::COUNT_FUNC && other.source_field == info.source_field && !other.value_expr) {
          program = prior;
          break;
        }
      }
    }

    if (count_col == SIZE_MAX && program == index) {
      if (info.value_expr && info.expression.compiled()) {
        if (!programs.back().CopyProgram(info.expression)) return -1;
      } else if (!programs.back().Compile(info.item->get_arg(0)))
        return -1;
    }

    size_t prefix = SIZE_MAX, longest = 0;
    for (size_t prior = 0; prior < index; ++prior) {
      const size_t length = programs.back().PrefixLength(programs[prior]);
      if (length && programs.back().row_bytes() == programs[prior].row_bytes()) {
        program = inputs[prior].program;
        break;
      }
      if (length > longest) {
        prefix = prior;
        longest = length;
      }
    }
    inputs.push_back({count_col, program, prefix});
    scratch_bytes += programs.back().row_bytes() * SHANNON_KB + 4096;
  }

  std::shared_ptr<const Compress::Dictionary::OrderRanks> distinct_ranks;
  if (m_try_distinct) {
    if (inputs.size() != 1 || inputs.front().count_column == SIZE_MAX || group_columns.empty()) return -1;

    Field *field = fields[inputs.front().count_column];
    switch (field->type()) {
      case MYSQL_TYPE_TINY:
      case MYSQL_TYPE_SHORT:
      case MYSQL_TYPE_INT24:
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_LONGLONG:
      case MYSQL_TYPE_NEWDATE:
        break;
      case MYSQL_TYPE_STRING:
      case MYSQL_TYPE_VARCHAR: {
        auto dict = m_batch_dictionaries.find(field);
        if (dict == m_batch_dictionaries.end()) return -1;

        distinct_ranks = dict->second->order_ranks(field->charset(), field->type() == MYSQL_TYPE_STRING);
        if (!distinct_ranks) return -1;
        break;
      }
      default:
        return -1;
    }
  }

  const bool scan_keys = key_set_column != SIZE_MAX && VectorizedFilterIterator::PushJoinKeysToScan(
                                                           source.get(), m_join_key_set_field, *m_join_key_set);

  // Negotiate before pricing worker scratch. No intervening filter,
  // other aggregate or inner grouping field may observe the collapsed rows.
  auto *lookup = dynamic_cast<detail::LookupJoinSource *>(source.get());
  const bool partial_count = lookup && key_set_column == SIZE_MAX && group_columns.size() == 1 &&
                             m_group_key_fields.front().encoding == GroupKeyField::Encoding::kInt32 &&
                             inputs.size() == 1 && inputs.front().count_column != SIZE_MAX &&
                             !m_vectorizer.aggregate_infos.front().item->has_with_distinct() &&
                             lookup->EnablePartialCount(group_columns.front(), inputs.front().count_column);

  // Worst-case encoded key for one row: a null flag per group column plus its
  // value. Reserved once per worker so the row loop never grows the string.
  size_t group_key_bytes{0};
  for (size_t k = 0; k < group_columns.size(); ++k) {
    group_key_bytes += 1 + (ranks[k] ? sizeof(uint32_t) : field_widths[group_columns[k]]);
  }

  // One encoded key and an optional dense slot per batch position.
  scratch_bytes += group_key_bytes + Parallel::ParallelSource::kBatchRows * sizeof(uint32_t);
  scratch_bytes += source->LocalStateBytes();
  const double local_group_bytes =
      sizeof(PartialMap::value_type) + row_bytes + programs.size() * sizeof(PartialValue) + group_key_bytes;
  size_t workers = std::min(available_workers, m_hash_memory_limit / (scratch_bytes + 128 * SHANNON_KB));
  if (workers < 2) return -1;

  bool inject_failure{false}, tiny_budget{false}, inject_retry{false};
  DBUG_EXECUTE_IF("rapid_parallel_worker_failure", { inject_failure = true; });

  DBUG_EXECUTE_IF("rapid_parallel_tiny_budget", { tiny_budget = true; });

  DBUG_EXECUTE_IF("rapid_parallel_serial_retry", { inject_retry = true; });

  DEBUG_SYNC(thd(), "rapid_before_parallel_workers");

  // The serial path grows its hash grant as groups accumulate, but a parallel
  // split must size every worker's partition before the first row. Grow now
  // when the expected group set would leave each partition spilling; otherwise
  // the split pays repeated flush/merge cycles just to reclaim the headroom
  // that the serial path claims lazily.
  if (!tiny_budget && expected_groups > 0 && local_group_bytes > 0.0 && std::isfinite(local_group_bytes)) {
    const double group_need_d = static_cast<double>(expected_groups) * local_group_bytes;
    if (std::isfinite(group_need_d) && group_need_d > 0.0 && group_need_d <= static_cast<double>(SIZE_MAX / 2)) {
      const size_t group_need = static_cast<size_t>(std::ceil(group_need_d));
      const size_t scratch_total = workers <= SIZE_MAX / scratch_bytes ? workers * scratch_bytes : SIZE_MAX;
      // The parallel partial maps carry per-group pool/map metadata beyond
      // the raw estimate; request double the group bytes so a 4-way split does
      // not spill four small partitions and then merge them again.
      const size_t desired_hash =
          group_need <= (SIZE_MAX - scratch_total) / 2 ? group_need * 2 + scratch_total : SIZE_MAX;
      if (desired_hash > m_hash_memory_limit && m_aux_memory.limit() <= SIZE_MAX - desired_hash) {
        const size_t wanted_total = desired_hash + m_aux_memory.limit();
        Utils::Allocation([&] {
          ResMgmt::grow_query_memory(m_memory_reservation, ResMgmt::QueryMemoryOperator::kHashAggregate, wanted_total,
                                     this);
        });
        const size_t granted = m_memory_reservation.bytes();
        if (granted > m_aux_memory.limit()) {
          m_hash_memory_limit = granted - m_aux_memory.limit();
          workers = std::min(available_workers, m_hash_memory_limit / (scratch_bytes + 128 * SHANNON_KB));
          if (workers < 2) return -1;
        }
      }
    }
  }

  auto admission = ResMgmt::work_governor().try_acquire_parallel_workers(workers, 2);
  if (!admission) return -1;
  workers = admission.size();
  // Workers share the coordinator arena budget left after constructing the empty group table.
  if (!m_hash_arena) m_hash_arena = CreateHashArena();
  if (!m_hash_arena) return allocation_error();

  ut_a(m_hash_arena->groups.empty());

  if (m_hash_arena->memory.used_bytes() >= m_hash_memory_limit) return -1;
  const size_t share = (m_hash_memory_limit - m_hash_arena->memory.used_bytes()) / workers;
  if (share <= scratch_bytes) return -1;

  const size_t worker_limit =
      tiny_budget ? std::min<size_t>(64 * SHANNON_KB, share - scratch_bytes) : share - scratch_bytes;
  if (worker_limit > SIZE_MAX / workers) return -1;

  // Each scan worker owns its map, allocation budget and spill file.
  using SharedMemory = ParallelOutput::SharedGrowthMemory;
  using WorkerGroups = ParallelOutput::WorkerGroups;
  std::pmr::list<WorkerGroups> partials(&m_aux_memory);
  if (!Utils::Allocation([&] {
        for (size_t w = 0; w < workers; ++w) {
          auto memory = std::allocate_shared<SharedMemory>(std::pmr::polymorphic_allocator<SharedMemory>(&m_aux_memory),
                                                           worker_limit);
          partials.emplace_back(std::move(memory));
        }
      }))
    return allocation_error();

  // Partition files stream whole groups, so one page of buffering is enough and
  // keeps every worker's descriptor inside the shared auxiliary budget.
  constexpr size_t partition_buffer_bytes{IO_SIZE};
  for (auto &part : partials) {
    if (!part.file_charge.try_acquire(&m_aux_memory, sizeof(HashSpillFile) + partition_buffer_bytes))
      return allocation_error();
  }

  // Transfer small final maps from the worker grant to auxiliary memory after
  // join. Leave room for canonical keys, representative rows and spill readers.
  const size_t retain_limit = (m_aux_memory.limit() - m_aux_memory.used()) / 2 / workers;

  // Prefer resident output for larger group sets and exact DISTINCT.
  // Actual spills still use the ordinary partial-file merge.
  const double expected_bytes = expected_groups * local_group_bytes;
  const bool partitioned =
      !group_columns.empty() &&
      (m_try_distinct || m_buffered_input || tiny_budget ||
       (expected_bytes > std::min(retain_limit, worker_limit) && expected_bytes <= worker_limit * workers));
  std::pmr::vector<WorkerGroups *> partitions(&m_aux_memory);
  if (!Utils::Reserve(partitions, workers)) return allocation_error();

  // Direct addressing for small dictionary products (including NULL), or
  // dense integer keys. The directory is optional and charged to each map.
  const bool integer_key =
      group_columns.size() == 1 && m_group_key_fields.front().encoding == GroupKeyField::Encoding::kInt32;
  const size_t slot_limit = worker_limit / (16 * sizeof(PartialGroup *));
  size_t domain{0};
  if (!tiny_budget && integer_key && expected_groups >= 1 && expected_groups < slot_limit) {
    domain = static_cast<size_t>(expected_groups) + 1;
  } else if (!tiny_budget && !group_columns.empty() && group_columns.size() <= 2) {
    domain = 1;
    for (const auto &order : ranks) {
      if (!order || order->ranks.size() >= slot_limit / domain) {
        domain = 0;
        break;
      }

      domain *= order->ranks.size() + 1;
    }
  }

  // Dictionary-coded grouping columns address a dense domain through rank
  // tables. Cache the code-to-slot mapping once so the row loop does not
  // re-walk the rank tables and bounds checks for every row.
  std::pmr::vector<size_t> dense_address(&m_aux_memory);
  size_t dense_columns{0};
  constexpr size_t kMaxDenseAddressEntries{64 * SHANNON_KB};
  if (!tiny_budget && domain > 0 && !integer_key && group_columns.size() <= 2) {
    if (group_columns.size() == 1 && ranks[0] != nullptr) {
      const auto &r0 = ranks[0]->ranks;
      if (r0.size() <= kMaxDenseAddressEntries && ShannonBase::Utils::Reserve(dense_address, r0.size())) {
        for (const uint32_t rank : r0) {
          dense_address.push_back(rank < r0.size() ? static_cast<size_t>(rank) + 1 : SIZE_MAX);
        }
        dense_columns = 1;
      }
    } else if (group_columns.size() == 2 && ranks[0] != nullptr && ranks[1] != nullptr) {
      const auto &r0 = ranks[0]->ranks;
      const auto &r1 = ranks[1]->ranks;
      if (!r1.empty() && r0.size() <= kMaxDenseAddressEntries / r1.size() &&
          ShannonBase::Utils::Reserve(dense_address, r0.size() * r1.size())) {
        const size_t width = r1.size() + 1;
        for (const uint32_t rank0 : r0) {
          for (const uint32_t rank1 : r1) {
            dense_address.push_back(rank0 < r0.size() && rank1 < r1.size()
                                        ? (static_cast<size_t>(rank0) + 1) * width + static_cast<size_t>(rank1) + 1
                                        : SIZE_MAX);
          }
        }
        dense_columns = 2;
      }
    }
  }

  // Lookup joins often produce a run of matches for one integer key.
  // Reduce COUNT(field) before probing the map, including zero-count
  // runs from a left join. Keep the earliest representative by ordinal.
  const bool count_runs = !m_try_distinct && !partial_count && partitioned && domain && integer_key &&
                          inputs.size() == 1 && inputs[0].count_column != SIZE_MAX;
  for (auto &part : partials) {
    partitions.push_back(&part);
    if (m_try_distinct) {
      // Bound the hint when the optimizer overestimates the number of groups.
      const size_t cap = worker_limit / (8 * sizeof(WorkerGroups::DistinctValue));
      const size_t hint = static_cast<size_t>(std::clamp(1.5 * expected_groups / workers, 0.0, double(cap)));
      if (!Utils::Allocation([&] {
            part.distinct.emplace(&part.memory);
            part.distinct->reserve(hint);
          }))
        return part.memory.last_failure() == ResMgmt::AllocationFailure::kPoolExhausted ? allocation_error() : -1;
    }
    if (domain && !Utils::Allocation([&] { part.slots.resize(domain); })) return allocation_error();

    if (partitioned && !tiny_budget && expected_groups > 0) {
      const size_t expected = static_cast<size_t>(expected_groups);
      const size_t per_partition = (expected + workers - 1) / workers;
      if (per_partition <= SIZE_MAX - per_partition / 4)
        ShannonBase::Utils::Allocation([&] { part.groups->reserve(per_partition + per_partition / 4); });
    }
  }

  const auto flush = [&](WorkerGroups &part, THD *worker) {
    auto &groups = part.groups;
    if (!part.file) {
      part.file.reset(new (std::nothrow) HashSpillFile(thd(), std::move(part.file_charge), partition_buffer_bytes));
      if (!part.file || !part.file->valid()) return true;
    }

    auto *file = part.file.get();
    ResMgmt::SpillIoScope io(worker, file->file.fd());
    if (!io) return true;

    const auto write = [&](const void *data, size_t bytes) { return !file->file.append(data, bytes); };
    for (const auto &entry : *groups) {
      if (worker->killed) return true;

      const auto &group = entry.second;
      if (write(&group.ordinal, sizeof(group.ordinal)) || write(group.row.data(), row_bytes)) return true;

      for (const auto &value : group.values) {
        my_decimal sum;
        if (value.Get(&sum) || write(&value.count, sizeof(value.count)) || TransferDecimal(&sum, true, write))
          return true;
      }

      ++file->records;
    }

    std::fill(part.slots.begin(), part.slots.end(), nullptr);
    groups.reset();
    part.group_pool.release();
    groups.emplace(&part.group_pool);
    return false;
  };

  std::atomic<bool> retry{false};
  bool count_scan = false;
  if (partial_count &&
      !Utils::Allocation([&] { count_scan = lookup->PrepareCountScan(thd(), group_columns.front(), expected_groups); }))
    return allocation_error();

  if (thd()->is_error() || thd()->killed) return 1;
  // PrepareCountScan proved the group column is the outer table's primary key
  // and the outer source visits each row once, so every emitted row is already
  // a distinct group. Skip key encoding and the group map.
  const bool unique_groups =
      partial_count && count_scan && lookup->OuterKeyUnique() && partitioned && !tiny_budget && !m_hash_output_order;
  const bool has_count_column =
      std::any_of(inputs.begin(), inputs.end(), [](const AggregateInput &in) { return in.count_column != SIZE_MAX; });
  std::atomic<uint64_t> input_rows{0}, local_spills{0};
  const auto run = Parallel::WorkerScheduler::ScheduleParallel(
      thd(), admission, [&](size_t worker_index, THD *worker, const std::atomic<bool> &cancelled) -> const char * {
        if (inject_failure && worker_index == 0) return "Rapid injected parallel worker failure";

        // Copy the shared programs into the worker's own scratch arena.
        ResMgmt::BoundedMemoryResource scratch(scratch_bytes);
        struct BatchValues {
          const int128_t *numbers{nullptr};
          const uint8_t *nulls{nullptr};
          unsigned scale{0};
        };
        std::pmr::vector<BatchValues> values(&scratch);
        std::pmr::vector<VectorizedExpression> expressions(&scratch);
        std::pmr::vector<uint8_t> agg_is_count(&scratch);
        if (!Utils::Allocation([&] {
              values.resize(programs.size());
              agg_is_count.resize(programs.size());
            }) ||
            !ShannonBase::Utils::Reserve(expressions, programs.size()) || !ShannonBase::Utils::Allocation([&] {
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

        for (size_t a = 0; a < programs.size(); ++a) {
          agg_is_count[a] = m_vectorizer.aggregate_infos[a].type == Item_sum::COUNT_FUNC ? uint8_t{1} : uint8_t{0};
        }

        std::pmr::string key(&scratch);
        if (!ShannonBase::Utils::Reserve(key, group_key_bytes)) {
          retry.store(true, std::memory_order_relaxed);
          return nullptr;
        }

        std::pmr::vector<uint32_t> key_set_rows(&scratch);
        if (key_set_column != SIZE_MAX && !Utils::Reserve(key_set_rows, Parallel::ParallelSource::kBatchRows)) {
          retry.store(true, std::memory_order_relaxed);
          return nullptr;
        }
        std::pmr::vector<uint32_t> row_slots(&scratch);
        const bool use_dense_slots = dense_columns != 0;
        if (use_dense_slots && !Utils::Reserve(row_slots, Parallel::ParallelSource::kBatchRows)) {
          retry.store(true, std::memory_order_relaxed);
          return nullptr;
        }

        auto &part = *partitions[worker_index];
        bool io_error{false};
        bool local_retry{false};
        const auto request_retry = [&] {
          local_retry = true;
          return true;
        };
        const Parallel::ParallelResult scan = source->Execute(worker, &scratch, cancelled, [&](const DataChunk &batch) {
          const auto &chunks = batch.columns;
          const size_t rows = batch.rows;
          const auto &input = batch.selection;
          const auto &ordinals = batch.ordinals;
          if (cancelled.load(std::memory_order_acquire)) return false;

          if (inject_retry) retry.store(true, std::memory_order_relaxed);
          if (retry.load(std::memory_order_relaxed)) return request_retry();

          if (key_set_column != SIZE_MAX) {
            if (key_set_column >= chunks.size() || chunks[key_set_column].source_field() != m_join_key_set_field ||
                !GetRowsByJoinKeySet(*m_join_key_set, chunks[key_set_column], input.empty() ? rows : input.size(),
                                     input, key_set_rows)) {
              return request_retry();
            }
            if (key_set_rows.empty()) return false;
          }

          const auto &selection = key_set_column != SIZE_MAX ? key_set_rows : input;
          const size_t selected = selection.empty() ? rows : selection.size();
          if (!selected) return false;
          for (size_t a = 0; a < expressions.size(); ++a) {
            if (inputs[a].count_column != SIZE_MAX) continue;
            auto &view = values[a];
            if (inputs[a].program != a) {
              view = values[inputs[a].program];
              continue;
            }
            const auto *prior = inputs[a].prefix == SIZE_MAX ? nullptr : &expressions[inputs[a].prefix];
            if (!expressions[a].EvaluateWithPrefix(chunks, selected, &selection, prior) ||
                !expressions[a].GetResultView(&view.numbers, &view.nulls, &view.scale)) {
              return request_retry();
            }
          }

          if (unique_groups) {
            constexpr size_t kCancelCheckMask{127};
            if (!ShannonBase::Utils::Grow(part.unique, part.unique.size() + selected)) return request_retry();
            const auto &count_chunk = chunks.back();
            if (!count_chunk.valid() || count_chunk.width() != sizeof(uint32_t)) return request_retry();
            for (size_t pos = 0; pos < selected; ++pos) {
              if ((pos & kCancelCheckMask) == 0 && cancelled.load(std::memory_order_acquire)) return false;
              const size_t row = selection.empty() ? pos : selection[pos];
              if (!ShannonBase::Utils::Allocation([&] {
                    part.unique.emplace_back(&part.group_pool);
                    PartialGroup &group = part.unique.back();
                    group.ordinal = ordinals[row];
                    group.row.reserve(row_bytes);
                    group.values.resize(expressions.size());
                    for (size_t col = 0; col < fields.size(); ++col) {
                      const auto &chunk = chunks[col];
                      const bool null = chunk.nullable_fast(row);
                      group.row.push_back(null ? 1 : 0);
                      if (null)
                        group.row.insert(group.row.end(), chunk.width(), 0);
                      else
                        group.row.insert(group.row.end(), chunk.data_fast(row), chunk.data_fast(row) + chunk.width());
                    }
                    uint32_t count{0};
                    std::memcpy(&count, count_chunk.data_fast(row), sizeof(count));
                    group.values.front().count = count;
                  }))
                return request_retry();
            }
            input_rows.fetch_add(selected, std::memory_order_relaxed);
            return false;
          }

          const auto encode = [&](size_t row, std::pmr::string &key) {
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
                  return request_retry();
                }

                const uint32_t rank = ranks[k]->ranks[code];
                key.append(reinterpret_cast<const char *>(&rank), sizeof(rank));
              } else
                key.append(reinterpret_cast<const char *>(chunk.data_fast(row)), chunk.width());
            }

            return false;
          };
          const auto address = [&](size_t row) -> size_t {
            if (!domain) return SIZE_MAX;
            if (dense_columns != 0) {
              if (dense_columns == 1) {
                const auto &chunk = chunks[group_columns[0]];
                if (!chunk.nullable_fast(row)) {
                  uint32_t code;
                  std::memcpy(&code, chunk.data_fast(row), sizeof(code));
                  return code < ranks[0]->ranks.size() ? dense_address[code] : SIZE_MAX;
                }
              } else {
                const auto &c0 = chunks[group_columns[0]];
                const auto &c1 = chunks[group_columns[1]];
                if (!c0.nullable_fast(row) && !c1.nullable_fast(row)) {
                  uint32_t code0, code1;
                  std::memcpy(&code0, c0.data_fast(row), sizeof(code0));
                  std::memcpy(&code1, c1.data_fast(row), sizeof(code1));
                  const size_t n0 = ranks[0]->ranks.size(), n1 = ranks[1]->ranks.size();
                  return code0 < n0 && code1 < n1 ? dense_address[static_cast<size_t>(code0) * n1 + code1] : SIZE_MAX;
                }
              }
            }

            size_t index{0};
            for (size_t k = 0; k < group_columns.size(); ++k) {
              const auto &chunk = chunks[group_columns[k]];
              if (!integer_key) index *= ranks[k]->ranks.size() + 1;
              if (chunk.nullable_fast(row)) {
                if (integer_key) return SIZE_MAX;

                continue;
              }

              uint32_t code;
              std::memcpy(&code, chunk.data_fast(row), sizeof(code));
              if (integer_key) return code < domain ? code : SIZE_MAX;

              const auto &rank = ranks[k]->ranks;
              if (code >= rank.size() || rank[code] >= rank.size()) return SIZE_MAX;

              index += rank[code] + 1;
            }

            return index;
          };
          // Once the small dictionary domain is populated, reduce a
          // column at a time. A missing slot or earlier representative
          // needs the normal insertion path for the entire batch.
          constexpr size_t kSmallDomain = 32;
          bool reduce_dense = use_dense_slots && domain <= kSmallDomain && !has_count_column &&
                              selected <= Parallel::ParallelSource::kBatchRows;
          if (reduce_dense) {
            row_slots.resize(selected);
            for (size_t pos = 0; pos < selected; ++pos) {
              const size_t row = selection.empty() ? pos : selection[pos];
              const size_t slot = address(row);
              if (slot >= domain || !part.slots[slot] || ordinals[row] < part.slots[slot]->second.ordinal) {
                reduce_dense = false;
                break;
              }
              row_slots[pos] = static_cast<uint32_t>(slot);
            }
          }
          if (reduce_dense) {
            for (size_t a = 0; a < expressions.size(); ++a) {
              const auto &view = values[a];
              std::array<int128_t, kSmallDomain> sums{};
              std::array<size_t, kSmallDomain> counts{};
              if (agg_is_count[a]) {
                for (size_t pos = 0; pos < selected; ++pos) counts[row_slots[pos]] += !view.nulls[pos];
              } else {
                for (size_t pos = 0; pos < selected; ++pos) {
                  if (view.nulls[pos]) continue;
                  const size_t slot = row_slots[pos];
                  ++counts[slot];
                  if (SHANNON_ADD_OVERFLOW(sums[slot], view.numbers[pos], &sums[slot])) return request_retry();
                }
              }
              for (size_t slot = 0; slot < domain; ++slot) {
                if (!counts[slot]) continue;
                auto &dst = part.slots[slot]->second.values[a];
                if (!agg_is_count[a] && dst.Add(sums[slot], view.scale)) return request_retry();
                dst.count += counts[slot];
              }
            }
            input_rows.fetch_add(selected, std::memory_order_relaxed);
            return false;
          }

          for (size_t pos = 0; pos < selected; ++pos) {
            const size_t row = selection.empty() ? pos : selection[pos];
            const size_t slot = address(row);
            auto **entry = slot == SIZE_MAX ? nullptr : &part.slots[slot];
            auto *node = entry ? *entry : nullptr;
            if (!node) {
              if (encode(row, key)) return true;
              auto &groups = part.groups;
              auto &groups_memory = part.group_pool;
              auto &partition_memory = part.memory;
              auto it = groups->find(key);
              if (it == groups->end()) {
                // Construct everything before publishing the entry. An allocation
                // refusal cannot partly apply this row and hence permits a spill/retry.
                const auto insert = [&]() {
                  return ShannonBase::Utils::Allocation([&] {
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
                  if (partition_memory.last_failure() == ResMgmt::AllocationFailure::kPoolExhausted) return true;

                  if (m_try_distinct || groups->empty()) {
                    return request_retry();
                  }

                  if (flush(part, worker)) {
                    io_error = true;
                    return true;
                  }

                  ++local_spills;
                  if (!insert()) {
                    if (partition_memory.last_failure() == ResMgmt::AllocationFailure::kPoolExhausted) return true;

                    return request_retry();
                  }
                }
              }

              node = &*it;
              if (entry) *entry = node;
            }

            auto &group = node->second;
            if (ordinals[row] < group.ordinal) {
              group.ordinal = ordinals[row];
              size_t offset{0};
              for (size_t col = 0; col < fields.size(); ++col) {
                const auto &chunk = chunks[col];
                const bool null = chunk.nullable_fast(row);
                group.row[offset++] = null;
                if (!null) std::memcpy(group.row.data() + offset, chunk.data_fast(row), chunk.width());

                offset += chunk.width();
              }
            }

            if (m_try_distinct) {
              const auto &chunk = chunks[inputs.front().count_column];
              if (!chunk.nullable_fast(row)) {
                uint64_t value{0};
                if (chunk.width() > sizeof(value)) return request_retry();

                std::memcpy(&value, chunk.data_fast(row), chunk.width());
                if (distinct_ranks) {
                  if (value >= distinct_ranks->ranks.size() || distinct_ranks->ranks[value] == UINT32_MAX)
                    return request_retry();
                  value = distinct_ranks->ranks[value];
                }
                if (!Utils::Allocation([&] { group.values[0].count += part.distinct->insert({node, value}).second; })) {
                  if (part.memory.last_failure() == ResMgmt::AllocationFailure::kPoolExhausted) return true;
                  return request_retry();
                }
              }
              continue;
            }

            if (partial_count || count_runs) {
              uint32_t count;
              if (partial_count)
                std::memcpy(&count, chunks.back().data_fast(row), sizeof(count));
              else {
                const auto &column = chunks[inputs[0].count_column];
                count = !column.nullable_fast(row);
                while (slot != SIZE_MAX && pos + 1 < selected) {
                  const size_t next = selection.empty() ? pos + 1 : selection[pos + 1];
                  if (ordinals[next] < ordinals[row] || address(next) != slot) break;
                  count += !column.nullable_fast(next);
                  ++pos;
                }
              }
              group.values[0].count += count;
              continue;
            }
            // Accumulate this row's contributions into the group partials.
            if (!has_count_column) {
              for (size_t a = 0; a < expressions.size(); ++a) {
                const auto &view = values[a];
                if (view.nulls[pos]) continue;

                auto &accumulator = group.values[a];
                ++accumulator.count;
                if (!agg_is_count[a] && accumulator.Add(view.numbers[pos], view.scale)) return request_retry();
              }
            } else {
              for (size_t a = 0; a < expressions.size(); ++a) {
                const auto &view = values[a];
                const size_t column = inputs[a].count_column;
                if (column != SIZE_MAX ? chunks[column].nullable_fast(row) : view.nulls[pos]) continue;

                auto &accumulator = group.values[a];
                ++accumulator.count;
                if (!agg_is_count[a] && accumulator.Add(view.numbers[pos], view.scale)) return request_retry();
              }
            }
          }

          input_rows.fetch_add(selected, std::memory_order_relaxed);
          return false;
        });

        if (cancelled.load(std::memory_order_acquire)) return nullptr;

        if (io_error) return "Rapid parallel partial spill failed";
        if (local_retry || scan == Parallel::ParallelResult::kSerialRetry) {
          retry.store(true, std::memory_order_relaxed);
          return nullptr;
        }

        if (scan == Parallel::ParallelResult::kError) return "Rapid parallel scan failed";

        return nullptr;
      });
  if (thd()->opt_trace.is_started()) {
    Opt_trace_object wrapper(&thd()->opt_trace);
    Opt_trace_object trace(&thd()->opt_trace, "rapid_parallel_aggregate");
    trace.add("workers", static_cast<ulonglong>(workers))
        .add("input_rows", static_cast<ulonglong>(input_rows.load()))
        .add("local_spills", static_cast<ulonglong>(local_spills.load()))
        .add("partitioned", partitioned)
        .add("private_maps", true)
        .add("buffered_rows", static_cast<ulonglong>(m_buffered_rows))
        .add("lookup_partial_count", partial_count)
        .add("lookup_count_scan", count_scan)
        .add("lookup_unique_groups", unique_groups)
        .add("count_distinct", m_try_distinct)
        .add("hash_memory_limit", static_cast<ulonglong>(m_hash_memory_limit))
        .add("worker_limit", static_cast<ulonglong>(worker_limit))
        .add("scratch_bytes", static_cast<ulonglong>(scratch_bytes))
        .add("retain_limit", static_cast<ulonglong>(retain_limit))
        .add("plan_groups", static_cast<ulonglong>(m_expected_hash_groups))
        .add("expected_groups", static_cast<ulonglong>(expected_groups))
        .add("domain", static_cast<ulonglong>(domain));
  }
  if (run == Parallel::ScheduleResult::kError) return 1;

  if (run == Parallel::ScheduleResult::kRetry || retry.load()) {
    RAPID_COUNT(query_parallel_fallbacks_total, 1);
    return SHANNON_EOF;
  }

  RAPID_COUNT(query_parallel_tasks_total, source->MaxThreads());
  if (!input_rows.load()) {
    if (m_try_distinct) return -1;

    source->CommitStats();
    // A scalar aggregate still owes one row. Reuse the normal empty-input
    // handling in Read() without advancing the foreground cursor.
    m_seen_eof = true;
    return m_strategy == AggregateStrategy::HASH ? SHANNON_SUCCESS : SHANNON_EOF;
  }
  if (m_try_distinct && tiny_budget) return -1;
  if (!m_try_distinct) admission.reset();
  m_parallel_output = true;
  if (tiny_budget) {
    m_hash_memory_limit = std::min<size_t>(m_hash_memory_limit, 64 * SHANNON_KB);
    m_hash_arena->memory.set_limit_bytes(m_hash_memory_limit);
  }

  if (key_set_column != SIZE_MAX && thd()->opt_trace.is_started()) {
    Opt_trace_object trace(&thd()->opt_trace);
    trace.add_alnum("decision", "rapid_join_key_set_filter")
        .add_alnum("outcome", "parallel")
        .add("scan_keys", scan_keys)
        .add("key_set_size", m_join_key_set->size())
        .add("rows_after", input_rows.load());
  }

  RAPID_COUNT(query_parallel_rows_total, input_rows.load());
  RAPID_COUNT(query_parallel_spills_total, local_spills.load());

  // Merge resident partials by key after the scan, without SQL row conversion.
  // Preserve first-appearance order by sorting references instead of rebuilding
  // the groups and converting their decimal accumulators on the coordinator.
  Field *order_field{nullptr};
  size_t order_offset{0};
  if (m_hash_output_order && !m_hash_output_order->next && group_columns.size() == 1) {
    const size_t column = group_columns.front();
    Field *field = fields[column];
    Item *item = (*m_hash_output_order->item)->real_item();
    if ((field->type() == MYSQL_TYPE_LONG || field->type() == MYSQL_TYPE_LONGLONG) &&
        item->type() == Item::FIELD_ITEM && down_cast<Item_field *>(item)->field == field) {
      order_field = field;
      for (size_t i = 0; i < column; ++i) order_offset += field_widths[i] + 1;
    }
  }

  if (partitioned && !tiny_budget && local_spills.load() == 0 && (!m_hash_output_order || order_field)) {
    size_t count{0};
    for (const auto &part : partials) count += unique_groups ? part.unique.size() : part.groups->size();

    auto output = std::unique_ptr<ParallelOutput>(new (std::nothrow) ParallelOutput(&m_aux_memory));
    if (output && Utils::Reserve(output->order, count)) {
      const auto find_owner = [&](size_t index, const std::pmr::string &key) -> PartialGroup * {
        for (size_t prior = 0; prior < index; ++prior) {
          auto &map = *partitions[prior]->groups;
          auto match = map.find(key);
          if (match != map.end()) return &match->second;
        }
        return nullptr;
      };
      output->order.resize(count);
      if (m_try_distinct) {
        // Each pair contributes in the first worker containing it. Keys are
        // canonical (including collation ranks), but node addresses are local.
        // Only the owning worker writes its counts. All sets stay immutable.
        const auto dedup = Parallel::WorkerScheduler::ScheduleParallel(
            thd(), admission, [&](size_t index, THD *, const std::atomic<bool> &cancelled) -> const char * {
              auto &local = *partitions[index];
              // The maps stay structurally immutable until the coordinator
              // compacts these disjoint slices in the same iteration order.
              size_t offset = 0;
              for (size_t prev = 0; prev < index; ++prev) offset += partitions[prev]->groups->size();
              for (const auto &entry : *local.groups) {
                if (cancelled.load(std::memory_order_relaxed)) return nullptr;
                output->order[offset++] = find_owner(index, entry.first);
              }
              for (const auto &pair : *local.distinct) {
                if (cancelled.load(std::memory_order_relaxed)) break;
                for (size_t prev = 0; prev < index; ++prev) {
                  if (partitions[prev]->distinct->contains(pair)) {
                    --pair.entry->second.values.front().count;
                    break;
                  }
                }
              }
              return nullptr;
            });
        if (dedup == Parallel::ScheduleResult::kError) return 1;
        admission.reset();
        if (dedup != Parallel::ScheduleResult::kSuccess) {
          m_parallel_output = false;
          return -1;
        }
        for (auto &part : partials) part.distinct.reset();
      }

      size_t read = 0, written = 0;
      output->fields = std::move(fields);
      output->widths = std::move(field_widths);
      for (size_t index = 0; index < workers; ++index) {
        auto &part = *partitions[index];
        if (unique_groups) {
          for (auto &group : part.unique) output->order[written++] = &group;
          continue;
        }
        for (auto &[key, group] : *part.groups) {
          if (thd()->killed) return 1;
          auto *target = m_try_distinct ? output->order[read++] : find_owner(index, key);
          if (!target) {
            output->order[written++] = &group;
            continue;
          }
          if (group.ordinal < target->ordinal) {
            target->ordinal = group.ordinal;
            std::memcpy(target->row.data(), group.row.data(), row_bytes);
          }
          for (size_t a = 0; a < group.values.size(); ++a) {
            const auto &src = group.values[a];
            if (!src.count) continue;
            auto &dst = target->values[a];
            if ((dst.count && src.scale != dst.scale) || SHANNON_ADD_OVERFLOW(dst.total, src.total, &dst.total)) {
              m_parallel_output = false;
              return -1;
            }
            dst.scale = src.scale;
            dst.count += src.count;
          }
        }
      }

      output->order.resize(written);
      std::sort(output->order.begin(), output->order.end(), [&](const PartialGroup *a, const PartialGroup *b) {
        if (order_field) {
          const bool a_null = a->row[order_offset], b_null = b->row[order_offset];
          const int cmp =
              a_null != b_null
                  ? (a_null ? -1 : 1)
                  : (a_null ? 0 : order_field->cmp(a->row.data() + order_offset + 1, b->row.data() + order_offset + 1));
          if (cmp) return m_hash_output_order->direction == ORDER_DESC ? cmp > 0 : cmp < 0;
        }

        return a->ordinal < b->ordinal;
      });

      output->partitions.splice(output->partitions.end(), partials);
      if (m_try_distinct && thd()->opt_trace.is_started()) {
        Opt_trace_object trace(&thd()->opt_trace);
        trace.add_alnum("decision", "rapid_parallel_distinct").add("groups", output->order.size());
      }
      m_buffered_input.reset();
      m_resident_partitions = std::move(output);
      m_stats.rows_in += input_rows.load();
      source->CommitStats();
      return SHANNON_SUCCESS;
    }
    // The unique-key path keeps its partials only in part.unique; the map
    // merge below cannot recover them.
    if (unique_groups) return allocation_error();
  }

  if (m_try_distinct) {
    m_parallel_output = false;
    return -1;
  }

  // The workers have joined. Transfer the resident maps' share of the existing
  // grant to auxiliary memory until each partition has been merged. Writing
  // these maps to disk just to satisfy a static split doubles the handoff IO.
  size_t retained{0};
  size_t partial_groups{0};
  for (auto &part : partials) {
    if (tiny_budget && part.memory.used() > retain_limit && flush(part, thd()))
      return ReportHashSpillError("could not write parallel partials");

    retained += part.memory.used();
    partial_groups += part.groups->size();
  }
  // The serial build grows its arena at batch boundaries. During parallel
  // merge the first partition must coexist with the remaining partial maps.
  // Request that headroom before the first insertion can start a spill.
  if (!tiny_budget && partial_groups) {
    const size_t per_group = HashGroupFixedBytes(programs.size()) + row_bytes + group_key_bytes;
    const size_t current = m_memory_reservation.bytes();
    if (per_group && partial_groups <= (SIZE_MAX - current) / per_group) {
      const size_t wanted = current + partial_groups * per_group;
      Utils::Allocation([&] {
        ResMgmt::grow_query_memory(m_memory_reservation, ResMgmt::QueryMemoryOperator::kHashAggregate, wanted, this);
      });

      const size_t grant = m_memory_reservation.bytes();
      if (grant < current || m_hash_memory_limit > current) return allocation_error();
      m_hash_memory_limit = MergeArenaBudget(m_hash_memory_limit, current, grant);
      m_aux_memory.set_limit(grant - m_hash_memory_limit);
    }
  }

  const size_t aux_share = retain_limit * workers;
  size_t transferred = !tiny_budget && retained > aux_share ? retained - aux_share : 0;

  const size_t arena_used = m_hash_arena->memory.used_bytes();
  if (thd()->opt_trace.is_started()) {
    Opt_trace_object trace(&thd()->opt_trace);
    trace.add_alnum("decision", "rapid_partial_merge")
        .add("grant", m_memory_reservation.bytes())
        .add("hash_limit", m_hash_memory_limit)
        .add("arena_used", arena_used)
        .add("retained", retained)
        .add("transferred", transferred);
  }
  if (arena_used > m_hash_memory_limit || transferred > m_hash_memory_limit - arena_used) return allocation_error();

  ut_ad(transferred <= m_hash_memory_limit - arena_used);

  m_hash_memory_limit -= transferred;
  m_hash_arena->memory.set_limit_bytes(m_hash_memory_limit);
  m_aux_memory.set_limit(m_memory_reservation.bytes() - m_hash_memory_limit);
  const auto return_share = [&](size_t available) {
    const size_t bytes = std::min(transferred, available);
    transferred -= bytes;
    m_hash_memory_limit += bytes;
    m_aux_memory.set_limit(m_memory_reservation.bytes() - m_hash_memory_limit);
    if (m_hash_arena) m_hash_arena->memory.set_limit_bytes(m_hash_memory_limit);
  };

  auto restore_grant = create_scope_guard([&] {
    for (auto &part : partials) {
      part.groups.reset();
      part.retained_charge.reset();
    }

    return_share(transferred);
  });

  for (auto &part : partials) {
    if (!part.retained_charge.try_acquire(&m_aux_memory, part.memory.used())) return allocation_error();
  }

  // One reusable column set and row image to decode a worker partial.
  const size_t packed_capacity = ComputeRowSizeUpperBound(m_tables);
  std::pmr::vector<ColumnChunk> row_chunks(&m_aux_memory);
  std::pmr::vector<uchar> row(&m_aux_memory);
  if (!ShannonBase::Utils::Reserve(row_chunks, fields.size()) || !ShannonBase::Utils::Allocation([&] {
        for (auto *field : fields) row_chunks.emplace_back(field, 1, &m_aux_memory);
        row.resize(row_bytes);
      }))
    return allocation_error();

  if (!PrepareBudgetedString(&m_hash_representative_scratch, &m_hash_representative_storage, packed_capacity)) return 1;

  // Merges one worker partial into the coordinator's groups.
  auto merge = [&](SpillGroupState &state) -> int {
    // Rebuild the row from the worker's column-major image.
    ResetAggregateNullRows(m_tables);
    size_t offset{0};
    for (size_t i = 0; i < fields.size(); ++i) {
      auto &chunk = row_chunks[i];
      chunk.clear();
      const bool null = row[offset++];
      if (!chunk.add(row.data() + offset, chunk.width(), null) || RestoreFieldFromChunk(fields[i], chunk, 0)) return 1;

      offset += chunk.width();
    }

    if (BuildHashGroupKey(&state.key) || StoreFromTableBuffers(m_tables, &m_hash_representative_scratch)) return 1;

    if (!ShannonBase::Utils::Allocation([&] {
          state.representative_row.assign(m_hash_representative_scratch.ptr(),
                                          m_hash_representative_scratch.ptr() + m_hash_representative_scratch.length());
        }))
      return allocation_error();

    // Captured per group so spill output keeps the ORDER BY order.
    for (ORDER *order = m_hash_output_order; order; order = order->next) {
      Field *field = down_cast<Item_field *>((*order->item)->real_item())->field;
      if (!ShannonBase::Utils::Allocation([&] { state.order_values.emplace_back(&m_aux_memory); }))
        return allocation_error();

      auto &value = state.order_values.back();
      value.is_null = field->is_null();
      if (!value.is_null && !ShannonBase::Utils::Allocation([&] {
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
      auto &slot = m_hash_spill_partitions[partition];
      if (slot == nullptr) slot = CreateHashSpillFile();
      if (slot == nullptr || WriteHashSpillState(slot.get(), state)) return kFatalError;
    }

    return SHANNON_SUCCESS;
  };

  // Combine worker partials. The smallest input ordinal supplies the representative row.
  for (auto &part : partials) {
    auto &file = part.file;
    if (file && file->RewindForRead()) return ReportHashSpillError("could not rewind parallel partials");

    SpillGroupState state(&m_aux_memory);
    if (!Utils::Reserve(state.aggregates, programs.size())) return allocation_error();

    auto entry = part.groups->begin();
    const uint64_t records = file ? file->records : 0;
    for (uint64_t i = 0; i < records || entry != part.groups->end(); ++i) {
      if (thd()->killed) {
        thd()->send_kill_message();
        return 1;
      }

      state.aggregates.clear();
      state.order_values.clear();

      // Spilled partials are replayed first, then the entries still in memory.
      if (i < records) {
        ResMgmt::SpillIoScope io(thd(), file->file.fd());
        if (!io) return 1;

        const auto read = [&](void *p, size_t n) { return !file->file.read(p, n); };
        if (read(&state.first_ordinal, sizeof(state.first_ordinal)) || read(row.data(), row.size())) return 1;

        for (size_t j = 0; j < programs.size(); ++j) {
          auto &value = state.aggregates.emplace_back(&m_aux_memory);
          if (read(&value.count, sizeof(value.count)) || TransferDecimal(&value.decimal_sum, false, read)) return 1;
        }
      } else {
        const auto &group = (entry++)->second;
        state.first_ordinal = group.ordinal;
        std::copy(group.row.begin(), group.row.end(), row.begin());

        for (const auto &partial : group.values) {
          auto &value = state.aggregates.emplace_back(&m_aux_memory);
          value.count = partial.count;
          if (partial.Get(&value.decimal_sum)) return 1;
        }
      }

      for (size_t j = 0; j < programs.size(); ++j) {
        auto &value = state.aggregates[j];
        value.has_value = value.count != 0;
        value.decimal_value = m_vectorizer.aggregate_infos[j].type != Item_sum::COUNT_FUNC;
      }

      if (int error = merge(state)) return error;
    }

    const size_t released = part.memory.used();
    part.groups.reset();
    part.retained_charge.reset();
    return_share(released);
    file.reset();
  }

  m_stats.rows_in += input_rows.load();
  m_stats.hash_spill_partitions += local_spills.load();

  const int result = m_hash_spilled ? FinalizeHashSpill() : 0;
  if (!result) source->CommitStats();
  return result;
}
}  // namespace Executor
}  // namespace ShannonBase
