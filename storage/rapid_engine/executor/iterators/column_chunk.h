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
 * Columnar batch storage types for Rapid's executor operators:
 * ColumnChunk (one column of a batch) and DataChunk (a transport batch
 * between workers or operators). Operator interfaces, batch sizing hints and
 * filter logic live in iterator.h.
 */
#ifndef __SHANNONBASE_COLUMN_CHUNK_H__
#define __SHANNONBASE_COLUMN_CHUNK_H__

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <type_traits>
#include <vector>

#include "include/my_inttypes.h"
#include "sql-common/my_decimal.h"
#include "sql/field.h"
// Same UNIV_DEBUG choice as univ.i, so ut_ad() stays live for InnoDB headers.
#ifdef NDEBUG
#undef UNIV_DEBUG
#elif !defined UNIV_DEBUG
#define UNIV_DEBUG
#endif
#include "storage/innobase/include/ut0dbg.h"  // ut_a
#include "storage/rapid_engine/include/rapid_arch_inf.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"
#include "storage/rapid_engine/utils/SIMD.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {

// One column of a columnar batch: `capacity()` row slots of `width()` bytes,
// plus an optional null bitmap. Slots keep the source encoding (native scaled
// DECIMAL, dictionary id, or an explicit-width MySQL image); callers must
// check holds_native_slots()/width() before reinterpreting the bytes. The
// chunk owns deep copies of its data and is single-consumer.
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

  // Marks the chunk as carrying no values in this batch; a late
  // materialization pass fills it for the selected rows.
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
  // Appends/sets a row whose string bytes live in the chunk arena rather than
  // inline in the slot. The arena is reserved through ensure_payload() first.
  bool add_varlen(const uchar *data, size_t length, bool null);
  bool set_varlen(size_t index, const uchar *data, size_t length, bool null);
  // Reads the row's off-page payload; false when the row has none or the
  // index is out of range.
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

  // Sets the logical row count; the caller guarantees values were written.
  void resize(size_t new_size) {
    ut_a(new_size <= m_chunk_size);
    m_current_size = new_size;
  }

  // True when `additional_space` more rows fit in the existing capacity; does
  // not allocate (use grow() for that).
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
  template <typename T>
  struct CopyTag {
    using type = T;
  };

  static constexpr size_t kIntegerSumBatchRows{4096};
  static int64_t ScaleFactor(uint scale);
  static uint DecimalScale(Field *field);
  static void Int64ToMyDecimal(int64_t value, uint scale, my_decimal *result);
  static int128_t AbsAsInt128(int64_t value);
  static bool Int64SumOverflowSafe(int64_t min_value, int64_t max_value, size_t count);
  static void AddDecimal(my_decimal *total, const my_decimal &delta);
  static uint8_t NativeDecimalWidth(const ColumnChunk &chunk);

  static my_decimal ScalarSumAsDecimal(const ColumnChunk &chunk, size_t row_count);
  static my_decimal IntegerSumAsDecimal(const ColumnChunk &chunk, size_t row_count);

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

  // Returns to an empty batch while keeping bound columns and their buffers.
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

}  // namespace Executor
}  // namespace ShannonBase
#endif  //__SHANNONBASE_COLUMN_CHUNK_H__
