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
#ifndef __SHANNONBASE_RECORD_ITERATOR_H__
#define __SHANNONBASE_RECORD_ITERATOR_H__

#include <atomic>
#include <memory>
#include <optional>
#include <span>

#include "sql/join_type.h"
#include "sql/pack_rows.h"
#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/index/iterator.h"
#include "storage/rapid_engine/imcs/index/key_codec.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/include/rapid_context.h"

class AccessPath;
struct Index_lookup;

namespace ShannonBase {
namespace Imcs {
class Imcu;
}

namespace Executor {
std::shared_ptr<Compress::Dictionary> RecordDictionary(const Field *field);
bool CanBatchRecords(TABLE *table);
bool SelectVectorizedLookup(THD *thd, AccessPath *path, bool costed_batch_consumer = false);
unique_ptr_destroy_only<RowIterator> CreateVectorizedLookup(THD *thd, unique_ptr_destroy_only<RowIterator> native,
                                                            AccessPath *path, ha_rows *examined_rows);

// The owning join keeps these buffers stable until the next Init().
// Positions identify logical outer rows, even for a selected input batch.
struct IndexProbeWindow {
  const ColumnChunk *keys{nullptr};
  const std::pmr::vector<uint32_t> *selection{nullptr};
  std::pmr::vector<uint32_t> *positions{nullptr};
  size_t count{0}, next{0};
  bool positioned{false};
  size_t extra_seeks{0};

  // Only publish complete windows. Each key owns a bounded slice until
  // the coordinator has drained all batches, including partial ranges.
  static constexpr size_t kRangeRows = 64;
  struct Range {
    std::span<row_id_t> ids;
    size_t count;
    size_t value_offset;
  };
  // A full slice may be truncated. Allow one extra ID for an exact
  // unique probe and grow only moderately expanding REF ranges.
  static constexpr size_t kMaxRangeRows = 2 * kRangeRows;
  static size_t RangeRows(bool unique, double fanout) {
    if (unique) return 2;
    return fanout >= kRangeRows && fanout < kMaxRangeRows ? kMaxRangeRows : kRangeRows;
  }

  std::pmr::vector<Range> *ranges{nullptr};
  size_t offset{0};
  bool clustered{true};
  // The first bit marks a visible row. The remaining bits mark NULLs
  // in projection order, followed by the normalized column slots.
  static constexpr size_t MaskBytes(size_t fields) { return fields / 8 + 1; }
  const uchar *values{nullptr};
  size_t stride{0};

  size_t physical_row() const { return selection->empty() ? next : (*selection)[next]; }
};

namespace detail {
// Shared batch-transport helpers used by record and lookup adapters.
int BatchTransportError();
bool HasDirectLookupCursor(const TABLE *table);

// The coordinator owns the outer batch and the read view. Each worker
// walks a private ART cursor and publishes only candidate IDs, into the
// slice belonging to the logical key. Visibility stays in index_batch().
class LookupSource final : public Parallel::ParallelSource {
 public:
  LookupSource(const IndexProbeWindow &window, Imcs::Index::ART *index, const Imcs::ArtIndexDescriptor &descriptor,
               std::pmr::vector<IndexProbeWindow::Range> &ranges)
      : m_window(window), m_index(index), m_descriptor(descriptor), m_ranges(ranges) {}

  static constexpr size_t kKeys = 32;
  size_t MaxThreads() const override { return (m_window.count + kKeys - 1) / kKeys; }
  uint64_t MaxOrdinal() const override { return m_window.count - 1; }
  size_t LocalStateBytes() const override { return sizeof(Local) + m_descriptor.max_art_key_length; }

  class Local final : public Parallel::LocalSourceState {
   public:
    explicit Local(LookupSource &source) : m_source(source), m_cursor(source.m_index) {}
    void Assign(size_t slot) { m_begin = slot * LookupSource::kKeys; }
    Parallel::ParallelResultType GetData(Parallel::ExecutionContext &ctx, DataChunk &chunk) override;

