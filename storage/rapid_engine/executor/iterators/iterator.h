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
/** The basic iterator class for IMCS. All specific iterators are all inherited
 * from this. The iterator is used to iterate the rows of a table or the result of a query.
 * and it originally comes from mysql executor iterators. The iterator is used to iterate
 * the rows of a table or the result of a query. The iterator is used to iterate the rows
 * of a table or the result of a query.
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
#include <vector>
#include "include/my_inttypes.h"
#include "sql-common/my_decimal.h"
#include "sql/field.h"
#include "sql_string.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"

#include "sql/iterators/basic_row_iterators.h"
#include "sql/iterators/row_iterator.h"

#include "storage/rapid_engine/executor/executor.h"
#include "storage/rapid_engine/executor/iterators/expression_iterator.h"
#include "storage/rapid_engine/imcs/predicate.h"
#include "storage/rapid_engine/include/rapid_arch_inf.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/utils/SIMD.h"
#include "storage/rapid_engine/utils/utils.h"
class Field;
class Item;
namespace ShannonBase {
namespace Compress {
class Dictionary;
}
namespace Executor {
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

inline bool AllocationError(const char *buffer) {
  my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), buffer);
  return true;
}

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

/**
 * Common software counters for vectorized operators.
 *
 * Hardware PMCs (cycles/instructions/LLC/branch misses) intentionally stay in
 * the perf harness; reading perf_event counters in every hot loop would distort
 * the very path we are trying to measure.
 */
struct VectorizedOperatorStats {
  size_t rows_in{0};
  size_t rows_out{0};
  size_t batches{0};
  size_t row_materializations{0};
  size_t bytes_copied{0};
  size_t simd_rows{0};
  size_t scalar_fallback_rows{0};
  size_t expression_batch_rows{0};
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
  void Reset() {
    m_finished = false;
    m_invalid = false;
    m_deferred_recorded = false;
  }
  void Invalidate() { m_invalid = true; }
  // The optimizer's estimate for this operator's output, -1 when unknown.
  double estimate() const { return m_estimate; }
  // The two-phase read outcome, carried next to the cardinality observation so
  // that a plan can be audited after the fact without re-running it.
  // deferred_bytes_per_row is what the first pass actually skipped: a
  // dictionary-encoded column travels as a 4-byte code, not as its value.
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

class ColumnChunk {
 public:
  // ColumnChunk is deliberately single-consumer. Parallel operators must own
  // disjoint chunks/partitions and merge at an operator boundary; sharing one
  // chunk between workers is not supported. This keeps the hot append path free
  // of per-value atomics.
  // ctor
  ColumnChunk(Field *mysql_fld, size_t size, ResMgmt::BoundedMemoryResource *memory = nullptr);

  // Same, but with an explicit element width instead of the IMCS normalized
  // width. Callers that store a full MySQL record image (Field::pack_length())
  // rather than IMCS column bytes must use this: for VARCHAR/CHAR the two
  // differ (normalized_length() is the 4-byte dictionary id), and silently
  // clamping a record image to 4 bytes loses the value.
  ColumnChunk(Field *mysql_fld, size_t size, size_t field_width, ResMgmt::BoundedMemoryResource *memory = nullptr);

  // Destructor (default is fine since we use smart pointers)
  virtual ~ColumnChunk() = default;

  // Copy ctor operator
  ColumnChunk(const ColumnChunk &other);

  // Copy assignment operator
  ColumnChunk &operator=(const ColumnChunk &other);

  // Move constructor
  ColumnChunk(ColumnChunk &&other) noexcept;

  // Move assignment operator
  ColumnChunk &operator=(ColumnChunk &&other) noexcept;

  inline bool valid() const { return m_source_fld && (m_cols_buffer.get() != nullptr); }
  // An empty chunk is valid input; a failed one must stop the operator.
  inline bool failed() const { return m_source_fld != nullptr && m_cols_buffer.get() == nullptr; }

  // A deferred chunk keeps its column identity but carries no values for this batch.
  static ColumnChunk Deferred(Field *mysql_fld);
  inline bool deferred() const noexcept { return m_deferred; }
  void defer() noexcept;
  inline void undefer() noexcept { m_deferred = false; }
  // set the row-indexth is null.
  inline void set_null(size_t index) {
    assert(m_null_mask.get());
    assert(index < m_chunk_size);
    ShannonBase::Utils::Util::bit_array_set(m_null_mask.get(), index);
  }

  // to tell indexth is null or not.
  inline bool nullable(size_t index) const {
    assert(m_null_mask.get());
    assert(index < m_chunk_size);
    return ShannonBase::Utils::Util::bit_array_get(m_null_mask.get(), index);
  }

