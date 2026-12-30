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

// Software counters for vectorized operators; hardware PMCs stay in the perf harness.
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
  // Single-consumer by design: workers own disjoint chunks, so appends need no atomics.
  ColumnChunk(Field *mysql_fld, size_t size, ResMgmt::BoundedMemoryResource *memory = nullptr);

  // Explicit element width, for callers that retain full MySQL record images.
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
    ut_a(m_null_mask.get());
    ut_a(index < m_chunk_size);
    ShannonBase::Utils::Util::bit_array_set(m_null_mask.get(), index);
  }

  // to tell indexth is null or not.
  inline bool nullable(size_t index) const {
    ut_a(m_null_mask.get());
    ut_a(index < m_chunk_size);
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

  // Off-page columns store their payload in the chunk arena and a slot descriptor in the data buffer.
  bool has_varlen_payloads() const noexcept { return m_varlen_payloads; }
  bool varlen_capable() const noexcept { return m_varlen_capable; }
  bool ensure_payload(size_t additional);
  bool add_varlen(const uchar *data, size_t length, bool null);
  bool set_varlen(size_t index, const uchar *data, size_t length, bool null);
  bool varlen_value(size_t row, const uchar **data, size_t *length) const noexcept;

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
  inline const uint8_t *null_mask_data() const noexcept { return m_null_mask_data; }

  inline const uchar *data(size_t index) const {
    ut_a(index < m_current_size);
    return m_cols_buffer.get() + (index * m_field_width);
  }

  inline uchar *mutable_data(size_t index) {
    ut_a(index < m_current_size);
    return m_cols_buffer.get() + (index * m_field_width);
  }

  inline bool empty() const { return m_current_size == 0; }

  inline bool full() const { return m_current_size >= m_chunk_size; }

  inline size_t size() const { return m_current_size; }

  inline size_t capacity() const { return m_chunk_size; }

  inline size_t width() const { return m_field_width; }

  // True when slots use the CU normalized encoding (native scaled DECIMAL)
  // rather than a raw MySQL record/key image supplied with an explicit width.
  inline bool holds_native_slots() const noexcept { return m_native_slots; }
  inline void set_holds_native_slots(bool native) noexcept { m_native_slots = native; }

  // Bytes needed by a chunk of `capacity` rows: data, null bitmap, descriptor.
  size_t storage_bytes_for(size_t capacity) const noexcept;

  inline size_t remaining() const { return m_chunk_size - m_current_size; }

  inline enum_field_types field_type() const { return m_type; }

  inline Field *source_field() const { return m_source_fld; }

  inline uint field_index() const { return m_field_index; }

  inline TABLE *table() const { return m_table; }

  // Logical reset only: every append rewrites the bytes and null bit it touches.
  inline void clear() noexcept {
    m_current_size = 0;
    m_payload_size = 0;
    m_varlen_payloads = false;
    m_reduction.reset();
    m_deferred = false;
  }

  // Ask the producer to reduce a bit-packed column in storage; a chunk that was
  // not reduced still carries values, which the consumer accepts.
  inline void set_reduce_mask(uint8_t mask) noexcept { m_reduce_mask = mask; }

  inline uint8_t reduce_mask() const noexcept { return m_reduce_mask; }

  inline bool has_reduction() const noexcept { return m_reduction.rows != 0; }

  inline PackedReduction &mutable_reduction() noexcept { return m_reduction; }

  inline const PackedReduction &reduction() const noexcept { return m_reduction; }

  void resize(size_t new_size) {
    ut_a(new_size <= m_chunk_size);
    m_current_size = new_size;
  }

  bool reserve(size_t additional_space) { return (m_current_size + additional_space) <= m_chunk_size; }

  // Grow the backing buffers while preserving existing rows. Capacity is an
  // execution detail and must not be constrained by optimizer estimates.
  bool grow(size_t new_capacity);

  // Rebinds the chunk. Returns false when its backing buffers could not be allocated;
  // the chunk is then invalid, not throwing.
  bool reset(Field *mysql_fld, size_t chunk_size);

  inline ShannonBase::bit_array_t *get_null_mask() const { return m_null_mask.get(); }

  // Sum of the non-null values; T must be arithmetic or my_decimal.
  template <typename T>
  T Sum(size_t row_count) const {
#if defined(SHANNON_VECTORIZE_SUPPORT)
    if (row_count == 0 || !valid()) return T{};
    return Utils::SIMD::sum<T>(reinterpret_cast<const T *>(data(0)), get_null_mask()->data, row_count);
#else
    return genericSum<T>(row_count);
#endif
  }

  // Number of non-null rows in [0, row_count).
  size_t CountNonNull(size_t row_count) const {
    if (!get_null_mask()) {
      return row_count;  // No null mask means all rows are non-null
    }

    // Use SIMD-optimized popcount if null mask is present
    return Utils::SIMD::count_non_null(get_null_mask()->data, row_count);
  }

  // Minimum non-null value.
  template <typename T>
  T Min(size_t row_count) const {
    static_assert(std::is_arithmetic_v<T> || std::is_same_v<std::decay_t<T>, my_decimal>,
                  "T must be arithmetic or my_decimal type");

#if defined(SHANNON_VECTORIZE_SUPPORT)
    return Utils::SIMD::min((T *)data(0), get_null_mask()->data, row_count);
#else
    return genericMin<T>(row_count);
#endif
  }

  // Maximum non-null value.
  template <typename T>
  T Max(size_t row_count) const {
    static_assert(std::is_arithmetic_v<T> || std::is_same_v<std::decay_t<T>, my_decimal>, "T must be arithmetic type");

#if defined(SHANNON_VECTORIZE_SUPPORT)
    return Utils::SIMD::max((T *)data(0), get_null_mask()->data, row_count);
#else
    return genericMax<T>(row_count);
#endif
  }

 private:
  // === Generic fallback implementations (scalar) ===
  template <typename T>
  T genericSum(size_t row_count) const {
    T sum{0};
    for (size_t i = 0; i < row_count; ++i) {
      if (!nullable(i)) {
        const uchar *row_data = data(i);
        sum += *reinterpret_cast<const T *>(row_data);
      }
    }
    return sum;
  }

  template <typename T>
  T genericMin(size_t row_count) const {
    T min_val = std::numeric_limits<T>::max();
    bool found{false};

    for (size_t i = 0; i < row_count; ++i) {
      if (!nullable(i)) {
        const uchar *row_data = data(i);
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
  T genericMax(size_t row_count) const {
    T max_val = std::numeric_limits<T>::lowest();
    bool found{false};

    for (size_t i = 0; i < row_count; ++i) {
      if (!nullable(i)) {
        const uchar *row_data = data(i);
        T val = *reinterpret_cast<const T *>(row_data);
        if (val > max_val) {
          max_val = val;
          found = true;
        }
      }
    }

    return found ? max_val : static_cast<T>(0);
  }

 private:
  bool GatherRows(const uint32_t *selection, size_t count, size_t *bytes_moved);
  bool initialize_buffers();

  void copy_from(const ColumnChunk &other);

  void swap(ColumnChunk &other);

 private:
  // Owning memory resource; nullptr means the default pool.
  ResMgmt::BoundedMemoryResource *m_memory{nullptr};

  // Source Field; valid while the statement that opened its TABLE is alive.
  Field *m_source_fld;

  // Cached (field_index, table) so a column identity costs no pointer chase.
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

  bool m_varlen_capable{false};
  bool m_varlen_payloads{false};
  // Slots follow Util::normalized_length() encoding (native DECIMAL integers).
  bool m_native_slots{true};

  // Per-chunk arena holding materialized off-page payloads for this batch.
  struct PayloadDeleter {
    ResMgmt::BoundedMemoryResource *memory{nullptr};
    ResMgmt::PoolMemoryResource pool;
    size_t bytes{0};

    void operator()(uchar *pointer) const {
      if (!pointer) return;
      if (memory)
        memory->deallocate(pointer, bytes, alignof(uchar));
      else
        const_cast<ResMgmt::PoolMemoryResource &>(pool).deallocate(pointer, bytes, alignof(uchar));
    }
  };

  using PayloadBuffer = std::unique_ptr<uchar[], PayloadDeleter>;
  PayloadBuffer allocate_payload(size_t capacity);
  bool write_varlen_slot(size_t index, const uchar *data, size_t length, bool null);
  PayloadBuffer m_payload{nullptr, PayloadDeleter{}};
  size_t m_payload_size{0};
  size_t m_payload_capacity{0};
};

// Transport batch produced by a parallel source, the analogue of DuckDB's
// DataChunk. `rows` is the physical row extent in `columns`; `selection` holds
// physical row indexes (empty means dense); `ordinals` is indexed by physical
// row and encodes serial input order.
struct DataChunk {
  ResMgmt::BoundedMemoryResource *memory{nullptr};
  std::pmr::vector<ColumnChunk> columns;
  std::pmr::vector<uint32_t> selection;
  std::pmr::vector<uint64_t> ordinals;
  size_t rows{0};

  explicit DataChunk(ResMgmt::BoundedMemoryResource *resource = nullptr)
      : memory(resource), columns(resource), selection(resource), ordinals(resource) {}

  void Reset() {
    for (auto &column : columns) column.clear();
    selection.clear();
    ordinals.clear();
    rows = 0;
  }

  // Binds this chunk to `fields` at `capacity` rows and clears it. Existing
  // columns are reused when the layout already matches; returns false on
  // allocation failure.
  bool Prepare(const std::pmr::vector<Field *> &fields, size_t capacity) {
    bool matches = columns.size() == fields.size();
    if (matches) {
      for (size_t i = 0; i < fields.size(); ++i) {
        if (columns[i].source_field() != fields[i] || columns[i].capacity() < capacity) {
          matches = false;
          break;
        }
      }
    }
    if (!matches) {
      columns.clear();
      if (!ShannonBase::Utils::Reserve(columns, fields.size())) return false;
      for (Field *field : fields) {
        columns.emplace_back(field, capacity, memory);
        if (columns.back().failed()) return false;
      }
    }
    Reset();
    return true;
  }
};

// Explicit `my_decimal` specializations for ColumnChunk's reduction templates.
template <>
my_decimal ColumnChunk::genericSum<my_decimal>(size_t row_count) const;

template <>
my_decimal ColumnChunk::genericMin<my_decimal>(size_t row_count) const;

template <>
my_decimal ColumnChunk::genericMax<my_decimal>(size_t row_count) const;

template <>
my_decimal ColumnChunk::Sum<my_decimal>(size_t row_count) const;

template <>
my_decimal ColumnChunk::Min<my_decimal>(size_t row_count) const;

template <>
my_decimal ColumnChunk::Max<my_decimal>(size_t row_count) const;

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
  virtual bool BatchNullRow(TABLE *, size_t) const { return false; }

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

  std::unique_ptr<Parallel::ParallelSource> CreateParallelSource(ResMgmt::BoundedMemoryResource *memory,
                                                                 const std::pmr::vector<Field *> &fields) override;

  // Local dictionary and date filters preserve physical row positions in
  // ReadSelectedBatch. Correlated/residual filters must rebind each probe.
  BatchReadable *LocalLookupInput(TABLE *table) const;

  // Batch lookup joins compile the condition on the coordinator instead of
  // re-binding TABLE buffers per probe.
  Item *condition() const { return m_condition; }
  BatchReadable *batch_input() const { return m_batch_source; }

  const VectorizedOperatorStats &stats() const { return m_stats; }

  size_t row_materializations() const { return m_stats.row_materializations; }

  size_t vectorized_predicate_rows() const { return m_stats.simd_rows + m_stats.scalar_fallback_rows; }

 private:
  enum class SimplePredicateOp : uint8_t { NONE = 0, EQ, NE, LT, LE, GT, GE, DATE_BETWEEN };

  struct SimplePredicate {
    SimplePredicateOp op{SimplePredicateOp::NONE};
    uint32_t upper_date{0};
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

    std::unique_ptr<Parallel::ParallelSource> child;
    std::pmr::vector<VectorizedExpression> programs;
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

  SelectionVector m_selection;

  std::pmr::vector<uint32_t> m_input_selection;
  std::pmr::vector<TABLE *> m_null_tables;
  std::pmr::vector<uint64_t> m_batch_nulls, m_lookahead_nulls;
  std::pmr::vector<size_t> m_simd_selection;

  SimplePredicate m_simple_predicate;
  bool m_condition_compiled{false};
  Item *m_compiled_condition{nullptr};
  BatchReadable *m_compiled_source{nullptr};

  std::unique_ptr<Imcs::Predicate> m_dictionary_predicate{nullptr};
  Field *m_dictionary_field{nullptr};
  std::shared_ptr<Compress::Dictionary> m_dictionary_cache;
  std::shared_ptr<const std::vector<uint8_t>> m_dictionary_mask;
  std::shared_ptr<Compress::Dictionary> m_dictionary_mask_source;
  uint64_t m_dictionary_mask_generation{0};
  uint8_t m_filter_invocations{0};
  bool m_dictionary_residual{false};
  VectorizedExpression m_expression{&m_memory};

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
#endif  //__SHANNONBASE_ITERATOR_H__
