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
#ifndef __SHANNONBASE_NESTED_LOOP_ITERATOR_H__
#define __SHANNONBASE_NESTED_LOOP_ITERATOR_H__

#include "sql/iterators/composite_iterators.h"
#include "sql/iterators/timing_iterator.h"
#include "storage/rapid_engine/executor/iterators/record_iterator.h"

class AccessPath;

namespace ShannonBase {
namespace Executor {
bool SelectVectorizedNestedLoop(THD *thd, AccessPath *path, bool batch_consumer);

namespace detail {
class BatchNestedLoop final : public RowIterator, public BatchReadable {
 public:
  BatchNestedLoop(THD *thd, unique_ptr_destroy_only<RowIterator> outer, unique_ptr_destroy_only<RowIterator> inner,
                  JoinType type, bool pfs, const Prealloced_array<TABLE *, 4> &tables,
                  const Prealloced_array<TABLE *, 4> &outer_tables, const Prealloced_array<TABLE *, 4> &inner_tables,
                  size_t budget, bool inner_single_row = false, bool serial_lookup = false)
      : RowIterator(thd),
        m_outer(std::move(outer)),
        m_inner(std::move(inner)),
        m_native(thd, NewIterator<BorrowedRows>(thd, thd->mem_root, m_outer.get(), &m_skip_outer_init),
                 NewIterator<BorrowedRows>(thd, thd->mem_root, m_inner.get()), type, pfs),
        m_type(type),
        m_pfs(pfs),
        m_serial_lookup(serial_lookup),
        m_tables(tables, false, 0, ~table_map{0}),
        m_outer_tables(outer_tables, false, 0, ~table_map{0}),
        m_inner_tables(inner_tables, false, 0, ~table_map{0}),
        m_reservation(ResMgmt::reserve_query_memory(thd, ResMgmt::QueryMemoryOperator::kNestedLoop, budget)),
        m_memory(m_reservation.bytes()),
        m_outer_chunks(&m_memory),
        m_inner_chunks(&m_memory),
        m_inner_block(std::make_shared<std::pmr::vector<ColumnChunk>>(&m_memory)),
        m_output_columns(&m_memory),
        m_outer_selection(&m_memory),
        m_inner_selection(&m_memory),
        m_outer_nulls(&m_memory),
        m_inner_nulls(&m_memory),
        m_output_nulls(&m_memory),
        m_decode(&m_memory),
        m_inner_single_row(inner_single_row) {}

  bool Init() override;
  bool SupportsBatchRead() const override;
  bool PreservesBatchNullRows() const override;
  int Read() override;
  void SetNullRowFlag(bool value) override;
  void UnlockRow() override;
  void EndPSIBatchModeIfStarted() override;

  bool PushbackBatchTail(const std::pmr::vector<ColumnChunk> &, size_t, size_t) override;
  bool BatchNullRow(TABLE *table, size_t row) const override;
  int ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) override;
  // Serves the outer side's parallel runs and replays the inner side from its
  // immutable materialized block. Only an inner join whose inner input is such
  // a block qualifies; everything else stays on the serial rescan path.
  bool ParallelSource() const override { return true; }

  std::unique_ptr<Parallel::ParallelSource> CreateParallelSource(ResMgmt::BoundedMemoryResource *memory,
                                                                 const std::pmr::vector<Field *> &fields) override;

 private:
  int ReadBatchImpl(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows);
  bool Prepare(const pack_rows::TableCollection &tables, std::pmr::vector<ColumnChunk> &chunks);
  int Fetch(BatchReadable *source, std::pmr::vector<ColumnChunk> &chunks, std::pmr::vector<uint32_t> &selection,
            std::pmr::vector<uint64_t> &nulls, size_t &rows, bool &eof);
  int FetchInnerRows();
  // Drains the inner side once into this operator's own block, so workers can
  // replay it with private positions instead of sharing one cursor.
  bool MaterializeInnerBlock();
  bool BindOuter();
  void StartLookupWindow();

  VectorizedLookup::ProbeWindow m_window;
  bool m_window_active{false};
  bool Emit(std::pmr::vector<ColumnChunk> &output, bool complement);
  void FinishProbe();