  // Hot-path version: uses cached raw pointer + bitwise ops, no bounds check.
  // Caller guarantees index < m_chunk_size and m_null_mask_data is valid.
  inline bool nullable_fast(size_t index) const {
    return ShannonBase::Utils::Util::bit_array_get_fast(m_null_mask_data, index);
  }

  // Hot-path version: uses cached raw pointer, no atomic load for assert.
  // Caller guarantees index < current batch size (stable during PopulateCurrentRow).
  inline const uchar *data_fast(size_t index) const { return m_cols_buffer_data + (index * m_field_width); }

  bool add(const uchar *data, size_t length, bool null);
  bool add_batch(const std::vector<std::pair<const uchar *, size_t>> &data_batch, const std::vector<bool> &null_flags);

  // Append one row without repeated metadata lookups. Single-consumer only.
  bool append_from(const ColumnChunk &source, size_t source_row);

  // Append a dense range [source_row, source_row + count) in one memcpy.
  // Same layout required (source field, width); returns false otherwise so the
  // caller can fall back to append_from() per row.
  bool append_range_from(const ColumnChunk &source, size_t source_row, size_t count);

  // Append `count` rows taken from `source` at `rows[i]`, or densely when `rows`
  // is null. Used by transports that copy between two different tables, where
  // only the element width has to agree, so append_range_from() cannot be used.
  bool append_rows_from(const ColumnChunk &source, const uint32_t *rows, size_t count);

  // Non-NULL rows in [from, from + count). Null bits are not counted by width.
  size_t count_non_null(size_t from, size_t count) const;

  // Compact rows in-place according to a monotonically increasing selection.
  // Used by batch-preserving filters; no temporary column buffers are needed.
  template <typename Allocator>
  bool gather_in_place(const std::vector<uint32_t, Allocator> &selection, size_t *bytes_moved = nullptr) {
    return GatherRows(selection.data(), selection.size(), bytes_moved);
  }

  inline uchar *mutable_data_base() noexcept { return m_cols_buffer_data; }
  inline uint8_t *mutable_null_mask_data() noexcept { return m_null_mask_data; }

  // Remove the last row. The null bit is cleared as well: append_from() and
  // gather_in_place() write the data bytes of a reused slot but not necessarily
  // its null bit, so leaving a stale 1 behind would resurrect a NULL under the
  // next value written there.
  inline bool remove() {
    if (m_current_size == 0) return true;
    --m_current_size;
    // Same indexing as bit_array_get_fast(): byte = n >> 3, bit = n & 7.
    if (m_null_mask_data != nullptr) m_null_mask_data[m_current_size >> 3] &= ~(1 << (m_current_size & 7));
    return true;
  }

  inline const uchar *data(size_t index) const {
    assert(index < m_current_size);
    return m_cols_buffer.get() + (index * m_field_width);
  }

  inline uchar *mutable_data(size_t index) {
    assert(index < m_current_size);
    return m_cols_buffer.get() + (index * m_field_width);
  }

  inline bool empty() const { return m_current_size == 0; }

  inline bool full() const { return m_current_size >= m_chunk_size; }

  inline size_t size() const { return m_current_size; }

  inline size_t capacity() const { return m_chunk_size; }

  inline size_t width() const { return m_field_width; }

  inline size_t remaining() const { return m_chunk_size - m_current_size; }

  inline enum_field_types field_type() const { return m_type; }

  inline Field *source_field() const { return m_source_fld; }

  inline uint field_index() const { return m_field_index; }
  inline TABLE *table() const { return m_table; }

  /**
   * Logical reset only. Every append explicitly sets or resets its null bit and
   * overwrites every byte of a non-NULL fixed-width value, so clearing the whole
   * capacity here only burns memory bandwidth on the analytical hot path.
   */
  inline void clear() noexcept {
    m_current_size = 0;
    m_reduction.reset();
    m_deferred = false;
  }

  /**
   * A consumer that only needs COUNT/SUM/MIN/MAX of a bit-packed column can ask
   * the producer to reduce the codes in storage instead of materialising them.
   * The producer fills reduction() and leaves the value buffer untouched; a
   * chunk that did not get reduced simply keeps carrying values, which the
   * consumer still accepts.
   */
  inline void set_reduce_mask(uint8_t mask) noexcept { m_reduce_mask = mask; }
  inline uint8_t reduce_mask() const noexcept { return m_reduce_mask; }
  inline bool has_reduction() const noexcept { return m_reduction.rows != 0; }
  inline PackedReduction &mutable_reduction() noexcept { return m_reduction; }
  inline const PackedReduction &reduction() const noexcept { return m_reduction; }

