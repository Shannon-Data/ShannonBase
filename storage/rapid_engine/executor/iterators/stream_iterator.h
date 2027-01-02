/*
   Copyright (c) 2014, 2023, Oracle and/or its affiliates.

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

   The fundmental code for imcs.

   Copyright (c) 2023, Shannon Data AI and/or its affiliates.
*/
#ifndef __SHANNONBASE_STREAM_ITERATOR_H__
#define __SHANNONBASE_STREAM_ITERATOR_H__

#include <atomic>

#include "sql/iterators/composite_iterators.h"
#include "sql/iterators/timing_iterator.h"
#include "storage/rapid_engine/executor/iterators/record_iterator.h"

namespace ShannonBase {
namespace Executor {

class VectorizedStreamIteratorImpl final : public RowIterator, public BatchReadable {
 public:
  static bool CanVectorize(const Temp_table_param *param, TABLE *table, bool provide_rowid);
  VectorizedStreamIteratorImpl(THD *thd, unique_ptr_destroy_only<RowIterator> source, Temp_table_param *param,
                               TABLE *table, bool provide_rowid, JOIN *join, int ref_slice,
                               const Prealloced_array<TABLE *, 4> &input_tables, size_t budget);
  bool Init() override;
  int Read() override;
  int ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) override;
  bool SupportsBatchRead() const override { return m_batch != nullptr; }
  bool ParallelSource() const override { return true; }

  std::unique_ptr<Parallel::ParallelSource> CreateParallelSource(ResMgmt::BoundedMemoryResource *memory,
                                                                 const std::pmr::vector<Field *> &fields) override;
  bool PreservesBatchNullRows() const override;
  bool BatchNullRow(TABLE *table, size_t row) const override;
  std::shared_ptr<Compress::Dictionary> Dictionary(const Field *field) const override;
  bool PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from, size_t total) override;
  void SetNullRowFlag(bool value) override { m_native.SetNullRowFlag(value); }
  void UnlockRow() override { m_source->UnlockRow(); }
  void EndPSIBatchModeIfStarted() override { m_source->EndPSIBatchModeIfStarted(); }

 private:
  struct Binding {
    Field *source{nullptr};
    Field *target{nullptr};

    size_t index{0};
    std::shared_ptr<Compress::Dictionary> dictionary;
    Item *literal{nullptr};
  };

  static bool IsIntegerLiteral(Item *item, Field *target);
  static bool FieldsEqual(Field *source, Field *target);

  int Error();

  ResMgmt::MemoryBudget::Reservation m_reservation;
  ResMgmt::BoundedMemoryResource m_memory;

  unique_ptr_destroy_only<RowIterator> m_source;
  StreamingIterator m_native;
  Temp_table_param *m_param{nullptr};
  TABLE *m_table{nullptr};
  JOIN *m_join{nullptr};

  int m_output_slice{0}, m_input_slice{-1};
  bool m_provide_rowid{false};
  BatchReadable *m_batch{nullptr};
  std::pmr::vector<Field *> m_input_fields;
  std::pmr::vector<ColumnChunk> m_input;
  std::pmr::vector<uint32_t> m_input_selection{&m_memory};
  std::pmr::vector<Binding> m_bindings;
  size_t m_batch_capacity{0};
};

class ProjectionSource final : public Parallel::ParallelSource {
 public:
  explicit ProjectionSource(ResMgmt::BoundedMemoryResource *memory) : targets(memory), inputs(memory) {}

  std::pmr::vector<Field *> targets, inputs;
  std::unique_ptr<Parallel::ParallelSource> child;

  size_t MaxThreads() const override;
  uint64_t MaxOrdinal() const override;
  void CommitStats() override;
  size_t LocalStateBytes() const override;
  std::unique_ptr<Parallel::LocalSourceState> CreateLocalState(Parallel::ExecutionContext &context) override;

 private:
  class LocalState final : public Parallel::LocalSourceState {
   public:
    LocalState(ProjectionSource *source, ResMgmt::BoundedMemoryResource *memory,
               std::unique_ptr<Parallel::LocalSourceState> child)
        : m_source(source), m_input(memory), m_child(std::move(child)) {}

    Parallel::ParallelResultType GetData(Parallel::ExecutionContext &context, DataChunk &chunk) override;

   private:
    ProjectionSource *m_source;
    DataChunk m_input;
    std::unique_ptr<Parallel::LocalSourceState> m_child;
  };
};

class VectorizedStreamIterator final : public VectorizedRecordIterator {
 public:
  VectorizedStreamIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source, Temp_table_param *param, TABLE *table,
                           bool provide_rowid, JOIN *join, int ref_slice,
                           const Prealloced_array<TABLE *, 4> &input_tables, size_t budget)
      : VectorizedRecordIterator(
            thd,
            NewIterator<VectorizedStreamIteratorImpl>(thd, thd->mem_root, std::move(source), param, table,
                                                      provide_rowid, join, ref_slice, input_tables, budget / 2),
            {table}, budget - budget / 2, -1.0, "stream") {}
  static bool CanVectorize(const Temp_table_param *param, TABLE *table, bool provide_rowid) {
    return VectorizedStreamIteratorImpl::CanVectorize(param, table, provide_rowid);
  }
};
}  // namespace Executor
}  // namespace ShannonBase
#endif