   private:
    std::optional<size_t> m_begin;
    LookupSource &m_source;
    Imcs::Index::Art_Iterator m_cursor;
    Imcs::Index::RapidKeyCodec::KeyBuffer m_key;
  };

  std::unique_ptr<Parallel::LocalSourceState> CreateLocalState(Parallel::ExecutionContext &) override {
    return std::make_unique<Local>(*this);
  }

  std::atomic<bool> retry{false};

 private:
  const IndexProbeWindow &m_window;
  Imcs::Index::ART *m_index;
  const Imcs::ArtIndexDescriptor &m_descriptor;
  std::pmr::vector<IndexProbeWindow::Range> &m_ranges;
  std::atomic<size_t> m_next{0};
};

// Worker-local scratch shared by range probes and lookup joins. A slot
// identifies the original occurrence, even for repeated row IDs.
class LookupBatch {
 public:
  struct Candidate {
    uint32_t offset;
    uint32_t slot;
  };

  explicit LookupBatch(size_t capacity) {
    m_candidates.reserve(capacity);
    m_offsets.reserve(capacity);
  }

  template <class Visit, class Accept>
  bool Read(Parallel::ExecutionContext &context, const std::vector<std::shared_ptr<Imcs::Imcu>> &imcus, size_t span,
            const std::vector<std::unique_ptr<Imcs::Predicate>> &predicates, const std::vector<uint32_t> &projection,
            const std::vector<size_t> &widths, uchar *values, size_t stride, size_t count, Visit visit, Accept accept);

  Rapid_scan_context scan;

 private:
  bool GatherVisibleRows(Imcs::Imcu &imcu, Rapid_scan_context &scan, const Candidate *rows, size_t count,
                         const std::vector<uint32_t> &projection, const std::vector<size_t> &widths, uchar *values,
                         size_t stride);

  std::vector<Candidate> m_candidates;
  std::vector<size_t> m_ends;
  std::vector<uint32_t> m_offsets;
};

// Gather tasks may run on a different worker from the ART walk. The
// cursor's pinned IMCUs and read view outlive the dispatch. Only normalized
// slot copies leave the IMCU read lock, never pointers to version images.
class LookupGather {
 public:
  using Imcus = std::vector<std::shared_ptr<Imcs::Imcu>>;
  using Ranges = std::pmr::vector<IndexProbeWindow::Range>;

  LookupGather(THD *worker, const Rapid_scan_context &snapshot);

  bool ReadRange(size_t first, size_t end, Ranges &ranges, const Imcus &imcus, size_t span,
                 const std::vector<uint32_t> &projection, const std::vector<size_t> &widths,
                 std::pmr::vector<uchar> &values, std::atomic<size_t> &used, size_t stride,
                 Parallel::ExecutionContext &ctx);

  static size_t ScratchBytes(size_t imcus, size_t stride);

 private:
  static constexpr size_t kMaxCandidates = LookupSource::kKeys * IndexProbeWindow::kRangeRows;
  LookupBatch m_batch{kMaxCandidates};
  const std::vector<std::unique_ptr<Imcs::Predicate>> m_empty{};
};

struct ParallelJoinColumn {
  size_t target;  // Index in the consumer's chunk vector.
  size_t source;  // Index in the outer or inner source's field list.
  bool inner;
};

// Parallel nested-loop lookup source for a single-key ART index.
class LookupJoinSource final : public Parallel::ParallelSource {
 public:
  // A key's matches are ordered by their ART row-id position; reserve a wide
  // ordinal slice so serial order survives hash aggregation and outer rows
  // never collide with the next row. More matches than this falls back to the
  // serial resumable cursor instead of truncating the key.
  static constexpr uint64_t kOrdinalStride{1024};
  // One worker gathers a window of up to 1024 outer rows in batched per-IMCU
  // scans. Keep the candidate workspace bounded; a smaller window is still
  // emitted in full order before the next outer row is probed.
  static constexpr size_t kMaxCandidates{8192};

