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
/**
 * Shared iterator infrastructure for Rapid's executor: BatchReadable (the
 * batch-emitting operator interface), batch sizing/statistics helpers, and
 * PushbackBatchTailShared(). The columnar batch types live in
 * iterators/column_chunk.h; each concrete iterator, including the
 * batch-preserving FILTER adapter VectorizedFilterIterator, has its own
 * header and source in this directory.
 */
#ifndef __SHANNONBASE_ITERATOR_H__
#define __SHANNONBASE_ITERATOR_H__

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "include/my_inttypes.h"
#include "sql-common/my_decimal.h"
#include "sql/field.h"
#include "sql/iterators/basic_row_iterators.h"
#include "sql/iterators/row_iterator.h"
#include "sql_string.h"
// Same UNIV_DEBUG choice as univ.i, so ut_ad() stays live for InnoDB headers.
#ifdef NDEBUG
#undef UNIV_DEBUG
#elif !defined UNIV_DEBUG
#define UNIV_DEBUG
#endif
#include "storage/innobase/include/ut0dbg.h"  // ut_a
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/executor/executor.h"
#include "storage/rapid_engine/executor/iterators/column_chunk.h"
#include "storage/rapid_engine/executor/iterators/expression_iterator.h"
#include "storage/rapid_engine/imcs/predicate.h"
#include "storage/rapid_engine/include/rapid_arch_inf.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/optimizer/utils.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"
#include "storage/rapid_engine/utils/SIMD.h"
#include "storage/rapid_engine/utils/utils.h"

class Field;
class Item;

namespace ShannonBase {
namespace Executor {

// Physical row indexes shared by vector batches (empty means dense).
using SelectionVector = std::pmr::vector<uint32_t>;

// Batch sizing hints never affect query semantics or the memory ceiling. Every
// figure comes from rapid_arch_inf.h, so nothing is probed at runtime.
inline size_t SelectBatchRows(size_t row_bytes, size_t available_bytes, size_t live_batches = 1) {
  row_bytes = std::max<size_t>(1, row_bytes);
  live_batches = std::max<size_t>(1, live_batches);

  if (row_bytes > SIZE_MAX / live_batches) return 0;

  const size_t footprint = row_bytes * live_batches;
  const size_t memory_rows = available_bytes / footprint;

  if (memory_rows == 0) return 0;

  // Use only a fraction of L2: keys, null bits and downstream state also need it.
  const size_t cache_bytes = std::max<size_t>(1, CACHE_L2_BYTES / 4);
  size_t rows = std::min<size_t>({8192, memory_rows, std::max<size_t>(1, cache_bytes / footprint)});
  // Whole-byte columns of any width then end at cache/SIMD boundaries. Small
  // grants may serve fewer rows; alignment must never round above the grant.
  const size_t quantum = std::max<size_t>({1, size_t{CACHE_LINE_SIZE}, size_t{SHANNON_SIMD_ALIGN}});

  if (rows >= quantum) rows -= rows % quantum;
  return rows;
}

// Reports an allocation failure through my_error() and returns true so callers
// can propagate the executor's true-means-error convention directly.
inline bool AllocationError(const char *buffer) {
  my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), buffer);
  return true;
}

// Per-row cost of the filter's second materialization pass, in bytes: the
// two-phase read pays off only above width / (width + cost) survival.
inline constexpr size_t kLateSecondPassCost{16};