  void resize(size_t new_size) {
    assert(new_size <= m_chunk_size);
    m_current_size = new_size;
  }

  bool reserve(size_t additional_space) { return (m_current_size + additional_space) <= m_chunk_size; }

  // Grow the backing buffers while preserving existing rows. Capacity is an
  // execution detail and must not be constrained by optimizer estimates.
  bool grow(size_t new_capacity);

  // Rebinds the chunk. Returns false when its backing buffers could not be allocated;
  // the chunk is then invalid, not throwing.
  bool reset(Field *mysql_fld, size_t chunk_size);

  size_t compact();

  struct MemoryUsage {
    size_t data_buffer_bytes;
    size_t null_mask_bytes;
    size_t total_bytes;
    double utilization_ratio;
  };

  MemoryUsage get_memory_usage() const {
    MemoryUsage usage{};
    usage.data_buffer_bytes = m_chunk_size * m_field_width;
    usage.null_mask_bytes = (m_chunk_size + 7) / 8;
    usage.total_bytes = usage.data_buffer_bytes + usage.null_mask_bytes + sizeof(*this);

    size_t current = m_current_size;
    usage.utilization_ratio = m_chunk_size > 0 ? static_cast<double>(current) / m_chunk_size : 0.0;

    return usage;
  }

  inline ShannonBase::bit_array_t *get_null_mask() const { return m_null_mask.get(); }

 private:
  bool GatherRows(const uint32_t *selection, size_t count, size_t *bytes_moved);
  bool initialize_buffers();

  void copy_from(const ColumnChunk &other);

  void swap(ColumnChunk &other);

 private:
  // The Field this chunk was built from. Valid for as long as that Field's
  // TABLE is: every ColumnChunk in the tree lives inside an iterator or a
  // RapidCursor, all of which are torn down with the statement that opened the
  // TABLE, so no chunk outlives its source. Writers still needing the Field
  // (VectorizedHashJoinIterator's output columns, the decimal SIMD extract/
  // restore helpers) may hold it directly; only do so from a chunk you know is
  // still bound to a live statement.
  ResMgmt::BoundedMemoryResource *m_memory{nullptr};
  Field *m_source_fld;

  // Cached copies of the two metadata items read on the hot path, so that
  // identifying a column costs no pointer chase through m_source_fld. Both are
  // taken from that same Field, so they share its lifetime exactly -- they are
  // a speed shortcut, not a way to outlive it.
  uint16_t m_field_index{0};
  TABLE *m_table{nullptr};

  // data type in mysql.
  enum_field_types m_type{MYSQL_TYPE_NULL};

  size_t m_field_width{0};

  // current rows number of this chunk.
  size_t m_current_size{0};

  // VECTOR_WIDTH
  size_t m_chunk_size{0};

  // to keep the every column data in VECTOR_WIDTH count. the order is same with field order.
  struct BufferDeleter {
    ResMgmt::BoundedMemoryResource *memory{nullptr};
    ResMgmt::PoolMemoryResource pool;
    size_t bytes{0};
    void operator()(uchar *pointer) const {
      if (!pointer) return;
      auto *base = pointer - sizeof(bit_array_t);
      if (memory)
        memory->deallocate(base, bytes, alignof(bit_array_t));
      else
        const_cast<ResMgmt::PoolMemoryResource &>(pool).deallocate(base, bytes, alignof(bit_array_t));
    }
  };
  using Buffer = std::unique_ptr<uchar[], BufferDeleter>;
  Buffer allocate_buffer(size_t capacity);
  Buffer m_cols_buffer{nullptr, BufferDeleter{}};

  // Cached raw pointer to m_cols_buffer data — avoids unique_ptr::get() on hot path.
  uchar *m_cols_buffer_data{nullptr};

  // null bitmap of all data in this Column Chunk.
  struct NullMaskDeleter {
    void operator()(bit_array_t *pointer) const {
      if (pointer) pointer->~BitArray();
    }
  };
  std::unique_ptr<bit_array_t, NullMaskDeleter> m_null_mask{nullptr};

  // Cached raw pointer to m_null_mask->data — avoids unique_ptr::get() + ->data
  // indirection on the nullable hot path.
  uint8_t *m_null_mask_data{nullptr};

  // COUNT/SUM/MIN/MAX bits this consumer wants from a packed column, and what
  // the producer accumulated for the current batch.
  uint8_t m_reduce_mask{0};
  PackedReduction m_reduction;