  struct Snapshot {
    Transaction *trx{nullptr};
    Transaction::ID trxid{0};
    Transaction::ID scn{0};
    std::string schema_name, table_name;
    std::vector<std::shared_ptr<Imcs::Imcu>> imcus;
    size_t span{0};
    size_t keynr{0};
    uint32_t key_column{0};
  };

  struct ResidualField {
    Field *field{nullptr};
    bool inner{false};
    size_t index{0};
    size_t width{0};
  };

  // For a direct GROUP BY outer_int, COUNT(inner_field) consumer only.
  // Emit the first representative and a trailing INT partial per outer row.
  bool EnablePartialCount(size_t group_column, size_t count_column);
  bool PrepareCountScan(THD *thd, size_t group_column, double estimated_groups);
  // True after PrepareCountScan proved the grouping column is the outer table's
  // primary key and the outer source visits each table row at most once.
  bool OuterKeyUnique() const { return m_outer_key_unique; }

  LookupJoinSource(ResMgmt::BoundedMemoryResource *memory, std::unique_ptr<Parallel::ParallelSource> outer,
                   JoinType type, const std::pmr::vector<Field *> &output_fields,
                   const std::pmr::vector<Field *> &outer_fields, const std::pmr::vector<Field *> &inner_fields,
                   const std::pmr::vector<ParallelJoinColumn> &output_columns, size_t outer_key_source,
                   size_t key_width, Imcs::Index::ART *art, const Imcs::ArtIndexDescriptor *descriptor,
                   Snapshot snapshot, std::vector<std::unique_ptr<Imcs::Predicate>> predicates,
                   std::pmr::vector<VectorizedExpression> programs, std::vector<ResidualField> residual_fields);

  size_t MaxThreads() const override;
  uint64_t MaxOrdinal() const override;
  void CommitStats() override;

  size_t LocalStateBytes() const override;
  std::unique_ptr<Parallel::LocalSourceState> CreateLocalState(Parallel::ExecutionContext &context) override;

 private:
  class LocalState;
  friend class LocalState;

  std::unique_ptr<Parallel::ParallelSource> m_outer;
  JoinType m_type;
  std::pmr::vector<Field *> m_output_fields, m_outer_fields, m_inner_fields;
  std::pmr::vector<ParallelJoinColumn> m_output_columns;
  std::vector<uint32_t> m_projection;
  std::vector<size_t> m_inner_widths, m_inner_value_offsets;
  size_t m_value_stride{1};
  size_t m_count_field{SIZE_MAX};
  bool m_outer_key_unique{false};
  struct CountEntry {
    uint32_t first{UINT32_MAX};
    uint32_t count{0};
  };
  std::pmr::vector<CountEntry> m_counts;
  size_t m_outer_key_source{0};
  size_t m_key_width{0};
  Imcs::Index::ART *m_art{nullptr};
  const Imcs::ArtIndexDescriptor *m_descriptor{nullptr};
  Snapshot m_snapshot;
  std::vector<std::unique_ptr<Imcs::Predicate>> m_storage_predicates;
  std::pmr::vector<VectorizedExpression> m_residual_programs;
  std::vector<ResidualField> m_residual_fields;
  uint64_t m_max_ordinal{0};
};

class LookupJoinSource::LocalState final : public Parallel::LocalSourceState {
 public:
  using Result = Parallel::ParallelResultType;

  LocalState(LookupJoinSource *source, Parallel::ExecutionContext &context,
             std::unique_ptr<Parallel::LocalSourceState> outer);

  bool Init(Parallel::ExecutionContext &context);
  Result GetData(Parallel::ExecutionContext &context, DataChunk &chunk) override;

 private:
  static Result Emit(DataChunk &chunk);