// Thin forwarding layer over the architecture-dispatched SIMD kernels; keeps
// iterator call sites independent of the selected ISA implementation.
namespace Kernels {
inline Utils::SIMD::SIMDType RuntimeSimdType() { return Utils::SIMD::simd_support(); }

inline bool HasRuntimeSimd() { return RuntimeSimdType() != Utils::SIMD::SIMDType::NONE; }

template <typename T>
inline T Min(const T *data, const uint8_t *null_mask, size_t rows) {
  return Utils::SIMD::min<T>(data, null_mask, rows);
}

template <typename T>
inline T Max(const T *data, const uint8_t *null_mask, size_t rows) {
  return Utils::SIMD::max<T>(data, null_mask, rows);
}

template <typename Allocator>
inline size_t FilterCompareInt32(const int32_t *data, const uint8_t *null_mask, size_t rows, int32_t value,
                                 Utils::SIMD::CompareOp op, std::vector<size_t, Allocator> &selection) {
  return Utils::SIMD::filter_compare_int32(data, null_mask, rows, value, op, selection);
}

template <typename Allocator>
inline size_t FilterCompareInt64(const int64_t *data, const uint8_t *null_mask, size_t rows, int64_t value,
                                 Utils::SIMD::CompareOp op, std::vector<size_t, Allocator> &selection) {
  return Utils::SIMD::filter_compare_int64(data, null_mask, rows, value, op, selection);
}

inline bool CompareUsesSimd(bool is_int32, Utils::SIMD::CompareOp op) {
  return Utils::SIMD::integer_compare_simd(is_int32, op);
}
}  // namespace Kernels

// Software counters for vectorized operators; hardware PMCs stay in the perf harness.
struct VectorizedOperatorStats {
  // Batch and row transport counters.
  size_t rows_in{0};
  size_t rows_out{0};
  size_t batches{0};
  size_t row_materializations{0};
  size_t bytes_copied{0};
  // Evaluation paths: SIMD kernels, scalar fallbacks, and rows handled by a
  // compiled VectorizedExpression batch.
  size_t simd_rows{0};
  size_t scalar_fallback_rows{0};
  size_t expression_batch_rows{0};
  // Hash-table work and spill accounting where the operator uses them.
  size_t hash_probes{0};
  size_t hash_collisions{0};
  size_t spill_rows{0};
  size_t spill_bytes{0};

  double avg_batch_rows() const {
    return batches == 0 ? 0.0 : static_cast<double>(rows_in) / static_cast<double>(batches);
  }
};

/** Execution-local diagnostics only; never reused as optimizer statistics. */
class CardinalityObservation {
 public:
  explicit CardinalityObservation(double estimate = -1.0) : m_estimate(estimate) {}

  // Clears flags and any pending observation for a fresh execution.
  void Reset() {
    m_finished = false;
    m_invalid = false;
    m_deferred_recorded = false;
  }

  // Marks this execution's observation unusable (do not record it).
  void Invalidate() { m_invalid = true; }

  // The optimizer's estimate for this operator's output, -1 when unknown.
  double estimate() const { return m_estimate; }

  // Records the two-phase read outcome; deferred_bytes_per_row counts a dictionary
  // column's code width, not its value width.
  void RecordDeferredRead(size_t deferred_bytes_per_row, size_t input_rows, size_t kept_rows, bool decided,
                          bool enabled, size_t dictionary_columns);
  // A single observation per Init, only after the operator reaches EOF.
  void Finish(THD *thd, const char *operator_name, size_t rows);

 private:
  double m_estimate;
  bool m_finished{false};
  bool m_invalid{false};
  bool m_deferred_recorded{false};
  size_t m_deferred_bytes_per_row{0};
  size_t m_deferred_input_rows{0};
  size_t m_deferred_kept_rows{0};
  size_t m_deferred_dictionary_columns{0};
  bool m_deferred_decided{false};
  bool m_deferred_enabled{false};
};

using filter_func_t = std::function<bool(const uchar *)>;

// Consume the view before reusing scratch. A null data pointer means failure,
// while a stored empty value has a non-null address.
template <class Buffer>
inline std::string_view DecodeDictionaryValue(const Compress::Dictionary &dictionary, uint32 code, Buffer &scratch,
                                              size_t width) {
  const auto view = dictionary.get_view(code);
  if (view.data()) return view;
  if (!Utils::Reserve(scratch, width)) return {};
  scratch.resize(width);
  const auto length = dictionary.get(code, scratch.data(), scratch.size());
  if (!length) return {};
  return {scratch.data(), *length};
}

