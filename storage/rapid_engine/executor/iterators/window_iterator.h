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

   Vectorized window function execution for the Rapid engine.
*/
#ifndef __SHANNONBASE_WINDOW_ITERATOR_H__
#define __SHANNONBASE_WINDOW_ITERATOR_H__

#include <cstdint>
#include <cstdio>
#include <vector>

#include "sql-common/my_decimal.h"
#include "sql/iterators/row_iterator.h"
#include "sql/sql_optimizer.h"  // JOIN
#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"

class Field;
class Item;
class Item_sum;
class JOIN;
class TABLE;
class Temp_table_param;
class Window;
class PT_frame;

namespace ShannonBase {
namespace ResMgmt {
class TempFile;
}

namespace Executor {
/**
 * Vectorized replacement for MySQL's BufferingWindowIterator: running aggregates are
 * computed in one pass over columnar argument buffers instead of walking the frame
 * per output row. Unsupported shapes keep MySQL's own window iterators.
 */
class VectorizedWindowIterator final : public RowIterator {
 public:
  /// Rows ingested per vectorized pass.
  static constexpr size_t kBatchRows{1024};
  // Requested lease; the resource manager applies operator/query/global caps.
  static constexpr size_t kDefaultBufferMemoryLimit = 64ULL * 1024ULL * 1024ULL;

  // Whether this window step can be evaluated by this operator; a false answer
  // leaves the plan on MySQL's WindowIterator/BufferingWindowIterator.
  static bool CanVectorize(const Temp_table_param *param);

  VectorizedWindowIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source, Temp_table_param *temp_table_param,
                           JOIN *join, int output_slice, size_t buffer_memory_limit = kDefaultBufferMemoryLimit);
  ~VectorizedWindowIterator() override;

  bool Init() override;
  int Read() override;

  void SetNullRowFlag(bool is_null_row) override { m_source->SetNullRowFlag(is_null_row); }

  void StartPSIBatchMode() override { m_source->StartPSIBatchMode(); }

  void EndPSIBatchModeIfStarted() override { m_source->EndPSIBatchModeIfStarted(); }

  void UnlockRow() override {}

  // Per-execution counters, published to status on restart/destroy by PublishStats().
  const VectorizedOperatorStats &stats() const { return m_stats; }

 private:
  // Per-row argument and result helpers shared by the window evaluators.
  static void SwitchSlice(JOIN *join, int slice_num) {
    if (slice_num != -1 && !join->ref_items[slice_num].is_null()) join->set_ref_item_slice(slice_num);
  }

  // Keep the window iterator's existing SQL error code while naming the refused buffer.
  static bool WindowAllocationError(const char *buffer) {
    my_printf_error(ER_OUT_OF_RESOURCES, "%s", MYF(0), buffer);
    return true;
  }

  /// Bit array layout shared with Utils::SIMD: bit set means NULL.
  static bool GetNullBit(const bit_array_t &bits, size_t index) {
    return Utils::Util::bit_array_get(const_cast<bit_array_t *>(&bits), index);
  }

  static void EraseNullBitPrefix(bit_array_t *bits, size_t count, size_t rows);
  static bool AppendBit(bit_array_t *bits, size_t rows, bool value);

  static bool SegmentHasNoNulls(const bit_array_t &bits, size_t from, size_t to);

  static bool IsNarrowInteger(enum_field_types type);
  static bool IsNumericArgumentType(enum_field_types type, Item_result result_type);
  static bool IsSupportedFrame(const PT_frame *frame);
  static bool IsSupportedWindowSum(const Item_sum *item);

  /// The window functions this operator evaluates natively.
  enum class WfKind : uint8_t { kRowNumber = 0, kRank, kDenseRank, kCount, kSum, kAvg, kMin, kMax };

  /// Value domain of an argument column or of a produced result.
  enum class ValueKind : uint8_t { kNone = 0, kInt, kUint, kReal, kDecimal };

  /// How many rows share one computed framing value.
  enum class Granularity : uint8_t {
    /// ROWS ... CURRENT ROW: a running value per row. Not reachable today --
    /// such a window does not need buffering, so it never gets this far; see
    /// the note in CanVectorize().
    kPerRow = 0,
    kPerPeerGroup,  ///< RANGE ... CURRENT ROW: one value per ORDER BY peer group.
    kPerPartition   ///< ... UNBOUNDED FOLLOWING: one value for the whole partition.
  };

  // One evaluated argument expression in columnar form. Scratch only: bounded by
  // kBatchRows and cleared once folded into the accumulators.
  struct ArgColumn {
    explicit ArgColumn(ResMgmt::BoundedMemoryResource *resource)
        : ints(resource), reals(resource), decimals(resource), null_bits(*resource) {}

    Item *item{nullptr};
    ValueKind kind{ValueKind::kNone};
    /// COUNT() only needs to know whether the argument was NULL.
    bool null_only{false};
    /// Values are at most 32 bits wide, so an int64 SIMD reduction is exact.
    bool narrow_int{false};

    std::pmr::vector<int64_t> ints;
    std::pmr::vector<double> reals;
    std::pmr::vector<my_decimal> decimals;
    /// Bit array, bit set == NULL, laid out as Utils::SIMD expects.
    bit_array_t null_bits;
    size_t rows{0};
    size_t null_count{0};