  // Physical row of the current outer/inner position in the fetched batch.
  size_t CurrentOuterRow() const { return m_outer_selection.empty() ? m_outer_pos : m_outer_selection[m_outer_pos]; }

  size_t CurrentInnerRow() const { return m_inner_selection.empty() ? m_inner_pos : m_inner_selection[m_inner_pos]; }

  unique_ptr_destroy_only<RowIterator> m_outer, m_inner;
  bool m_skip_outer_init{false};
  NestedLoopIterator m_native;
  JoinType m_type;
  bool m_pfs{false};
  const bool m_serial_lookup;

  pack_rows::TableCollection m_tables, m_outer_tables, m_inner_tables;
  ResMgmt::MemoryBudget::Reservation m_reservation;
  ResMgmt::BoundedMemoryResource m_memory;

  std::pmr::vector<ColumnChunk> m_outer_chunks, m_inner_chunks;
  std::pmr::vector<uint32_t> m_probe_positions{&m_memory};
  std::pmr::vector<IndexProbeWindow::Range> m_lookup_ranges{&m_memory};
  std::pmr::vector<row_id_t> m_lookup_ids{&m_memory};
  std::pmr::vector<uchar> m_lookup_values{&m_memory};
  std::shared_ptr<std::pmr::vector<ColumnChunk>> m_inner_block;
  size_t m_inner_block_rows{0};
  size_t m_inner_block_bytes{0};

  struct OutputColumn {
    size_t target, source;
    bool inner;
  };

  std::pmr::vector<OutputColumn> m_output_columns;
  std::pmr::vector<uint32_t> m_outer_selection, m_inner_selection;
  std::pmr::vector<uint64_t> m_outer_nulls, m_inner_nulls, m_output_nulls;
  std::pmr::vector<char> m_decode;
  BatchReadable *m_outer_batch{nullptr}, *m_inner_batch{nullptr}, *m_inner_active{nullptr};
  size_t m_outer_pos{0}, m_outer_rows{0}, m_inner_pos{0}, m_inner_rows{0}, m_capacity{0};
  bool m_enabled{false}, m_outer_eof{false}, m_inner_eof{false}, m_probe{false}, m_found{false};
  bool m_inner_single_row{false}, m_outer_bound{false};
};

// DuckDB's shape for a parallel nested loop: materialize the inner side once, then
// let each worker rescan that immutable block with its own position.
class NestedLoopSource final : public Parallel::ParallelSource {
 public:
  NestedLoopSource(ResMgmt::BoundedMemoryResource *memory, std::unique_ptr<Parallel::ParallelSource> outer,
                   std::unique_ptr<Parallel::ParallelSource> inner, Parallel::ReplayableSource *replay,
                   const std::pmr::vector<Field *> &output_fields, const std::pmr::vector<Field *> &outer_fields,
                   const std::pmr::vector<Field *> &inner_fields,
                   const std::pmr::vector<ParallelJoinColumn> &output_columns, size_t inner_rows)
      : m_outer(std::move(outer)),
        m_inner_source(std::move(inner)),
        m_inner(replay),
        m_output_fields(output_fields, memory),
        m_outer_fields(outer_fields, memory),
        m_inner_fields(inner_fields, memory),
        m_output_columns(output_columns, memory),
        m_inner_rows(inner_rows) {}

  size_t MaxThreads() const override { return m_outer->MaxThreads(); }
  uint64_t MaxOrdinal() const override;
  size_t LocalStateBytes() const override;
  void CommitStats() override;
  std::unique_ptr<Parallel::LocalSourceState> CreateLocalState(Parallel::ExecutionContext &context) override;

 private:
  class LocalState final : public Parallel::LocalSourceState {
   public:
    LocalState(NestedLoopSource *source, Parallel::ExecutionContext &context,
               std::unique_ptr<Parallel::LocalSourceState> outer)
        : m_source(source),
          m_outer_state(std::move(outer)),
          m_outer_chunk(context.memory),
          m_inner_chunk(context.memory) {}

    Parallel::ParallelResultType GetData(Parallel::ExecutionContext &context, DataChunk &chunk) override;