  // Set while the batch deliberately leaves this column to complete_projection().
  bool m_deferred{false};
};

/**
 * Usage examples for ColumnChunkOper:
 *
 * ColumnChunk chunk(...);
 *
 * // Sum operation
 * double sum = ColumnChunkOper::Sum<double>(chunk, row_count);
 *
 * // Non-null count
 * size_t non_null_count = ColumnChunkOper::CountNonNull(chunk, row_count);
 *
 * // Filter operation using filter_func_t
 * std::vector<size_t> indices;
 * filter_func_t pred = [](const uchar* data) {
 *     return *reinterpret_cast<const int*>(data) > 100;
 * };
 * size_t filtered_count = ColumnChunkOper::Filter(chunk, row_count, pred, indices);
 *
 * // Filter operation using template version
 * std::vector<size_t> indices2;
 * size_t filtered_count2 = ColumnChunkOper::Filter<int>(chunk, row_count,
 *     [](int val) { return val > 100; }, indices2);
 *
 * // Memory usage statistics
 * ColumnChunkOper::PrintMemoryUsage(chunk);
 */
class ColumnChunkOper {
 public:
  // Constructors / Destructor
  ColumnChunkOper() = default;
  ~ColumnChunkOper() = default;

  // Disable copy & move operations
  ColumnChunkOper(const ColumnChunkOper &) = delete;
  ColumnChunkOper &operator=(const ColumnChunkOper &) = delete;
  ColumnChunkOper(ColumnChunkOper &&) = delete;
  ColumnChunkOper &operator=(ColumnChunkOper &&) = delete;

  /**
   * @brief Compute the sum of all non-null values in the column.
   * @tparam T - arithmetic type (int, double, etc.)
   * @param chunk - input column data
   * @param row_count - number of rows to process
   */
  template <typename T>
  static T Sum(const ColumnChunk &chunk, size_t row_count) {
#if defined(SHANNON_VECTORIZE_SUPPORT)
    if (row_count == 0 || !chunk.valid()) return T{};
    return Utils::SIMD::sum<T>(reinterpret_cast<const T *>(chunk.data(0)), chunk.get_null_mask()->data, row_count);
#else
    return genericSum<T>(chunk, row_count);
#endif
  }

  /**
   * @brief Count the number of non-null rows.
   * @param chunk - input column data
   * @param row_count - number of rows to process
   */
  static size_t CountNonNull(const ColumnChunk &chunk, size_t row_count) {
    if (!chunk.get_null_mask()) {
      return row_count;  // No null mask means all rows are non-null
    }

    // Use SIMD-optimized popcount if null mask is present
    return Utils::SIMD::count_non_null(chunk.get_null_mask()->data, row_count);
  }

  /**
   * @brief Compute the minimum value in the column (ignoring nulls).
   */
  template <typename T>
  static T Min(const ColumnChunk &chunk, size_t row_count) {
    static_assert(std::is_arithmetic_v<T> || std::is_same_v<std::decay_t<T>, my_decimal>,
                  "T must be arithmetic or my_decimal type");

#if defined(SHANNON_VECTORIZE_SUPPORT)
    return Utils::SIMD::min((T *)chunk.data(0), chunk.get_null_mask()->data, row_count);
#else
    return genericMin<T>(chunk, row_count);
#endif
  }

  /**
   * @brief Compute the maximum value in the column (ignoring nulls).
   */
  template <typename T>
  static T Max(const ColumnChunk &chunk, size_t row_count) {
    static_assert(std::is_arithmetic_v<T> || std::is_same_v<std::decay_t<T>, my_decimal>, "T must be arithmetic type");

#if defined(SHANNON_VECTORIZE_SUPPORT)
    return Utils::SIMD::max((T *)chunk.data(0), chunk.get_null_mask()->data, row_count);
#else
    return genericMax<T>(chunk, row_count);
#endif
  }

  /**
   * @brief Filter rows using a raw pointer-based predicate function.
   * @return number of matched rows
   */
  static size_t Filter(const ColumnChunk &chunk, size_t row_count, filter_func_t predicate,
                       std::vector<size_t> &output_indices) {
    return genericFilter(chunk, row_count, predicate, output_indices);
  }

  /**
   * @brief Filter rows using a templated std::function-based predicate.
   *        If possible, extracts data for SIMD-based filtering.
   */
  template <typename T>
  static size_t Filter(const ColumnChunk &chunk, size_t row_count, std::function<bool(T)> predicate,
                       std::vector<size_t> &output_indices) {
#if defined(SHANNON_VECTORIZE_SUPPORT)
    return Utils::SIMD::filter((T *)chunk.data(0), chunk.get_null_mask()->data, row_count, predicate, output_indices);
#else
    return genericFilter<T>(chunk, row_count, predicate, output_indices);
#endif
  }