// Points `value` at `buffer` after reserving room for `bytes` plus headroom.
// Returns false on allocation failure or a size that could overflow String's
// 32-bit length.
inline bool PrepareBudgetedString(String *value, std::pmr::vector<char> *buffer, size_t bytes) {
  if (bytes > UINT32_MAX - 16) return false;
  if (!Utils::Reserve(*buffer, bytes + 16)) return false;
  buffer->resize(bytes + 16);
  value->set(buffer->data(), buffer->size(), &my_charset_bin);
  value->length(0);
  return true;
}

// What a consumer wants from a bit-packed column instead of its values. Scoped
// and explicitly typed: a mask is never read as a plain int by accident, and the
// values combine into the uint8_t mask ColumnChunk stores.
enum class ReduceBit : uint8_t {
  kCount = 1u << 0,
  kSum = 1u << 1,
  kMinMax = 1u << 2,
};

constexpr uint8_t to_mask(ReduceBit bit) noexcept { return static_cast<uint8_t>(bit); }

// Columnar batch interface; callers probe it with dynamic_cast once in Init().
class BatchReadable {
 public:
  virtual ~BatchReadable() = default;

  // Only a source that delivers IMCS dictionary IDs for this exact Field may
  // expose its dictionary. A row-image batch must return nullptr.
  virtual std::shared_ptr<Compress::Dictionary> Dictionary(const Field *) const { return nullptr; }

  // Capability predicate: true when this operator can expose an immutable
  // parallel source. Parallelism is a property of the operator, not its name.
  virtual bool ParallelSource() const { return false; }

  // Called before consuming input. Workers may execute this immutable plan,
  // never the RowIterator itself or its TABLE/Item record buffers.
  virtual std::unique_ptr<Parallel::ParallelSource> CreateParallelSource(ResMgmt::BoundedMemoryResource *,
                                                                         const std::pmr::vector<Field *> &) {
    return {};
  }

  // Whether this execution can serve batches at all: a row-image layout cannot.
  virtual bool SupportsBatchRead() const { return true; }

  // True when a bit-packed column can come back as a reduction instead of values;
  // only a source serving whole rows of one scan can answer this.
  virtual bool SupportsPackedReduction() const { return false; }

  // Dense batch read: fills up to `capacity` rows. Prefer ReadSelectedBatch() --
  // only limit, record, stream/HASH aggregate and nested-loop block ingestion need
  // contiguous positions, and every other consumer here copies rejected rows.
  // Returns 0, HA_ERR_END_OF_FILE (rows_read may be > 0) or an error.
  virtual int ReadBatch(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity, size_t &rows_read) = 0;

  // The selection indexes physical rows; empty means the first rows_read rows are
  // dense. Sparse chunks still span the full row extent, so consumers must obey
  // the selection and never infer the row count from chunk size. Valid until the
  // next read into these chunks.
  virtual int ReadSelectedBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows_read,
                                std::pmr::vector<uint32_t> &selection) {
    selection.clear();
    return ReadBatch(chunks, capacity, rows_read);
  }

  // Table-level NULL complements cannot be inferred from nullable column values.
  // True when `row` is such a complement (an outer-join row with no match for
  // `table`), which carries no column values for that table.
  virtual bool BatchNullRow(TABLE *, size_t) const { return false; }

  // True when this operator records table-level NULL complements so they
  // survive batching; consumers that require them must reject sources that
  // answer false.
  virtual bool PreservesBatchNullRows() const { return false; }

  // Buffers rows [from_row, total_rows) so the next ReadBatch() re-delivers them
  // first. Returning true means the rows are lost and the caller must abort.
  virtual bool PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row, size_t total_rows) = 0;
};

// Shared BatchReadable::PushbackBatchTail(): copies [from_row, total_rows) ahead of
// any unread rows. State is updated only once the new range is complete. Returns
// true when the rows could not be buffered, in which case callers must abort.
bool PushbackBatchTailShared(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row, size_t total_rows,
                             std::pmr::vector<ColumnChunk> *lookahead_chunks, size_t *lookahead_start,
                             size_t *lookahead_count, size_t *bytes_copied,
                             ResMgmt::BoundedMemoryResource *memory = nullptr);

}  // namespace Executor
}  // namespace ShannonBase
#endif  //__SHANNONBASE_ITERATOR_H__