  struct WindowRow {
    size_t outer_phys{0};
    uint64_t base_ordinal{0};
    size_t begin_slot{0};
    size_t slot_count{0};
    uint32_t partial_count{0};
  };

  bool Present(size_t slot) const;
  bool LoadIds(Parallel::ExecutionContext &context);
  bool BuildWindow(Parallel::ExecutionContext &context);
  bool ResidualPass(const std::vector<const uchar *> &cells, size_t outer_phys);
  bool AppendStoredMatch(DataChunk &chunk, const WindowRow &row, size_t slot, uint64_t ordinal);
  bool AppendComplement(DataChunk &chunk, const WindowRow &row);

  LookupJoinSource *m_source;
  std::unique_ptr<Parallel::LocalSourceState> m_outer_state;
  DataChunk m_outer_chunk;
  std::pmr::vector<ColumnChunk> m_residual_chunks;
  std::pmr::vector<VectorizedExpression> m_residuals;
  std::pmr::vector<uchar> m_values;
  std::vector<std::unique_ptr<Imcs::Predicate>> m_predicates;
  LookupBatch m_batch{LookupJoinSource::kMaxCandidates};
  Imcs::Index::Art_Iterator m_cursor;
  Imcs::Index::RapidKeyCodec::KeyBuffer m_key;
  std::vector<row_id_t> m_ids;
  std::vector<WindowRow> m_window_rows;
  std::vector<row_id_t> m_slot_rowids;
  std::vector<size_t> m_slot_window_row;
  size_t m_ids_count{0};
  size_t m_outer_count{0}, m_outer_pos{0}, m_outer_phys{0};
  size_t m_emit_row{0}, m_emit_slot{0};
  bool m_outer_loaded{false}, m_outer_finished{false}, m_window_loaded{false};
  bool m_emit_found{false};
  bool m_residual_retry{false};
};

// Non-owning native adapter. The owning batch iterator retains the source.
// skip_init prevents a second Init() after runtime capability negotiation.
class BorrowedRows final : public RowIterator {
 public:
  BorrowedRows(THD *thd, RowIterator *source, bool *skip_init = nullptr)
      : RowIterator(thd), m_source(source), m_skip_init(skip_init) {}

  bool Init() override;
  int Read() override;
  void SetNullRowFlag(bool value) override;
  void UnlockRow() override;
  void StartPSIBatchMode() override;
  void EndPSIBatchModeIfStarted() override;

 private:
  RowIterator *m_source;
  bool *m_skip_init;
};

// Shared by physical selection and executor admission. Cursor state and
// storage visibility are checked separately when the iterator is live.
Field *ParallelLookupKey(const TABLE *table, const Index_lookup *ref);

// Owns lookup state, not TABLE record images. The native iterator initializes
// the handler and supplies the fallback for unsupported handler capabilities.
class VectorizedLookup final : public RowIterator, public BatchReadable {
 public:
  VectorizedLookup(THD *thd, unique_ptr_destroy_only<RowIterator> native, TABLE *table, Index_lookup *ref, bool reverse,
                   bool unique, bool or_null, ha_rows *examined)
      : RowIterator(thd),
        m_native(std::move(native)),
        m_table(table),
        m_ref(ref),
        m_handler(dynamic_cast<ha_rapid *>(table->file)),
        m_reverse(reverse),
        m_unique(unique),
        m_or_null(or_null),
        m_examined(examined),
        m_reservation(
            ResMgmt::reserve_query_memory(thd, ResMgmt::QueryMemoryOperator::kBatchTransport, unique ? 128 * 1024 : 0)),
        m_memory(m_reservation.bytes()),
        m_key(&m_memory),
        m_cached(&m_memory) {}

  bool Init() override;
  bool SupportsBatchRead() const override;
  bool PreservesBatchNullRows() const override;
  int Read() override;
  void SetNullRowFlag(bool value) override;
  void UnlockRow() override;
  void EndPSIBatchModeIfStarted() override;