    void Clear();
    bool Reserve(size_t rows);
    void AppendNull();
  };

  // Exact running sum of integer arguments: int64 accumulation with a decimal
  // carry folded in only on overflow, which yields the same final value.
  struct IntSumAccumulator {
    int64_t acc{0};
    my_decimal carry;
    bool carry_used{false};

    void Reset();
    void Add(int64_t value);
    void AddUnsigned(uint64_t value);
    void Value(my_decimal *out) const;

   private:
    void FoldIntoCarry();
  };

  /// One window function of this step plus its partition-scoped state.
  struct WindowFn {
    explicit WindowFn(std::pmr::memory_resource *resource)
        : res_null(resource), res_int(resource), res_real(resource), res_dec(resource) {}

    Item_sum *item{nullptr};
    Field *result_field{nullptr};
    WfKind kind{WfKind::kRowNumber};
    bool framing{false};
    size_t arg_col{SIZE_MAX};
    ValueKind result_kind{ValueKind::kNone};
    bool result_unsigned{false};
    uint prec_increment{4};

    // Partition-scoped accumulators.
    int64_t count{0};
    IntSumAccumulator int_sum;
    my_decimal dec_sum;
    double real_sum{0.0};
    bool has_extreme{false};
    int64_t ext_int{0};
    double ext_real{0.0};
    my_decimal ext_dec;

    // Computed values, indexed per Granularity.
    std::pmr::vector<uint8_t> res_null;
    std::pmr::vector<int64_t> res_int;
    std::pmr::vector<double> res_real;
    std::pmr::vector<my_decimal> res_dec;

    void ResetPartition();
    void ClearResults();
    void EraseResultPrefix(size_t count);
  };

  bool InitImpl();
  int ReadImpl();

  // setup
  bool SetupPlan();
  size_t AddArgColumn(Item *item, ValueKind kind, bool null_only);

  // pipeline
  int IngestBatch();
  bool EvaluateArguments();
  void EraseArgPrefix(size_t count);
  bool Compute();
  int EmitRow();
  void ErasePrefix(size_t rows);
  void StartNewPartition();

  // kernels
  void AccumulateSegment(WindowFn *fn, size_t from, size_t to);
  void AppendResult(WindowFn *fn);
  bool StoreResult(const WindowFn &fn, size_t index, int64_t row_number, int64_t rank, int64_t dense_rank);

  /// Fold m_stats into the global counters and start it over.
  void PublishStats();

  // record image buffer
  bool AppendRecord();
  bool LoadRecord(size_t row);
  bool SpillRecord(const uchar *record);
  void ResetRecordBuffer();

  // Declare before every allocated buffer; destroy the buffers before the lease.
  ResMgmt::MemoryBudget::Reservation m_memory_reservation;
  ResMgmt::BoundedMemoryResource m_memory;
  unique_ptr_destroy_only<RowIterator> m_source;
  Temp_table_param *m_temp_table_param;
  Window *m_window;
  JOIN *m_join;
  int m_input_slice{-1};
  int m_output_slice;

  /// The temporary table holding this window step's output record.
  TABLE *m_out_table{nullptr};
  size_t m_record_length{0};

  std::pmr::vector<WindowFn> m_functions;
  std::pmr::vector<ArgColumn> m_arg_columns;

  Granularity m_granularity{Granularity::kPerRow};

  // Buffered rows of the current block.
  std::pmr::vector<uchar> m_records;
  /// One bit per buffered row: set when the row opens a new ORDER BY peer
  /// group (or a new partition). Same layout as ArgColumn::null_bits.
  bit_array_t m_new_peer;
  size_t m_rows{0};
  /// Rows of the current partition ingested so far. Unlike m_rows this is not
  /// reset by a drain, so it is what tells a partition change apart from the
  /// very first row of the input.
  size_t m_part_rows{0};
  size_t m_accum_rows{0};
  size_t m_emit_end{0};
  size_t m_emit_row{0};
  bool m_partition_closed{false};
  bool m_eof{false};
  bool m_done{false};

  // Emit-time ranking counters (partition scoped).
  int64_t m_emit_part_rowno{1};
  int64_t m_emit_rank{1};
  int64_t m_emit_dense_rank{0};
  /// Index of the peer group the emit cursor is in, within the buffered block.
  size_t m_emit_group{0};

  /// The row that ended the previous partition, held back until that partition
  /// has been fully emitted. Its arguments already sit at the head of the
  /// argument columns.
  std::pmr::vector<uchar> m_carry_record;
  bool m_carry_valid{false};

  // Record images past the memory budget live here, written and read strictly
  // in row order. Only reachable for whole-partition frames, where no row is
  // emitted before the partition closes.
  size_t m_buffer_memory_limit;
  size_t m_mem_rows{0};
  std::unique_ptr<ResMgmt::TempFile> m_spill_file;
  size_t m_spill_rows{0};
  size_t m_spill_read{0};
  bool m_spill_reading{false};

  VectorizedOperatorStats m_stats;
};
}  // namespace Executor
}  // namespace ShannonBase
#endif  //__SHANNONBASE_WINDOW_ITERATOR_H__