  /**
   * @brief Compute the average value (mean) ignoring nulls.
   */
  template <typename T>
  static double Average(const ColumnChunk &chunk, size_t row_count) {
    static_assert(std::is_arithmetic_v<T>, "T must be arithmetic type");

    T sum = Sum<T>(chunk, row_count);
    size_t non_null_count = CountNonNull(chunk, row_count);

    if (non_null_count == 0) return 0.0;
    return static_cast<double>(sum) / non_null_count;
  }

  /**
   * @brief Compute sample standard deviation (N-1 denominator).
   */
  template <typename T>
  static double StdDev(const ColumnChunk &chunk, size_t row_count) {
    static_assert(std::is_arithmetic_v<T>, "T must be arithmetic type");

    double mean = Average<T>(chunk, row_count);
    double sum_sq = 0.0;
    size_t count = 0;

    for (size_t i = 0; i < row_count; ++i) {
      if (!chunk.nullable(i)) {
        const uchar *row_data = chunk.data(i);
        T val = *reinterpret_cast<const T *>(row_data);
        double diff = static_cast<double>(val) - mean;
        sum_sq += diff * diff;
        count++;
      }
    }

    if (count <= 1) return 0.0;
    return std::sqrt(sum_sq / (count - 1));
  }

  /**
   * @brief Print memory usage statistics for the column.
   */
  static void PrintMemoryUsage(const ColumnChunk &chunk) {
    auto usage = chunk.get_memory_usage();
    size_t non_null_count = CountNonNull(chunk, chunk.size());

    printf("Memory Usage:\n");
    printf("  Data Buffer: %zu bytes\n", usage.data_buffer_bytes);
    printf("  Null Mask: %zu bytes\n", usage.null_mask_bytes);
    printf("  Total: %zu bytes\n", usage.total_bytes);
    printf("  Utilization: %.2f%%\n", usage.utilization_ratio * 100);
    printf("  Non-null Count: %zu\n", non_null_count);
    printf("  Null Count: %zu\n", chunk.size() - non_null_count);
  }

 private:
  // === Generic fallback implementations (scalar) ===
  template <typename T>
  static T genericSum(const ColumnChunk &chunk, size_t row_count) {
    T sum = 0;
    for (size_t i = 0; i < row_count; ++i) {
      if (!chunk.nullable(i)) {
        const uchar *row_data = chunk.data(i);
        sum += *reinterpret_cast<const T *>(row_data);
      }
    }
    return sum;
  }

  template <typename T>
  static T genericMin(const ColumnChunk &chunk, size_t row_count) {
    T min_val = std::numeric_limits<T>::max();
    bool found = false;

    for (size_t i = 0; i < row_count; ++i) {
      if (!chunk.nullable(i)) {
        const uchar *row_data = chunk.data(i);
        T val = *reinterpret_cast<const T *>(row_data);
        if (val < min_val) {
          min_val = val;
          found = true;
        }
      }
    }

    return found ? min_val : static_cast<T>(0);
  }

  template <typename T>
  static T genericMax(const ColumnChunk &chunk, size_t row_count) {
    T max_val = std::numeric_limits<T>::lowest();
    bool found = false;

    for (size_t i = 0; i < row_count; ++i) {
      if (!chunk.nullable(i)) {
        const uchar *row_data = chunk.data(i);
        T val = *reinterpret_cast<const T *>(row_data);
        if (val > max_val) {
          max_val = val;
          found = true;
        }
      }
    }

    return found ? max_val : static_cast<T>(0);
  }

  static size_t genericFilter(const ColumnChunk &chunk, size_t row_count, filter_func_t predicate,
                              std::vector<size_t> &output_indices) {
    size_t count = 0;

    for (size_t i = 0; i < row_count; ++i) {
      if (!chunk.nullable(i)) {
        const uchar *row_data = chunk.data(i);
        if (predicate(row_data)) {
          output_indices.push_back(i);
          count++;
        }
      }
    }
    return count;
  }