  std::shared_ptr<Compress::Dictionary> Dictionary(const Field *field) const override;
  bool PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from, size_t total) override;
  int ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) override;

  using ProbeWindow = IndexProbeWindow;
  Field *DirectProbeField() const { return ParallelProbeField(); }

  // Both windowed and parallel probes accept simple REF and EQ_REF keys.
  Field *ParallelProbeField() const;
  void StartWindow(ProbeWindow *window) { m_window = window; }
  int PrefetchWindow(std::pmr::vector<ProbeWindow::Range> &ranges, std::pmr::vector<row_id_t> &ids, size_t range_rows,
                     std::pmr::vector<uchar> &values, ResMgmt::BoundedMemoryResource &budget);

  // Parallel nested-loop probe. The coordinator builds this once after Init();
  // workers walk private ART cursors and gather projected rows from the pinned
  // IMCU snapshot, so no TABLE record buffer is shared between probes.
  std::unique_ptr<Parallel::ParallelSource> CreateParallelJoin(
      ResMgmt::BoundedMemoryResource *memory, Item *condition, JoinType join_type,
      std::unique_ptr<Parallel::ParallelSource> outer, const std::pmr::vector<Field *> &output_fields,
      const std::pmr::vector<Field *> &outer_fields, const std::pmr::vector<Field *> &inner_fields,
      const std::pmr::vector<ParallelJoinColumn> &output_columns);

 private:
  ProbeWindow *m_window{nullptr};
  bool m_traced_window_fallback{false};
  int ReadWindow(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows);
  int Start();
  int Error(int error);
  bool SaveCache(const std::pmr::vector<ColumnChunk> &chunks);
  static bool LookupPredicateLeavesSafe(const Imcs::Predicate *predicate);
  static bool ConvertLookupCondition(THD *thd, Item *item, std::unique_ptr<Imcs::Predicate> *out);
  static void SplitLookupCondition(THD *thd, Item *item, std::vector<std::unique_ptr<Imcs::Predicate>> &storage,
                                   std::vector<Item *> &residual);

  unique_ptr_destroy_only<RowIterator> m_native;
  TABLE *m_table{nullptr};
  Index_lookup *m_ref{nullptr};
  ha_rapid *m_handler{nullptr};
  bool m_reverse{false}, m_unique{false}, m_or_null{false};
  ha_rows *m_examined{nullptr};

  ResMgmt::MemoryBudget::Reservation m_reservation;
  ResMgmt::BoundedMemoryResource m_memory;
  std::pmr::vector<uchar> m_key;
  std::pmr::vector<ColumnChunk> m_cached;
  bool m_first{true}, m_done{false}, m_null_phase{false}, m_cache_valid{false}, m_cache_disabled{false};
};

}  // namespace detail