   private:
    NestedLoopSource *m_source;
    std::unique_ptr<Parallel::LocalSourceState> m_outer_state;
    DataChunk m_outer_chunk;
    DataChunk m_inner_chunk;
    bool m_have_outer{false};
    bool m_outer_finished{false};
    bool m_row_active{false};
    bool m_slice_loaded{false};
    size_t m_outer_pos{0};
    size_t m_outer_row{0};
    uint64_t m_base{0};
    size_t m_slice_start{0};
    size_t m_slice_count{0};
    size_t m_inner_i{0};
  };

  std::unique_ptr<Parallel::ParallelSource> m_outer;
  // Owned: the replay pointer below must not outlive its source.
  std::unique_ptr<Parallel::ParallelSource> m_inner_source;
  Parallel::ReplayableSource *m_inner;
  std::pmr::vector<Field *> m_output_fields, m_outer_fields, m_inner_fields;
  std::pmr::vector<ParallelJoinColumn> m_output_columns;
  size_t m_inner_rows{0};
};

// A small outer join may fit in a single batch even when its next index
// lookup expands to many batches. Share only this immutable input window;
// each worker still owns its ART cursor and gathers its own matches.
class LookupKeySource final : public Parallel::ParallelSource {
 public:
  LookupKeySource(ResMgmt::BoundedMemoryResource *memory, const std::pmr::vector<Field *> &fields,
                  const std::pmr::vector<ColumnChunk> &columns, size_t rows)
      : m_fields(fields, memory), m_columns(columns), m_rows(rows) {}

  size_t MaxThreads() const override { return (m_rows + LookupSource::kKeys - 1) / LookupSource::kKeys; }
  uint64_t MaxOrdinal() const override { return m_rows - 1; }
  size_t LocalStateBytes() const override;

  class Local final : public Parallel::LocalSourceState {
   public:
    explicit Local(LookupKeySource &source) : m_source(source) {}
    Parallel::ParallelResultType GetData(Parallel::ExecutionContext &context, DataChunk &chunk) override;

   private:
    LookupKeySource &m_source;
  };

  std::unique_ptr<Parallel::LocalSourceState> CreateLocalState(Parallel::ExecutionContext &context) override;

 private:
  std::pmr::vector<Field *> m_fields;
  const std::pmr::vector<ColumnChunk> &m_columns;
  size_t m_rows;
  std::atomic<size_t> m_next{0};
};
}  // namespace detail

// Batch-driven join; the record adapter materializes only at scalar consumers.
class VectorizedNestedLoopIterator final : public VectorizedRecordIterator {
 public:
  static bool CanVectorize(AccessPath *path);
  VectorizedNestedLoopIterator(THD *thd, unique_ptr_destroy_only<RowIterator> outer,
                               unique_ptr_destroy_only<RowIterator> inner, JoinType type, bool pfs_batch_mode,
                               const Prealloced_array<TABLE *, 4> &tables,
                               const Prealloced_array<TABLE *, 4> &outer_tables,
                               const Prealloced_array<TABLE *, 4> &inner_tables, size_t budget, double estimate,
                               bool inner_single_row = false, bool serial_lookup = false)
      : VectorizedRecordIterator(thd,
                                 NewIterator<detail::BatchNestedLoop>(
                                     thd, thd->mem_root, std::move(outer), std::move(inner), type, pfs_batch_mode,
                                     tables, outer_tables, inner_tables, budget / 2, inner_single_row, serial_lookup),
                                 tables, budget / 2, estimate, "nested_loop_join",
                                 ResMgmt::QueryMemoryOperator::kNestedLoop) {}

  VectorizedNestedLoopIterator(THD *thd, unique_ptr_destroy_only<RowIterator> outer,
                               unique_ptr_destroy_only<RowIterator> inner, JoinType type, bool pfs_batch_mode,
                               const Prealloced_array<TABLE *, 4> &tables, size_t budget, double estimate)
      : VectorizedRecordIterator(thd,
                                 NewIterator<NestedLoopIterator>(thd, thd->mem_root, std::move(outer), std::move(inner),
                                                                 type, pfs_batch_mode),
                                 tables, budget, estimate, "nested_loop_join",
                                 ResMgmt::QueryMemoryOperator::kNestedLoop) {}
};
}  // namespace Executor
}  // namespace ShannonBase
#endif