  template <typename T>
  static size_t genericFilter(const ColumnChunk &chunk, size_t row_count, std::function<bool(T)> predicate,
                              std::vector<size_t> &output_indices) {
    size_t count = 0;

    for (size_t i = 0; i < row_count; ++i) {
      if (!chunk.nullable(i)) {
        const uchar *row_data = chunk.data(i);
        T val = *reinterpret_cast<const T *>(row_data);
        if (predicate(val)) {
          output_indices.push_back(i);
          count++;
        }
      }
    }
    return count;
  }
};

template <>
my_decimal ColumnChunkOper::genericSum<my_decimal>(const ColumnChunk &chunk, size_t row_count);
template <>
my_decimal ColumnChunkOper::genericMin<my_decimal>(const ColumnChunk &chunk, size_t row_count);

template <>
my_decimal ColumnChunkOper::genericMax<my_decimal>(const ColumnChunk &chunk, size_t row_count);

template <>
size_t ColumnChunkOper::genericFilter<my_decimal>(const ColumnChunk &chunk, size_t row_count,
                                                  std::function<bool(my_decimal)> predicate,
                                                  std::vector<size_t> &output_indices);

template <>
my_decimal ColumnChunkOper::Sum<my_decimal>(const ColumnChunk &chunk, size_t row_count);

template <>
my_decimal ColumnChunkOper::Min<my_decimal>(const ColumnChunk &chunk, size_t row_count);

template <>
my_decimal ColumnChunkOper::Max<my_decimal>(const ColumnChunk &chunk, size_t row_count);

template <>
size_t ColumnChunkOper::Filter<my_decimal>(const ColumnChunk &chunk, size_t row_count,
                                           std::function<bool(my_decimal)> predicate,
                                           std::vector<size_t> &output_indices);

template <>
double ColumnChunkOper::Average<my_decimal>(const ColumnChunk &chunk, size_t row_count);

/**
 * Iterators that can deliver columnar data in batches implement this interface.
 * Callers probe via dynamic_cast<BatchReadable*> once during Init();
 */
class BatchReadable {
 public:
  virtual ~BatchReadable() = default;

  // Only a source that delivers IMCS dictionary IDs for this exact Field may
  // expose its dictionary. A row-image batch must return nullptr.
  virtual std::shared_ptr<Compress::Dictionary> Dictionary(const Field *) const { return nullptr; }

  // Called before consuming input. Workers may execute this immutable plan,
  // never the RowIterator itself or its TABLE/Item record buffers.
  virtual std::unique_ptr<Morsel::ParallelSource> CreateParallelSource(ResMgmt::BoundedMemoryResource *,
                                                                       const std::pmr::vector<Field *> &) {
    return {};
  }

  /**
   * Whether this iterator can currently serve ReadBatch() at all.
   *
   * Implementing the interface is a compile-time property; being able to
   * produce columnar batches is a per-execution one. An operator whose retained
   * columns hold full MySQL record images (rather than IMCS normalized column
   * bytes) cannot hand them to a caller that laid out its chunks by
   * Util::normalized_length(). Consumers must check this right after the
   * dynamic_cast probe and stay on the row path when it returns false.
   */
  virtual bool SupportsBatchRead() const { return true; }

  /**
   * True when ReadBatch() can hand a bit-packed column back as a reduction
   * (ColumnChunk::set_reduce_mask()) instead of its values.
   *
   * Only a source that serves whole rows of one scan may answer this: an
   * operator that filters, re-orders or re-encodes rows cannot carry a
   * reduction through, so it keeps the default and the consumer materialises
   * values as usual.
   */
  virtual bool SupportsPackedReduction() const { return false; }

  /**
   * Fill col_chunks with up to `capacity` rows directly from columnar storage.
   * Caller must clear each chunk before calling.
   *
   * Dense input is the exception, not the rule: prefer ReadSelectedBatch() and
   * index physical rows through the selection it returns. Four consumers cannot
   * do that, because each one works on contiguous batch positions rather than on
   * a set of row indexes:
   *   - VectorizedLimitIterator (limit_iterator.cpp) counts and skips a prefix
   *     for OFFSET, and takes a prefix for LIMIT;
   *   - VectorizedRecordIterator (record_iterator.cpp) replays the batch into
   *     MySQL Field buffers, which is the SQL row boundary;
   *   - the aggregate's STREAMING/global reduction and its HASH path with
   *     synthetic expression slots (aggregate_iterator.cpp): reduction kernels
   *     consume contiguous ranges, and the expression slots are appended to the
   *     batch as dense chunks after the child's own columns;
   *   - VectorizedNestedLoopIterator's parallel inner-block ingestion
   *     (nested_loop_iterator.cpp), which sizes one block per capacity.
   * Everything else reads through ReadSelectedBatch(): hash join build and
   * probe, sort, stream, materialize, nested loop, and the HASH aggregate
   * without expression slots.
   *
   * Adding a consumer to this list means copying every column of every row that
   * a filter already rejected. Check whether the operator can consume the
   * selection first.
   *
   * @param col_chunks  Pre-allocated column chunks (caller owns).
   * @param capacity    Maximum rows to fill.
   * @param rows_read   [out] Rows actually written.
   * @return  0                   success, rows_read > 0
   *          HA_ERR_END_OF_FILE  EOF; rows_read may be > 0 (last partial batch)
   *          other               error
   */
  virtual int ReadBatch(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity, size_t &rows_read) = 0;