// The record boundary required by SQL lookup iterators. The retained resume
// image is independent of TABLE buffers overwritten by a batch consumer.
class VectorizedRecordIterator : public RowIterator, public BatchReadable {
 public:
  VectorizedRecordIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source,
                           const Prealloced_array<TABLE *, 4> &tables, size_t budget, double estimate,
                           const char *operator_name,
                           ResMgmt::QueryMemoryOperator kind = ResMgmt::QueryMemoryOperator::kBatchTransport)
      : RowIterator(thd),
        m_reservation(ResMgmt::reserve_query_memory(thd, kind, budget)),
        m_memory(m_reservation.bytes()),
        m_source(std::move(source)),
        m_scalar_chunks(&m_memory),
        m_row_nulls(&m_memory),
        m_operator_name(operator_name),
        m_tables(tables, false, 0, ~table_map{0}),
        m_encodings(&m_memory),
        m_tail(&m_memory),
        m_tail_nulls(&m_memory),
        m_batch_nulls(&m_memory),
        m_resume_storage(&m_memory),
        m_decode_storage(&m_memory),
        m_cardinality(estimate) {}

  bool Init() override;
  int Read() override;
  int ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) override;
  bool PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from, size_t total) override;

  std::shared_ptr<Compress::Dictionary> Dictionary(const Field *field) const override;
  bool BatchNullRow(TABLE *table, size_t row) const override;
  bool SupportsBatchRead() const override;

  bool PreservesBatchNullRows() const override { return true; }

  // Layout planning precedes the inner iterator's first Init().
  double LookupFanout() const {
    return dynamic_cast<detail::VectorizedLookup *>(m_source->real_iterator()) ? m_cardinality.estimate() : -1.0;
  }

  detail::VectorizedLookup *LookupInput() const { return dynamic_cast<detail::VectorizedLookup *>(m_batch_source); }

  // This adapter is a transport shim, not an operator: a parallel pipeline can
  // read the operator underneath it directly, so forward instead of declining.
  bool ParallelSource() const override { return m_batch_source && m_batch_source->ParallelSource(); }

  std::unique_ptr<Parallel::ParallelSource> CreateParallelSource(ResMgmt::BoundedMemoryResource *memory,
                                                                 const std::pmr::vector<Field *> &fields) override {
    if (m_batch_source == nullptr || !m_batch_source->ParallelSource()) return {};
    return m_batch_source->CreateParallelSource(memory, fields);
  }

  void SetNullRowFlag(bool value) override { m_source->SetNullRowFlag(value); }

  void UnlockRow() override {
    if (!m_replayed_row) m_source->UnlockRow();
  }

  void EndPSIBatchModeIfStarted() override { m_source->EndPSIBatchModeIfStarted(); }

  const VectorizedOperatorStats &GetOperatorStats() const { return m_stats; }

 private:
  struct Encoding {
    Field *field{nullptr};
    std::shared_ptr<Compress::Dictionary> dictionary;
  };

  size_t m_batch_capacity{0};

  const Encoding *FindEncoding(const Field *field) const;
  bool PushbackBatchTailImpl(const std::pmr::vector<ColumnChunk> &chunks, size_t from, size_t total);
  int ReadLive();
  bool RestoreResume();
  bool SaveResume();
  uint64_t NullTables() const;
  bool RestoreRow(const std::pmr::vector<ColumnChunk> &chunks, size_t row, uint64_t null_tables);
  bool AppendRow(std::pmr::vector<ColumnChunk> &chunks);
  bool AppendTail(std::pmr::vector<ColumnChunk> &chunks, size_t row);

  ResMgmt::MemoryBudget::Reservation m_reservation;
  ResMgmt::BoundedMemoryResource m_memory;
  unique_ptr_destroy_only<RowIterator> m_source;
  BatchReadable *m_batch_source{nullptr};
  std::pmr::vector<ColumnChunk> m_scalar_chunks;
  // Row-mode reads pull a full batch from the batch source and serve rows from
  // this buffer, instead of re-entering ReadBatch() once per row.
  std::pmr::vector<uint64_t> m_row_nulls;
  size_t m_scalar_pos{0}, m_scalar_count{0};
  bool m_scalar_eof{false};
  const char *m_operator_name{nullptr};

  pack_rows::TableCollection m_tables;
  std::pmr::vector<Encoding> m_encodings;
  std::pmr::vector<ColumnChunk> m_tail;
  std::pmr::vector<uint64_t> m_tail_nulls;
  std::pmr::vector<uint64_t> m_batch_nulls;
  std::pmr::vector<char> m_resume_storage;
  std::pmr::vector<char> m_decode_storage;
  String m_resume;
  size_t m_tail_start{0}, m_tail_count{0};
  bool m_have_resume{false}, m_replayed_row{false};
  bool m_can_encode_rows{false};
  bool m_setup_done{false}, m_source_setup_done{false};
  VectorizedOperatorStats m_stats;
  CardinalityObservation m_cardinality;
};
}  // namespace Executor
}  // namespace ShannonBase
#endif