  /**
   * Selection indexes physical rows in caller-owned chunks. An empty selection
   * means the first rows_read rows are dense. Valid until the next read into
   * these chunks; callers must retain both chunks and selection for lookahead.
   *
   * The default below is dense: it is what an operator that has no sparse
   * representation to offer answers with, and it is what every caller gets when
   * its child is not a filter. VectorizedFilterIterator is currently the only
   * override that returns a non-empty selection -- a filter chain composes one
   * selection into the next, so the sparseness survives a chain but not across
   * an operator in between.
   *
   * Sparse chunks still carry the full row extent: a rejected position holds a
   * NULL placeholder, so a consumer must obey the selection and must not infer
   * row count from chunk size.
   */
  virtual int ReadSelectedBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows_read,
                                std::pmr::vector<uint32_t> &selection) {
    selection.clear();
    return ReadBatch(chunks, capacity, rows_read);
  }

  // Table-level NULL complements cannot be inferred from nullable column values.
  virtual bool BatchNullRow(TABLE *, size_t) const { return false; }
  virtual bool PreservesBatchNullRows() const { return false; }

  /**
   * Push rows [from_row, total_rows) back into an internal lookahead buffer
   * so the next ReadBatch() re-delivers them first.
   *
   * Called by VectorizedAggregateIterator when a GROUP BY boundary is detected
   * inside a batch: rows after the boundary belong to the next group and must
   * not be lost.
   *
   * @return true if the tail could not be buffered. The caller must treat this
   *         as an error: the rows are dropped, and silently continuing would
   *         truncate the query result.
   */
  virtual bool PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row, size_t total_rows) = 0;
};

/**
 * Shared implementation for BatchReadable::PushbackBatchTail(). Copies rows [from_row, total_rows)
 * from `chunks` before any unread rows in `*lookahead_chunks`. With no unread rows, reuse
 * the existing buffer when its layout and capacity permit. Update `*lookahead_start` and
 * `*lookahead_count` only after the new buffered range is complete. A failed prepend leaves
 * the old unread range intact; a failed empty-buffer append resets the state to empty.
 * Callers must abort on failure, since the newly pushed rows were not buffered.
 *
 * Every BatchReadable iterator (table scan, filter, hash join) needs identical pushback logic;
 * this is the single implementation they all call instead of each carrying its own copy.
 *
 * @param bytes_copied  Optional running byte-count accumulator (e.g. an iterator's
 *                       VectorizedOperatorStats::bytes_copied); pass nullptr to skip tracking.
 */
bool PushbackBatchTailShared(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row, size_t total_rows,
                             std::pmr::vector<ColumnChunk> *lookahead_chunks, size_t *lookahead_start,
                             size_t *lookahead_count, size_t *bytes_copied,
                             ResMgmt::BoundedMemoryResource *memory = nullptr);

/**
 * Batch-preserving FILTER adapter.
 *
 * The fast path retains a physical selection. A scan can read predicate columns
 * first and gather other columns only for survivors. ReadBatch is the explicit
 * dense boundary; ReadSelectedBatch leaves the chunks sparse. Unsupported layouts transparently
 * use the ordinary RowIterator path but still return a batch to the parent.
 */
class VectorizedFilterIterator final : public RowIterator, public BatchReadable {
 public:
  /*
   * Batch transport and the tiny execution kernels below are implementation
   * vocabulary of Rapid iterators. Keep them with the iterator abstraction
   * instead of exposing one-header batch/kernel subdirectories whose only
   * consumers are iterators.
   */
  using SelectionVector = std::pmr::vector<uint32_t>;

  VectorizedFilterIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source, Item *condition,
                           double estimated_rows = -1.0);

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
  std::unique_ptr<Morsel::ParallelSource> CreateParallelSource(ResMgmt::BoundedMemoryResource *memory,
                                                               const std::pmr::vector<Field *> &fields) override;
  const VectorizedOperatorStats &stats() const { return m_stats; }
  size_t row_materializations() const { return m_stats.row_materializations; }
  size_t vectorized_predicate_rows() const { return m_stats.simd_rows + m_stats.scalar_fallback_rows; }

 private:
  enum class SimplePredicateOp : uint8_t { NONE = 0, EQ, NE, LT, LE, GT, GE };
  struct SimplePredicate {
    SimplePredicateOp op{SimplePredicateOp::NONE};
    Field *field{nullptr};
    longlong integer_constant{0};
    size_t chunk_idx{static_cast<size_t>(-1)};
    bool valid{false};
  };

  bool CollectConditionFields();
  void CompileSimplePredicate();
  void CompileDictionaryPredicate(Item *condition, bool like_only);
  bool EvaluateDictionaryPredicateBatch(const std::pmr::vector<ColumnChunk> &chunks, size_t rows);
  bool EvaluateSimplePredicateBatch(const std::pmr::vector<ColumnChunk> &chunks, size_t rows);
  bool BuildConditionChunkMap(const std::pmr::vector<ColumnChunk> &chunks);
  bool MaterializeConditionRow(const std::pmr::vector<ColumnChunk> &chunks, size_t row);
  // True when at least one projected column can be deferred to the second pass.
  // The column width is deliberately not a gate: a narrow column under a highly
  // selective predicate still wins (W=7 breaks even at a 30% survival rate), so
  // width only enters the break-even that ReadSelectedBatchImpl() measures --
  // see DeferredBytesPerRow().
  bool HasDeferredColumn(const std::pmr::vector<ColumnChunk> &chunks) const;
  // Bytes per row that the first pass actually skips, measured from the chunks
  // as the scan fills them. A dictionary-encoded column contributes its 4-byte
  // code, so the break-even depends on the encoding and not only on the
  // declared column type. Also refreshes m_late_dictionary_columns.
  size_t DeferredBytesPerRow(const std::pmr::vector<ColumnChunk> &chunks);
  int ReadSelectedBatchImpl(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows_read,
                            std::pmr::vector<uint32_t> &selection);
  int ReadBatchViaRows(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity, size_t &rows_read);
  bool DrainLookahead(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity, size_t *rows_read);

  // Morsel adapter that re-evaluates this filter's predicates per worker.
  class FilterParallelSource final : public Morsel::ParallelSource {
   public:
    explicit FilterParallelSource(ResMgmt::BoundedMemoryResource *memory);

    // Compiles the condition into one program per AND conjunct.
    bool Compile(Item *condition);

    // Morsel::ParallelSource interface
    size_t tasks() const override;
    void CommitStats() override;
    uint64_t max_ordinal() const override { return child->max_ordinal(); }
    size_t extra_scratch_bytes() const override;
    bool needs_serial_retry() const override;
    bool ExecuteImpl(THD *worker, ResMgmt::BoundedMemoryResource *memory, const std::atomic<bool> &cancelled,
                     const Consumer &consume) override;

    std::unique_ptr<Morsel::ParallelSource> child;
    std::pmr::vector<VectorizedExpression> programs;
    std::atomic<bool> retry{false};
  };

  ResMgmt::MemoryBudget::Reservation m_reservation;
  ResMgmt::BoundedMemoryResource m_memory;

  unique_ptr_destroy_only<RowIterator> m_source{nullptr};
  Item *m_condition{nullptr};
  BatchReadable *m_batch_source{nullptr};

  std::pmr::vector<Field *> m_condition_fields;
  std::pmr::vector<size_t> m_condition_chunk_map;
  std::pmr::vector<char> m_condition_decode;

  SelectionVector m_selection;

  std::pmr::vector<uint32_t> m_input_selection;
  std::pmr::vector<TABLE *> m_null_tables;
  std::pmr::vector<uint64_t> m_batch_nulls, m_lookahead_nulls;
  std::pmr::vector<size_t> m_simd_selection;

  SimplePredicate m_simple_predicate;

  std::unique_ptr<Imcs::Predicate> m_dictionary_predicate{nullptr};
  Field *m_dictionary_field{nullptr};
  bool m_dictionary_residual{false};
  VectorizedExpression m_expression{&m_memory};

  std::pmr::vector<ColumnChunk> m_lookahead_chunks;

  size_t m_lookahead_start{0};
  size_t m_lookahead_count{0}, m_batch_capacity{0};
  bool m_replayed_row{false};

  // Two-phase read bookkeeping. The filter's dense boundary copies every
  // surviving row's every column, so deferred projection only pays when the
  // predicate rejects most of the batch. Measured on the first full batch and
  // then held for the rest of the statement.
  size_t m_late_input_rows{0};
  size_t m_late_kept_rows{0};
  // Measured size of the columns the first pass skips. The break-even survival
  // rate is width / (width + second-pass cost), so a wide projection tolerates a
  // survival rate that a narrow one cannot.
  size_t m_late_width{0};
  size_t m_late_dictionary_columns{0};
  bool m_late_decided{false};
  bool m_late_disabled{false};

  VectorizedOperatorStats m_stats;
  CardinalityObservation m_cardinality;
};
}  // namespace Executor
}  // namespace ShannonBase
#endif  //__SHANNONBASE_ITERATOR_H__
