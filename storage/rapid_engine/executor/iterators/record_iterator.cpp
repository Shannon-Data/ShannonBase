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
#include "storage/rapid_engine/executor/iterators/record_iterator.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "scope_guard.h"
#include "sql/item.h"
#include "sql/iterators/timing_iterator.h"
#include "sql/join_optimizer/access_path.h"
#include "sql/opt_trace.h"
#include "sql/sql_executor.h"
#include "sql/sql_opt_exec_shared.h"
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/cost/cost.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/imcu.h"
#include "storage/rapid_engine/imcs/index/iterator.h"
#include "storage/rapid_engine/imcs/index/key_codec.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/imcs/table0view.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/optimizer/optimizer.h"
#include "storage/rapid_engine/optimizer/utils.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
namespace detail {
BorrowedRows::BorrowedRows(THD *thd, RowIterator *source, bool *skip_init)
    : RowIterator(thd), m_source(source), m_skip_init(skip_init) {}

bool BorrowedRows::Init() {
  if (m_skip_init && std::exchange(*m_skip_init, false)) return false;

  return m_source->Init();
}

void BorrowedRows::SetNullRowFlag(bool value) { m_source->SetNullRowFlag(value); }

void BorrowedRows::UnlockRow() { m_source->UnlockRow(); }

void BorrowedRows::StartPSIBatchMode() { m_source->StartPSIBatchMode(); }

void BorrowedRows::EndPSIBatchModeIfStarted() { m_source->EndPSIBatchModeIfStarted(); }

int BorrowedRows::Read() { return m_source->Read(); }
}  // namespace detail

std::shared_ptr<Compress::Dictionary> RecordDictionary(const Field *field) {
  if (!field || !Utils::Util::is_string(field->type()) || field->real_type() == MYSQL_TYPE_ENUM ||
      field->real_type() == MYSQL_TYPE_SET)
    return {};

  auto *table = Optimizer::Utils::rpd_lookup_func()(field->table);
  if (!table || table->type() == Imcs::RpdTable::TYPE::PARTTABLE || field->field_index() >= table->meta().fields.size())
    return {};

  return table->meta().fields[field->field_index()].dictionary;
}

bool CanBatchRecords(TABLE *table) {
  if (table == nullptr || table->s == nullptr || table->read_set == nullptr) return false;

  for (uint i = 0; i < table->s->fields; ++i) {
    if (!bitmap_is_set(table->read_set, i)) continue;

    Field *field = table->field[i];
    if (field == nullptr || Utils::Util::is_off_page(field)) return false;

    if (Utils::Util::is_string(field->type()) && field->real_type() != MYSQL_TYPE_ENUM &&
        field->real_type() != MYSQL_TYPE_SET) {
      if (!RecordDictionary(field)) return false;
    } else if (Utils::Util::normalized_length(field) != field->pack_length())
      return false;
  }

  return true;
}

namespace {
// Partition_helper owns pruning, per-partition cursors and ordered merges, so its
// native row interface must keep driving that state.
bool HasDirectLookupCursor(const TABLE *table) { return table != nullptr && table->part_info == nullptr; }
}  // namespace

bool SelectVectorizedLookup(THD *thd, AccessPath *path, bool costed_batch_consumer) {
  if (thd == nullptr || path == nullptr) return false;

  TABLE *table{nullptr};
  switch (path->type) {
    case AccessPath::REF:
      table = path->ref().table;
      break;
    case AccessPath::REF_OR_NULL:
      table = path->ref_or_null().table;
      break;
    case AccessPath::EQ_REF:
      table = path->eq_ref().table;
      break;
    default:
      return false;
  }

  if (!HasDirectLookupCursor(table) || !CanBatchRecords(table)) return false;

  DBUG_EXECUTE_IF("rapid_disable_vectorized_ref", { return false; });

  DBUG_EXECUTE_IF("rapid_force_vectorized_ref", { return true; });

  double columns{0}, strings{0}, width{0}, record_width = table->s->null_bytes;
  for (uint i = 0; i < table->s->fields; ++i) {
    if (!bitmap_is_set(table->read_set, i)) continue;

    const Field *field = table->field[i];
    ++columns;
    width += Utils::Util::normalized_length(field);
    record_width += field->pack_length();
    strings += RecordDictionary(field) != nullptr;
  }

  using Optimizer::RapidCostConstants;
  const auto work = Optimizer::RpdCostEstimator::NestedLoopBatchEstimator::estimate(
      path->num_output_rows(), columns, strings, width, record_width,
      std::min<size_t>(Utils::Util::hash_join_memory_budget(thd), 2 * SHANNON_MB), RapidCostConstants::kHashBuildPerRow,
      RapidCostConstants::kVectorDecompCostPerCell, RapidCostConstants::kHashLookupPerRow,
      RapidCostConstants::kArtRangeSetupCost, RapidCostConstants::kHashBuildCopyPerByte);
  // A selected batch NLJ already priced transport, so do not re-price per probe.
  return costed_batch_consumer ? work.valid : work.choose_batches();
}

namespace {
int BatchError() {
  my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid record transport could not preserve its batch input");
  return 1;
}
}  // namespace

VectorizedRecordIterator::VectorizedRecordIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source,
                                                   const Prealloced_array<TABLE *, 4> &tables, size_t budget,
                                                   double estimate, const char *operator_name,
                                                   ResMgmt::QueryMemoryOperator kind)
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

bool VectorizedRecordIterator::Init() {
  if (!m_reservation) return BatchError();

  m_cardinality.Reset();
  m_stats = {};
  m_tail_start = m_tail_count = 0;
  m_tail.clear();
  m_tail_nulls.clear();
  m_batch_nulls.clear();
  m_row_nulls.clear();
  m_scalar_pos = m_scalar_count = 0;
  m_scalar_eof = false;
  m_have_resume = m_replayed_row = false;

  if (!m_setup_done) {
    m_can_encode_rows = false;
    m_encodings.clear();

    size_t decode_width{0};
    size_t column_count{0}, row_bytes{sizeof(uint64_t)};
    for (const auto &entry : m_tables.tables()) column_count += entry.table->s->fields;

    if (!ShannonBase::Utils::Reserve(m_encodings, column_count)) return BatchError();

    for (const auto &entry : m_tables.tables()) {
      TABLE *table = entry.table;
      for (uint i = 0; i < table->s->fields; ++i) {
        if (!bitmap_is_set(table->read_set, i) && !bitmap_is_set(&table->read_set_internal, i)) continue;

        Field *field = table->field[i];
        m_encodings.push_back({field, RecordDictionary(field)});
        decode_width = std::max(decode_width, static_cast<size_t>(field->pack_length()));
        row_bytes += Utils::Util::normalized_length(field) + 1;
      }
    }

    if (!ShannonBase::Utils::Reserve(m_decode_storage, decode_width)) return BatchError();

    if (m_decode_storage.size() < decode_width) m_decode_storage.resize(decode_width);

    if (!PrepareBudgetedString(&m_resume, &m_resume_storage, pack_rows::ComputeRowSizeUpperBound(m_tables)))
      return BatchError();

    m_batch_capacity = SelectBatchRows(row_bytes, m_memory.limit() - m_memory.used(), 2);
    if (m_batch_capacity == 0 || !ShannonBase::Utils::Reserve(m_batch_nulls, m_batch_capacity)) return BatchError();

    m_setup_done = true;
  }

  DBUG_EXECUTE_IF("rapid_nlj_aux_bad_alloc", { return BatchError(); });

  if (m_source->Init()) return true;

  if (!m_source_setup_done) {
    m_batch_source = dynamic_cast<BatchReadable *>(m_source->real_iterator());
    if (m_batch_source && !m_batch_source->SupportsBatchRead()) m_batch_source = nullptr;

    m_can_encode_rows = true;
    for (const auto &entry : m_tables.tables()) m_can_encode_rows = m_can_encode_rows && CanBatchRecords(entry.table);

    if (m_batch_source) {
      // Projection/limit wrappers can expose an immutable dictionary for a temp
      // Field which is not itself owned by an IMCS table.
      for (auto &encoding : m_encodings) {
        auto dictionary = m_batch_source->Dictionary(encoding.field);
        if (dictionary) encoding.dictionary = std::move(dictionary);
      }
    }

    m_source_setup_done = true;
  }

  return false;
}

bool VectorizedRecordIterator::SupportsBatchRead() const { return m_batch_source || m_can_encode_rows; }

const VectorizedRecordIterator::Encoding *VectorizedRecordIterator::FindEncoding(const Field *field) const {
  for (const auto &encoding : m_encodings) {
    if (encoding.field == field) return &encoding;
  }

  return nullptr;
}

std::shared_ptr<Compress::Dictionary> VectorizedRecordIterator::Dictionary(const Field *field) const {
  const auto *encoding = FindEncoding(field);
  return encoding ? encoding->dictionary : nullptr;
}

bool VectorizedRecordIterator::SaveResume() {
  m_resume.length(0);
  if (pack_rows::StoreFromTableBuffers(m_tables, &m_resume)) return true;

  m_have_resume = true;
  return false;
}

bool VectorizedRecordIterator::RestoreResume() {
  if (!m_have_resume) return false;

  pack_rows::LoadIntoTableBuffers(m_tables, pointer_cast<const uchar *>(m_resume.ptr()));
  m_have_resume = false;
  return false;
}

uint64_t VectorizedRecordIterator::NullTables() const {
  uint64_t flags{0};
  size_t index{0};
  for (const auto &table : m_tables.tables()) {
    if (table.table->has_null_row()) flags |= uint64_t{1} << index;
    ++index;
  }

  return flags;
}

bool VectorizedRecordIterator::BatchNullRow(TABLE *table, size_t row) const {
  if (row >= m_batch_nulls.size()) return false;

  size_t index{0};
  for (const auto &entry : m_tables.tables()) {
    if (entry.table == table) return (m_batch_nulls[row] & (uint64_t{1} << index)) != 0;
    ++index;
  }

  return false;
}

int VectorizedRecordIterator::ReadLive() {
  m_replayed_row = false;

  const int result = m_source->Read();
  if (result == 0) {
    ++m_stats.rows_in;
    ++m_stats.rows_out;
  } else if (result == -1)
    m_cardinality.Finish(thd(), m_operator_name, m_stats.rows_out);

  return result;
}

bool VectorizedRecordIterator::AppendRow(std::pmr::vector<ColumnChunk> &chunks) {
  for (auto &chunk : chunks) {
    if (!chunk.valid()) continue;

    Field *field = chunk.source_field();
    const auto *encoding = FindEncoding(field);
    if (!encoding || chunk.width() != Utils::Util::normalized_length(field)) return true;

    if (field->is_null()) {
      if (!chunk.add(nullptr, 0, true)) return true;

      continue;
    }

    if (encoding->dictionary) {
      String view;
      int64 id{-1};
      if (field->type() == MYSQL_TYPE_STRING)
        id = encoding->dictionary->find_id(
            std::string_view(reinterpret_cast<const char *>(field->field_ptr()), field->pack_length()));

      if (id < 0) {
        const String *text = field->val_str(&view);
        if (!text) return true;

        id = encoding->dictionary->find_id(std::string_view(text->ptr(), text->length()));
      }

      if (id < 0 || static_cast<uint64_t>(id) > UINT32_MAX) return true;

      const uint32 code = static_cast<uint32>(id);
      if (!chunk.add(reinterpret_cast<const uchar *>(&code), sizeof(code), false)) return true;
    } else if (!chunk.add(field->field_ptr(), field->pack_length(), false))
      return true;

    m_stats.bytes_copied += chunk.width();
  }

  return false;
}

bool VectorizedRecordIterator::RestoreRow(const std::pmr::vector<ColumnChunk> &chunks, size_t row, uint64_t flags) {
  size_t index{0};
  for (const auto &table : m_tables.tables()) {
    table.table->set_found_row();

    (flags & (uint64_t{1} << index)) ? table.table->set_null_row() : table.table->reset_null_row();
    ++index;
  }

  for (const auto &chunk : chunks) {
    if (!chunk.valid()) continue;

    Field *field = chunk.source_field();
    if (field->table->has_null_row()) continue;

    if (chunk.nullable_fast(row)) {
      field->set_null();
      continue;
    }

    field->set_notnull();
    const auto *encoding = FindEncoding(field);
    if (!encoding) return true;

    if (encoding->dictionary) {
      uint32 id{0};
      std::memcpy(&id, chunk.data_fast(row), sizeof(id));
      // Init() reserved the widest decode target, so this never allocates.
      m_decode_storage.resize(field->pack_length());
      const auto length = encoding->dictionary->get(id, m_decode_storage.data(), m_decode_storage.size());
      Utils::ColumnMapGuard write_guard(field->table, Utils::ColumnMapGuard::TYPE::WRITE);
      if (!length || field->store(m_decode_storage.data(), *length, field->charset()) != TYPE_OK) return true;
    } else
      std::memcpy(field->field_ptr(), chunk.data_fast(row), field->pack_length());
  }

  return false;
}

bool VectorizedRecordIterator::AppendTail(std::pmr::vector<ColumnChunk> &chunks, size_t row) {
  if (chunks.size() != m_tail.size()) return true;

  for (size_t i = 0; i < chunks.size(); ++i) {
    if (chunks[i].valid() && !chunks[i].append_from(m_tail[i], row)) return true;
  }

  return false;
}

int VectorizedRecordIterator::Read() {
  if (m_tail_count) {
    if (RestoreRow(m_tail, m_tail_start, m_tail_nulls[m_tail_start])) return BatchError();

    ++m_tail_start;
    --m_tail_count;
    m_replayed_row = true;
    return 0;
  }

  if (m_batch_source) {
    if (m_scalar_chunks.empty()) {
      size_t count{0};
      for (const auto &entry : m_tables.tables()) count += entry.table->s->fields;

      if (!ShannonBase::Utils::Reserve(m_scalar_chunks, count)) return BatchError();

      // The transport grant can be as small as half a join buffer. Size
      // prefetch after paying for the chunk descriptors and batch NULL flags.
      const size_t available = m_memory.limit() - m_memory.used();
      const size_t headers = m_encodings.size() * sizeof(bit_array_t);
      size_t row_bytes = sizeof(uint64_t);
      for (const auto &encoding : m_encodings) row_bytes += Utils::Util::normalized_length(encoding.field) + 1;
      if (available <= headers) return BatchError();

      m_batch_capacity = std::min(m_batch_capacity, (available - headers) / row_bytes);
      if (!m_batch_capacity || !ShannonBase::Utils::Reserve(m_row_nulls, m_batch_capacity)) return BatchError();

      for (const auto &entry : m_tables.tables()) {
        for (uint i = 0; i < entry.table->s->fields; ++i) {
          Field *field = bitmap_is_set(entry.table->read_set, i) ? entry.table->field[i] : nullptr;
          m_scalar_chunks.emplace_back(field, m_batch_capacity, &m_memory);
          if (m_scalar_chunks.back().failed()) return BatchError();
        }
      }
    }

    if (m_scalar_pos < m_scalar_count) {
      const size_t row = m_scalar_pos++;
      if (RestoreRow(m_scalar_chunks, row, m_row_nulls[row])) return BatchError();

      m_replayed_row = true;
      return 0;
    }

    if (m_scalar_eof) return -1;

    for (auto &chunk : m_scalar_chunks) chunk.clear();
    m_row_nulls.clear();
    size_t rows{0};
    const int result = ReadBatch(m_scalar_chunks, m_batch_capacity, rows);
    if (result != 0 && result != HA_ERR_END_OF_FILE) return result;

    if (rows == 0) {
      m_scalar_eof = true;
      return -1;
    }

    if (rows > m_batch_capacity || m_batch_nulls.size() < rows) return BatchError();

    m_row_nulls.assign(m_batch_nulls.begin(), m_batch_nulls.begin() + rows);
    m_scalar_pos = 1;
    m_scalar_count = rows;
    m_scalar_eof = (result == HA_ERR_END_OF_FILE);
    if (RestoreRow(m_scalar_chunks, 0, m_row_nulls[0])) return BatchError();

    m_replayed_row = true;
    return 0;
  }

  if (RestoreResume()) return BatchError();

  return ReadLive();
}

int VectorizedRecordIterator::ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  rows = 0;
  if (!SupportsBatchRead()) return BatchError();

  if (!capacity) return 0;

  capacity = std::min(capacity, m_batch_capacity);
  m_batch_nulls.clear();
  if (m_tail_count) {
    while (rows < capacity && m_tail_count) {
      if (AppendTail(chunks, m_tail_start)) return BatchError();

      m_batch_nulls.push_back(m_tail_nulls[m_tail_start]);
      ++m_tail_start;
      --m_tail_count;
      ++rows;
    }

    m_replayed_row = true;
    ++m_stats.batches;
    return 0;
  }

  // A row-mode Read() may have prefetched a batch. If the next consumer uses
  // the batch API on the same iterator, hand out those buffered rows first so
  // switching between Read() and ReadBatch() never drops or reorders rows.
  if (m_scalar_pos < m_scalar_count) {
    const size_t count = std::min(capacity, m_scalar_count - m_scalar_pos);
    for (auto &target : chunks) {
      if (!target.valid()) continue;

      const auto source = std::find_if(m_scalar_chunks.begin(), m_scalar_chunks.end(), [&](const ColumnChunk &chunk) {
        return chunk.valid() && chunk.source_field() == target.source_field();
      });

      if (source == m_scalar_chunks.end() || !target.append_range_from(*source, m_scalar_pos, count))
        return BatchError();
    }

    const auto first = m_row_nulls.begin() + m_scalar_pos;
    m_batch_nulls.assign(first, first + count);
    m_scalar_pos += count;
    rows = count;
    m_replayed_row = true;
    ++m_stats.batches;

    return m_scalar_pos == m_scalar_count && m_scalar_eof ? HA_ERR_END_OF_FILE : 0;
  }

  if (m_scalar_eof) return HA_ERR_END_OF_FILE;

  // Replayed rows were counted when they first came from the source.
  auto report_batches = create_scope_guard([&] {
    if (rows != 0 && strcmp(m_operator_name, "ref") == 0) RAPID_COUNT(query_vectorized_ref_batch_rows_total, rows);
  });

  if (m_batch_source) {
    const int result = m_batch_source->ReadBatch(chunks, capacity, rows);
    if (result != 0 && result != HA_ERR_END_OF_FILE) {
      if (!thd()->is_error() && !thd()->killed) return BatchError();

      return result;
    }

    for (size_t row = 0; row < rows; ++row) {
      uint64_t flags{0};
      size_t index{0};
      for (const auto &entry : m_tables.tables()) {
        if (m_batch_source->BatchNullRow(entry.table, row)) flags |= uint64_t{1} << index;
        ++index;
      }

      m_batch_nulls.push_back(flags);
    }

    m_stats.rows_in += rows;
    m_stats.rows_out += rows;

    if (rows) ++m_stats.batches;
    if (result == HA_ERR_END_OF_FILE) m_cardinality.Finish(thd(), m_operator_name, m_stats.rows_out);

    m_replayed_row = true;
    return result;
  }

  if (RestoreResume()) return BatchError();

  while (rows < capacity) {
    const int result = ReadLive();
    if (result != 0) {
      if (result == -1 && rows != 0) {
        ++m_stats.batches;
        m_replayed_row = true;
      }

      return result == -1 ? HA_ERR_END_OF_FILE : result;
    }

    if (AppendRow(chunks)) return BatchError();

    m_batch_nulls.push_back(NullTables());
    ++rows;
  }

  if (SaveResume()) return BatchError();

  ++m_stats.batches;
  m_replayed_row = true;
  return 0;
}

bool VectorizedRecordIterator::PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from,
                                                 size_t total) {
  return PushbackBatchTailImpl(chunks, from, total);
}

bool VectorizedRecordIterator::PushbackBatchTailImpl(const std::pmr::vector<ColumnChunk> &chunks, size_t from,
                                                     size_t total) {
  if (from >= total) return false;

  if (total > m_batch_nulls.size()) return BatchError();

  std::pmr::vector<uint64_t> flags(&m_memory);
  if (!ShannonBase::Utils::Reserve(flags, total - from + m_tail_count)) return BatchError();

  flags.insert(flags.end(), m_batch_nulls.begin() + from, m_batch_nulls.begin() + total);
  flags.insert(flags.end(), m_tail_nulls.begin() + m_tail_start, m_tail_nulls.begin() + m_tail_start + m_tail_count);
  if (PushbackBatchTailShared(chunks, from, total, &m_tail, &m_tail_start, &m_tail_count, &m_stats.bytes_copied,
                              &m_memory))
    return BatchError();

  m_tail_nulls = std::move(flags);
  m_cardinality.Invalidate();

  return false;
}

namespace detail {
VectorizedLookup::VectorizedLookup(THD *thd, unique_ptr_destroy_only<RowIterator> native, TABLE *table,
                                   Index_lookup *ref, bool reverse, bool unique, bool or_null, ha_rows *examined)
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

bool VectorizedLookup::Init() {
  m_window = nullptr;
  m_first = true;
  m_done = false;
  m_null_phase = false;

  if (m_or_null) *m_ref->null_ref_key = false;
  if (!m_table->file->inited) m_cache_valid = false;
  if (m_native->Init()) return true;

  return false;
}

bool VectorizedLookup::SupportsBatchRead() const {
  return m_handler && HasDirectLookupCursor(m_table) && !m_table->file->pushed_cond &&
         !m_table->file->pushed_idx_cond && !m_ref->keypart_hash &&
         !(m_table->key_info[m_ref->key].flags & HA_MULTI_VALUED_KEY);
}

bool VectorizedLookup::PreservesBatchNullRows() const { return true; }

int VectorizedLookup::Read() {
  DBUG_EXECUTE_IF("rapid_require_batch_lookup", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid lookup unexpectedly used scalar Read");
    return 1;
  });
  return m_native->Read();
}

void VectorizedLookup::SetNullRowFlag(bool value) { m_native->SetNullRowFlag(value); }

void VectorizedLookup::UnlockRow() {
  if (!m_unique) m_table->file->unlock_row();
}

void VectorizedLookup::EndPSIBatchModeIfStarted() { m_native->EndPSIBatchModeIfStarted(); }

std::shared_ptr<Compress::Dictionary> VectorizedLookup::Dictionary(const Field *field) const {
  return RecordDictionary(field);
}

bool VectorizedLookup::PushbackBatchTail(const std::pmr::vector<ColumnChunk> &, size_t, size_t) {
  return BatchError();  // The owning record adapter handles lookahead.
}

Field *VectorizedLookup::ParallelProbeField() const {
  if (m_or_null || m_reverse || m_ref == nullptr || m_table == nullptr || m_ref->key < 0 ||
      m_ref->key >= static_cast<int>(m_table->s->keys) || m_ref->key_parts != 1 || !m_ref->items || !m_ref->items[0] ||
      (m_ref->cond_guards && m_ref->cond_guards[0]) || !SupportsBatchRead())
    return nullptr;

  Item *item = m_ref->items[0]->real_item();
  if (item->type() != Item::FIELD_ITEM) return nullptr;

  Field *field = down_cast<Item_field *>(item)->field;
  const auto &part = m_table->key_info[m_ref->key].key_part[0];
  if (!field || field->is_nullable() || field->table->is_nullable() || part.null_bit ||
      (field->type() != MYSQL_TYPE_LONG && field->type() != MYSQL_TYPE_LONGLONG) || !field->eq_def(part.field) ||
      field->is_unsigned() != part.field->is_unsigned() || field->pack_length() != m_ref->key_length ||
      part.store_length != m_ref->key_length)
    return nullptr;

  return field;
}

Field *VectorizedLookup::DirectProbeField() const {
  if (m_unique || m_or_null || m_reverse || m_ref->key_parts != 1 || !m_ref->items || !m_ref->items[0] ||
      (m_ref->cond_guards && m_ref->cond_guards[0]) || !SupportsBatchRead())
    return nullptr;
  Item *item = m_ref->items[0]->real_item();
  if (item->type() != Item::FIELD_ITEM) return nullptr;

  Field *field = down_cast<Item_field *>(item)->field;
  const auto &part = m_table->key_info[m_ref->key].key_part[0];
  if (!field || field->is_nullable() || field->table->is_nullable() || part.null_bit ||
      (field->type() != MYSQL_TYPE_LONG && field->type() != MYSQL_TYPE_LONGLONG) || !field->eq_def(part.field) ||
      field->is_unsigned() != part.field->is_unsigned() || field->pack_length() != m_ref->key_length ||
      part.store_length != m_ref->key_length)
    return nullptr;

  return field;
}

// The coordinator owns the outer batch and the read view. Each worker
// walks a private ART cursor and publishes only candidate IDs, into the
// slice belonging to the logical key. Visibility stays in index_batch().
LookupSource::LookupSource(const IndexProbeWindow &window, Imcs::Index::ART *index,
                           const Imcs::ArtIndexDescriptor &descriptor,
                           std::pmr::vector<IndexProbeWindow::Range> &ranges)
    : m_window(window), m_index(index), m_descriptor(descriptor), m_ranges(ranges) {}

size_t LookupSource::MaxThreads() const { return (m_window.count + kKeys - 1) / kKeys; }

uint64_t LookupSource::MaxOrdinal() const { return m_window.count - 1; }

size_t LookupSource::LocalStateBytes() const { return sizeof(Local) + m_descriptor.max_art_key_length; }

std::unique_ptr<Parallel::LocalSourceState> LookupSource::CreateLocalState(Parallel::ExecutionContext &) {
  return std::make_unique<Local>(*this);
}

LookupSource::Local::Local(LookupSource &source) : m_source(source), m_cursor(source.m_index) {}

void LookupSource::Local::Assign(size_t slot) { m_begin = slot * LookupSource::kKeys; }

Parallel::ParallelResultType LookupSource::Local::GetData(Parallel::ExecutionContext &ctx, DataChunk &chunk) {
  using Result = Parallel::ParallelResultType;
  using Codec = Imcs::Index::RapidKeyCodec;
  const auto &window = m_source.m_window;
  const size_t begin = m_begin ? *m_begin : m_source.m_next.fetch_add(LookupSource::kKeys, std::memory_order_relaxed);
  if (begin >= window.count || m_source.retry.load(std::memory_order_relaxed)) return Result::kFinished;

  const size_t end = std::min(window.count, begin + LookupSource::kKeys);
  const uint width = window.keys->width();
  chunk.Reset();

  for (size_t i = begin; i < end; ++i) {
    if (ctx.Cancelled()) return Result::kFinished;

    auto &range = m_source.m_ranges[i];
    range.count = 0;
    range.value_offset = SIZE_MAX;  // Row IDs only until the gather owns storage.
    const size_t row = window.selection->empty() ? i : (*window.selection)[i];
    if (window.keys->nullable_fast(row)) continue;

    if (!Codec::EncodeSearchKey(m_source.m_descriptor, window.keys->data_fast(row), width, width, &m_key)) {
      ctx.RequestSerialRetry();
      return Result::kFinished;
    }

    m_cursor.init_scan(m_key.data(), m_key.size(), true, m_key.data(), m_key.size(), true);
    range.count = m_cursor.read_rowids(range.ids, std::size(range.ids), false);
    if (range.count == std::size(range.ids)) {
      // The range might continue. Replay the unpublished window with
      // the ordinary resumable cursor rather than truncating a key.
      m_source.retry.store(true, std::memory_order_relaxed);
      ctx.RequestSerialRetry();
      return Result::kFinished;
    }
  }
  chunk.rows = end - begin;
  return Result::kHaveMoreOutput;
}

// Gather tasks may run on a different worker from the ART walk. The
// cursor's pinned IMCUs and read view outlive the dispatch. Only normalized
// slot copies leave the IMCU read lock, never pointers to version images.
LookupGather::LookupGather(THD *worker, const Rapid_scan_context &snapshot) {
  m_context.m_thd = worker;
  m_context.m_trx = snapshot.m_trx;
  m_context.m_extra_info.m_trxid = snapshot.m_extra_info.m_trxid;
  m_context.m_extra_info.m_scn = snapshot.m_extra_info.m_scn;
  m_context.m_schema_name = snapshot.m_schema_name;
  m_context.m_table_name = snapshot.m_table_name;
  m_context.limit = m_context.rows_returned = 0;
  // ScratchBytes charges one full claim. Avoid transient double
  // allocations as this worker picks up progressively larger claims.
  m_candidates.reserve(kMaxCandidates);
  m_offsets.reserve(kMaxCandidates);
}

bool LookupGather::Read(size_t slot, Ranges &ranges, const Imcus &imcus, size_t span,
                        const std::vector<uint32_t> &projection, const std::vector<size_t> &widths,
                        std::pmr::vector<uchar> &values, std::atomic<size_t> &used, size_t stride,
                        Parallel::ExecutionContext &ctx) {
  const size_t first = slot * LookupSource::kKeys;
  size_t end = std::min(ranges.size(), first + LookupSource::kKeys);
  size_t count = 0;
  for (size_t i = first; i < end; ++i) count += ranges[i].count;
  if (!count) return true;

  // Reserve one disjoint slice per claim. A small grant may fit just
  // a prefix of the claim. Keep whole keys so the cursor can consume
  // the remaining RowIDs without replaying any completed gather.
  const size_t capacity = values.size() / stride;
  size_t base = used.load(std::memory_order_relaxed);
  for (;;) {
    while (base + count > capacity) count -= ranges[--end].count;
    if (!count) return true;
    if (used.compare_exchange_weak(base, base + count, std::memory_order_relaxed)) break;
  }

  // Counting-sort by IMCU. Output addresses preserve logical key order,
  // including repeated keys and multiple candidates for the same row.
  m_ends.assign(imcus.size() + 1, 0);
  for (size_t i = first; i < end; ++i) {
    const auto &range = ranges[i];
    for (size_t j = 0; j < range.count; ++j) {
      const size_t imcu = range.ids[j] / span;
      if (imcu >= imcus.size() || !imcus[imcu]) return false;
      ++m_ends[imcu + 1];
    }
  }

  for (size_t i = 1; i < m_ends.size(); ++i) m_ends[i] += m_ends[i - 1];

  m_candidates.resize(count);
  for (size_t i = first; i < end; ++i) {
    auto &range = ranges[i];
    range.value_offset = base * stride;
    for (size_t j = 0; j < range.count; ++j) {
      const auto id = range.ids[j];
      auto *dest = values.data() + base++ * stride;
      *dest = 0;
      m_candidates[m_ends[id / span]++] = {static_cast<uint32_t>(id % span), dest};
    }
  }

  size_t begin = 0;
  for (size_t i = 0; i < imcus.size(); ++i) {
    if (begin == m_ends[i]) continue;
    if (ctx.Cancelled()) return false;

    m_offsets.clear();
    for (size_t j = begin; j < m_ends[i]; ++j) m_offsets.push_back(m_candidates[j].offset);

    size_t next = begin;
    bool valid = true;
    auto collect = [&](row_id_t id, const std::vector<const uchar *> &cells) {
      while (next < m_ends[i] && m_candidates[next].offset != id % span) ++next;
      if (next == m_ends[i]) {
        valid = false;
        return;
      }
      auto *out = m_candidates[next++].dest;
      auto *mask = out;
      const size_t bytes = IndexProbeWindow::MaskBytes(widths.size());
      std::memset(mask, 0, bytes);
      mask[0] = 1;
      out += bytes;
      for (size_t col = 0; col < widths.size(); ++col) {
        if (cells[col])
          std::memcpy(out, cells[col], widths[col]);
        else
          mask[(col + 1) / 8] |= 1u << ((col + 1) % 8);
        out += widths[col];
      }
    };

    imcus[i]->scan_rows_vectorized(&m_context, m_offsets, m_empty, projection, collect);
    if (!valid) return false;

    begin = m_ends[i];
  }
  return true;
}

size_t LookupGather::ScratchBytes(size_t imcus, size_t stride) {
  return kMaxCandidates * (sizeof(Candidate) + sizeof(uint32_t)) + (imcus + 1) * sizeof(size_t) +
         SHANNON_BATCH_NUM * (stride + sizeof(row_id_t)) + sizeof(LookupGather);
}

LookupJoinSource::LookupJoinSource(
    ResMgmt::BoundedMemoryResource *memory, std::unique_ptr<Parallel::ParallelSource> outer, JoinType type,
    const std::pmr::vector<Field *> &output_fields, const std::pmr::vector<Field *> &outer_fields,
    const std::pmr::vector<Field *> &inner_fields, const std::pmr::vector<ParallelJoinColumn> &output_columns,
    size_t outer_key_source, size_t key_width, Imcs::Index::ART *art, const Imcs::ArtIndexDescriptor *descriptor,
    Snapshot snapshot, std::vector<std::unique_ptr<Imcs::Predicate>> predicates,
    std::pmr::vector<VectorizedExpression> programs, std::vector<ResidualField> residual_fields)
    : m_outer(std::move(outer)),
      m_type(type),
      m_output_fields(output_fields, memory),
      m_outer_fields(outer_fields, memory),
      m_inner_fields(inner_fields, memory),
      m_output_columns(output_columns, memory),
      m_outer_key_source(outer_key_source),
      m_key_width(key_width),
      m_art(art),
      m_descriptor(descriptor),
      m_snapshot(std::move(snapshot)),
      m_storage_predicates(std::move(predicates)),
      m_residual_programs(std::move(programs)),
      m_residual_fields(std::move(residual_fields)) {
  m_projection.reserve(m_inner_fields.size());
  m_inner_widths.reserve(m_inner_fields.size());
  m_inner_value_offsets.reserve(m_inner_fields.size());
  size_t value_offset = m_inner_fields.size() / 8 + 1;
  for (Field *field : m_inner_fields) {
    m_projection.push_back(field->field_index());
    const size_t width = Utils::Util::normalized_length(field);
    m_inner_widths.push_back(width);
    m_inner_value_offsets.push_back(value_offset);
    value_offset += width;
  }
  m_value_stride = value_offset;
  const uint64_t last = m_outer->MaxOrdinal();
  m_max_ordinal = last >= UINT64_MAX / kOrdinalStride ? UINT64_MAX : (last + 1) * kOrdinalStride - 1;
}

size_t LookupJoinSource::MaxThreads() const { return m_outer->MaxThreads(); }
uint64_t LookupJoinSource::MaxOrdinal() const { return m_max_ordinal; }
void LookupJoinSource::CommitStats() { m_outer->CommitStats(); }

LookupJoinSource::LocalState::LocalState(LookupJoinSource *source, Parallel::ExecutionContext &context,
                                         std::unique_ptr<Parallel::LocalSourceState> outer)
    : m_source(source),
      m_outer_state(std::move(outer)),
      m_outer_chunk(context.memory),
      m_residual_chunks(context.memory),
      m_residuals(context.memory),
      m_values(context.memory),
      m_cursor(source->m_art) {
  m_context.m_thd = context.worker;
  m_context.m_trx = source->m_snapshot.trx;
  m_context.m_extra_info.m_trxid = source->m_snapshot.trxid;
  m_context.m_extra_info.m_scn = source->m_snapshot.scn;
  m_context.m_extra_info.m_keynr = source->m_snapshot.keynr;
  m_context.m_schema_name = source->m_snapshot.schema_name;
  m_context.m_table_name = source->m_snapshot.table_name;
  m_context.limit = 0;
  m_context.rows_returned = 0;
  m_ids.resize(LookupJoinSource::kOrdinalStride);
  m_key.reserve(source->m_descriptor != nullptr ? source->m_descriptor->max_art_key_length : 0);
  m_slot_rowids.reserve(LookupJoinSource::kMaxCandidates);
  m_slot_ordinals.reserve(LookupJoinSource::kMaxCandidates);
  m_slot_outer_phys.reserve(LookupJoinSource::kMaxCandidates);
  m_group.reserve(LookupJoinSource::kMaxCandidates);
  m_offsets.reserve(LookupJoinSource::kMaxCandidates);
}

bool LookupJoinSource::LocalState::Init(Parallel::ExecutionContext &context) {
  m_predicates.clear();
  m_predicates.reserve(m_source->m_storage_predicates.size());
  for (const auto &predicate : m_source->m_storage_predicates) {
    if (predicate) m_predicates.push_back(predicate->clone());
  }

  if (!m_source->m_residual_fields.empty() && !Utils::Reserve(m_residual_chunks, m_source->m_residual_fields.size()))
    return false;
  for (const auto &field : m_source->m_residual_fields) {
    m_residual_chunks.emplace_back(field.field, 1, context.memory);
    if (m_residual_chunks.back().failed()) return false;
  }

  if (!m_source->m_residual_programs.empty() && !Utils::Reserve(m_residuals, m_source->m_residual_programs.size()))
    return false;
  for (const auto &program : m_source->m_residual_programs) {
    m_residuals.emplace_back(context.memory);
    if (!m_residuals.back().CopyProgram(program)) return false;
  }
  return true;
}

Parallel::ParallelResultType LookupJoinSource::LocalState::GetData(Parallel::ExecutionContext &context,
                                                                   DataChunk &chunk) {
  if (context.Cancelled()) return Result::kFinished;
  if (!chunk.Prepare(m_source->m_output_fields, Parallel::ParallelSource::kBatchRows)) {
    context.Fail();
    return Result::kFinished;
  }

  constexpr size_t capacity{Parallel::ParallelSource::kBatchRows};
  for (;;) {
    if (context.Cancelled()) return Result::kFinished;
    if (m_outer_finished) {
      if (!chunk.ordinals.empty()) return Emit(chunk);
      return Result::kFinished;
    }

    if (!m_outer_loaded) {
      const Result result = m_outer_state->GetData(context, m_outer_chunk);
      if (result != Result::kHaveMoreOutput) {
        if (!context.Ok() || result == Result::kBlocked) return result;
        m_outer_finished = true;
        continue;
      }
      if (m_outer_chunk.ordinals.size() < m_outer_chunk.rows) {
        context.RequestSerialRetry();
        return Result::kFinished;
      }
      m_outer_loaded = true;
      m_outer_pos = 0;
      m_outer_count = m_outer_chunk.selection.empty() ? m_outer_chunk.rows : m_outer_chunk.selection.size();
      m_window_loaded = false;
    }

    if (!m_window_loaded) {
      if (m_outer_pos >= m_outer_count) {
        m_outer_loaded = false;
        continue;
      }
      if (!BuildWindow(context)) return Result::kFinished;
    }

    while (m_window_loaded) {
      if (m_emit_row >= m_window_rows.size()) {
        m_window_loaded = false;
        break;
      }
      if (chunk.ordinals.size() >= capacity) break;

      const WindowRow &row = m_window_rows[m_emit_row];
      const JoinType type = m_source->m_type;
      const auto row_done = [&]() {
        ++m_emit_row;
        m_emit_slot = 0;
        m_emit_found = false;
      };

      if (type == JoinType::SEMI) {
        size_t slot = m_emit_slot;
        while (slot < row.slot_count && !Present(row.begin_slot + slot)) ++slot;
        if (slot >= row.slot_count) {
          row_done();
          continue;
        }
        if (!AppendStoredMatch(chunk, row, row.begin_slot + slot, m_slot_ordinals[row.begin_slot + slot])) {
          context.Fail();
          return Result::kFinished;
        }
        row_done();
        continue;
      }

      if (type == JoinType::ANTI) {
        if (!m_emit_found) {
          size_t slot = m_emit_slot;
          while (slot < row.slot_count && !Present(row.begin_slot + slot)) ++slot;
          m_emit_slot = slot;
          if (slot < row.slot_count) {
            m_emit_found = true;
            row_done();
            continue;
          }
          if (!AppendComplement(chunk, row)) {
            context.Fail();
            return Result::kFinished;
          }
          row_done();
          continue;
        }
        row_done();
        continue;
      }

      size_t slot = m_emit_slot;
      while (slot < row.slot_count && !Present(row.begin_slot + slot)) ++slot;
      m_emit_slot = slot;
      if (slot < row.slot_count) {
        if (!AppendStoredMatch(chunk, row, row.begin_slot + slot, m_slot_ordinals[row.begin_slot + slot])) {
          context.Fail();
          return Result::kFinished;
        }
        m_emit_found = true;
        ++m_emit_slot;
        continue;
      }

      if (type == JoinType::OUTER && !m_emit_found) {
        if (!AppendComplement(chunk, row)) {
          context.Fail();
          return Result::kFinished;
        }
      }
      row_done();
    }

    if (!chunk.ordinals.empty()) return Emit(chunk);
  }
}

Parallel::ParallelResultType LookupJoinSource::LocalState::Emit(DataChunk &chunk) {
  chunk.rows = chunk.ordinals.size();
  chunk.selection.clear();
  return Result::kHaveMoreOutput;
}

bool LookupJoinSource::LocalState::Present(size_t slot) const {
  const uchar *stored = m_values.data() + slot * m_source->m_value_stride;
  return (stored[0] & 1u) != 0;
}

bool LookupJoinSource::LocalState::LoadIds(Parallel::ExecutionContext &context) {
  m_ids_count = 0;
  if (m_source->m_outer_key_source >= m_outer_chunk.columns.size()) {
    context.RequestSerialRetry();
    return false;
  }
  const auto &keys = m_outer_chunk.columns[m_source->m_outer_key_source];
  if (!keys.valid() || keys.width() != m_source->m_key_width) {
    context.RequestSerialRetry();
    return false;
  }
  if (keys.nullable_fast(m_outer_phys)) return true;
  if (!Imcs::Index::RapidKeyCodec::EncodeSearchKey(*m_source->m_descriptor, keys.data_fast(m_outer_phys),
                                                   m_source->m_key_width, m_source->m_key_width, &m_key)) {
    context.RequestSerialRetry();
    return false;
  }
  m_cursor.init_scan(m_key.data(), m_key.size(), true, m_key.data(), m_key.size(), true);
  m_ids_count = m_cursor.read_rowids(m_ids.data(), LookupJoinSource::kOrdinalStride, false);
  if (m_ids_count == LookupJoinSource::kOrdinalStride) {
    context.RequestSerialRetry();
    return false;
  }
  return true;
}

bool LookupJoinSource::LocalState::BuildWindow(Parallel::ExecutionContext &context) {
  m_window_rows.clear();
  m_slot_rowids.clear();
  m_slot_ordinals.clear();
  m_slot_outer_phys.clear();
  m_window_loaded = false;
  m_emit_row = m_emit_slot = 0;
  m_emit_found = false;

  const size_t span = m_source->m_snapshot.span;
  if (span == 0) {
    context.RequestSerialRetry();
    return false;
  }

  size_t slots{0};
  while (m_outer_pos < m_outer_count) {
    const size_t row = m_outer_chunk.selection.empty() ? m_outer_pos : m_outer_chunk.selection[m_outer_pos];
    if (row >= m_outer_chunk.rows || row >= m_outer_chunk.ordinals.size()) {
      context.RequestSerialRetry();
      return false;
    }
    m_outer_phys = row;
    const uint64_t ordinal = m_outer_chunk.ordinals[row];
    if (ordinal > UINT64_MAX / LookupJoinSource::kOrdinalStride) {
      context.RequestSerialRetry();
      return false;
    }
    const uint64_t base = ordinal * LookupJoinSource::kOrdinalStride;
    if (!LoadIds(context)) return false;
    if (slots + m_ids_count > LookupJoinSource::kMaxCandidates && !m_window_rows.empty()) break;

    WindowRow window_row;
    window_row.outer_phys = row;
    window_row.base_ordinal = base;
    window_row.begin_slot = slots;
    window_row.slot_count = m_ids_count;
    m_window_rows.push_back(window_row);
    for (size_t i = 0; i < m_ids_count; ++i) {
      m_slot_rowids.push_back(m_ids[i]);
      m_slot_ordinals.push_back(base + i);
      m_slot_outer_phys.push_back(row);
    }
    slots += m_ids_count;
    ++m_outer_pos;
    if (slots >= LookupJoinSource::kMaxCandidates) break;
  }

  if (m_window_rows.empty()) {
    context.RequestSerialRetry();
    return false;
  }

  const size_t stride = m_source->m_value_stride;
  if (slots != 0) {
    if (slots > SIZE_MAX / stride) {
      context.RequestSerialRetry();
      return false;
    }
    m_values.resize(slots * stride);
    if (!m_values.empty()) std::memset(m_values.data(), 0, slots * stride);

    const size_t imcu_count = m_source->m_snapshot.imcus.size();
    m_group_ends.assign(imcu_count + 1, 0);
    for (size_t slot = 0; slot < slots; ++slot) {
      const size_t imcu = m_slot_rowids[slot] / span;
      if (imcu >= imcu_count || !m_source->m_snapshot.imcus[imcu]) {
        context.RequestSerialRetry();
        return false;
      }
      ++m_group_ends[imcu + 1];
    }
    for (size_t i = 1; i <= imcu_count; ++i) m_group_ends[i] += m_group_ends[i - 1];
    m_group.resize(slots);
    std::vector<size_t> cursor(m_group_ends.begin(), m_group_ends.end() - 1);
    for (size_t slot = 0; slot < slots; ++slot) {
      const row_id_t id = m_slot_rowids[slot];
      const size_t imcu = id / span;
      m_group[cursor[imcu]++] = {static_cast<uint32_t>(id % span), static_cast<uint32_t>(slot)};
    }

    const size_t inner_fields = m_source->m_inner_fields.size();
    for (size_t imcu = 0; imcu < imcu_count; ++imcu) {
      const size_t begin = m_group_ends[imcu];
      const size_t end = m_group_ends[imcu + 1];
      if (begin == end) continue;
      if (context.Cancelled()) return false;
      m_offsets.clear();
      for (size_t i = begin; i < end; ++i) m_offsets.push_back(m_group[i].offset);

      size_t next = begin;
      bool valid{true};
      m_residual_retry = false;
      const auto collect = [&](row_id_t rid, const std::vector<const uchar *> &cells) {
        if (m_residual_retry) return;
        const uint32_t offset = static_cast<uint32_t>(rid % span);
        while (next < end && m_group[next].offset != offset) ++next;
        if (next == end) {
          valid = false;
          return;
        }
        const size_t slot = m_group[next++].slot;
        if (!ResidualPass(cells, m_slot_outer_phys[slot])) return;

        uchar *stored = m_values.data() + slot * stride;
        stored[0] = 1;
        for (size_t i = 0; i < inner_fields; ++i) {
          const uchar *cell = i < cells.size() ? cells[i] : nullptr;
          if (cell != nullptr) {
            std::memcpy(stored + m_source->m_inner_value_offsets[i], cell, m_source->m_inner_widths[i]);
          } else {
            const size_t bit = i + 1;
            stored[bit / 8] |= static_cast<uchar>(1u << (bit % 8));
          }
        }
      };
      m_source->m_snapshot.imcus[imcu]->scan_rows_vectorized(&m_context, m_offsets, m_predicates,
                                                             m_source->m_projection, collect);
      if (m_residual_retry || !valid) {
        context.RequestSerialRetry();
        return false;
      }
    }
  }

  m_window_loaded = true;
  m_emit_row = m_emit_slot = 0;
  m_emit_found = false;
  return true;
}

bool LookupJoinSource::LocalState::ResidualPass(const std::vector<const uchar *> &cells, size_t outer_phys) {
  if (m_residuals.empty()) return true;
  for (size_t i = 0; i < m_source->m_residual_fields.size(); ++i) {
    const auto &field = m_source->m_residual_fields[i];
    auto &chunk = m_residual_chunks[i];
    chunk.clear();
    if (field.inner) {
      if (field.index >= cells.size()) {
        m_residual_retry = true;
        return false;
      }
      const uchar *cell = cells[field.index];
      if (cell != nullptr) {
        if (!chunk.add(cell, field.width, false)) {
          m_residual_retry = true;
          return false;
        }
      } else if (!chunk.add(nullptr, 0, true)) {
        m_residual_retry = true;
        return false;
      }
    } else {
      if (field.index >= m_outer_chunk.columns.size() || !m_outer_chunk.columns[field.index].valid()) {
        m_residual_retry = true;
        return false;
      }
      const auto &source = m_outer_chunk.columns[field.index];
      if (source.nullable_fast(outer_phys)) {
        if (!chunk.add(nullptr, 0, true)) {
          m_residual_retry = true;
          return false;
        }
      } else if (!chunk.add(source.data_fast(outer_phys), field.width, false)) {
        m_residual_retry = true;
        return false;
      }
    }
  }

  for (auto &expression : m_residuals) {
    if (!expression.Evaluate(m_residual_chunks, 1)) {
      m_residual_retry = true;
      return false;
    }
    if (!expression.Matches(0)) return false;
  }
  return true;
}

bool LookupJoinSource::LocalState::AppendStoredMatch(DataChunk &chunk, const WindowRow &row, size_t slot,
                                                     uint64_t ordinal) {
  const uchar *stored = m_values.data() + slot * m_source->m_value_stride;
  for (const auto &column : m_source->m_output_columns) {
    auto &target = chunk.columns[column.target];
    if (!target.valid()) continue;

    if (column.inner) {
      const size_t field = column.source;
      const size_t bit = field + 1;
      const bool is_null = (stored[bit / 8] & (1u << (bit % 8))) != 0;
      const uchar *data = stored + m_source->m_inner_value_offsets[field];
      if (!target.add(is_null ? nullptr : data, is_null ? 0 : target.width(), is_null)) return false;
    } else if (!target.append_from(m_outer_chunk.columns[column.source], row.outer_phys)) {
      return false;
    }
  }
  chunk.ordinals.push_back(ordinal);
  return true;
}

bool LookupJoinSource::LocalState::AppendComplement(DataChunk &chunk, const WindowRow &row) {
  for (const auto &column : m_source->m_output_columns) {
    auto &target = chunk.columns[column.target];
    if (!target.valid()) continue;
    if (column.inner) {
      if (!target.add(nullptr, 0, true)) return false;
    } else if (!target.append_from(m_outer_chunk.columns[column.source], row.outer_phys)) {
      return false;
    }
  }
  const uint64_t position = m_source->m_type == JoinType::OUTER ? LookupJoinSource::kOrdinalStride - 1 : 0;
  chunk.ordinals.push_back(row.base_ordinal + position);
  return true;
}

size_t LookupJoinSource::LocalStateBytes() const {
  size_t bytes = m_outer->LocalStateBytes() + 64 * 1024;
  const auto chunk_bytes = [](const std::pmr::vector<Field *> &fields) {
    size_t total{0};
    for (const Field *field : fields)
      total += sizeof(ColumnChunk) + kBatchRows * (Utils::Util::normalized_length(field) + 1) + 1024;
    return total;
  };

  bytes += chunk_bytes(m_outer_fields) + chunk_bytes(m_output_fields);
  size_t projected{0};
  for (const Field *field : m_inner_fields) projected += Utils::Util::normalized_length(field);

  bytes += SHANNON_BATCH_NUM * (sizeof(const uchar *) * (m_projection.size() + 8) + 2 * projected) + 1024;
  bytes += kOrdinalStride * sizeof(row_id_t);
  bytes += m_descriptor != nullptr ? m_descriptor->max_art_key_length : 0;

  for (const auto &field : m_residual_fields) bytes += sizeof(ColumnChunk) + field.width + 64;

  for (const auto &program : m_residual_programs) bytes += program.row_bytes() + 256;
  bytes += kMaxCandidates * (m_value_stride + sizeof(row_id_t) + sizeof(uint64_t) + sizeof(size_t) + 16) + 1024 * 64;
  return bytes;
}

std::unique_ptr<Parallel::LocalSourceState> LookupJoinSource::CreateLocalState(Parallel::ExecutionContext &context) {
  auto outer = m_outer->CreateLocalState(context);
  if (!outer) {
    if (context.Ok()) context.Fail();
    return nullptr;
  }
  auto state = std::make_unique<LocalState>(this, context, std::move(outer));
  if (!state->Init(context)) {
    context.Fail();
    return nullptr;
  }
  return state;
}

namespace {
// Parallel nested-loop lookup. Workers own private ART cursors and scan the
// coordinator's pinned IMCU snapshot; the probe row is never materialized into
// a shared TABLE record buffer.
bool LookupPredicateLeavesSafe(const Imcs::Predicate *predicate) {
  if (predicate == nullptr) return false;
  if (predicate->is_compound()) {
    const auto *compound = static_cast<const Imcs::Compound_Predicate *>(predicate);
    if (compound->children.empty()) return false;
    for (const auto &child : compound->children)
      if (!LookupPredicateLeavesSafe(child.get())) return false;
    return true;
  }
  return Optimizer::Utils::is_storage_index_predicate_safe(predicate);
}

bool ConvertLookupCondition(THD *thd, Item *item, std::unique_ptr<Imcs::Predicate> *out) {
  if (item == nullptr || out == nullptr) return false;

  if (item->type() == Item::COND_ITEM) {
    auto *cond = down_cast<Item_cond *>(item);
    Imcs::PredicateOperator op;
    switch (cond->functype()) {
      case Item_func::COND_AND_FUNC:
        op = Imcs::PredicateOperator::AND;
        break;
      case Item_func::COND_OR_FUNC:
        op = Imcs::PredicateOperator::OR;
        break;
      default:
        return false;
    }

    auto compound = std::make_unique<Imcs::Compound_Predicate>(op);
    List_iterator<Item> children(*cond->argument_list());
    Item *child{nullptr};
    while ((child = children++)) {
      std::unique_ptr<Imcs::Predicate> converted;
      if (!ConvertLookupCondition(thd, child, &converted)) return false;

      if (converted) compound->add_child(std::move(converted));
    }

    if (compound->children.empty()) return false;

    *out = std::move(compound);
    return true;
  }

  auto predicate = Optimizer::Optimizer::convert_item_to_predicate(thd, item);
  if (!predicate || !LookupPredicateLeavesSafe(predicate.get())) return false;

  *out = std::move(predicate);
  return true;
}

void SplitLookupCondition(THD *thd, Item *item, std::vector<std::unique_ptr<Imcs::Predicate>> &storage,
                          std::vector<Item *> &residual) {
  if (item == nullptr) return;

  if (item->type() == Item::COND_ITEM) {
    auto *cond = down_cast<Item_cond *>(item);
    if (cond->functype() == Item_func::COND_AND_FUNC) {
      List_iterator<Item> children(*cond->argument_list());
      Item *child{nullptr};
      while ((child = children++)) SplitLookupCondition(thd, child, storage, residual);
      return;
    }
  }

  std::unique_ptr<Imcs::Predicate> predicate;
  if (ConvertLookupCondition(thd, item, &predicate)) {
    if (predicate) storage.push_back(std::move(predicate));
    return;
  }

  residual.push_back(item);
}
}  // namespace

std::unique_ptr<Parallel::ParallelSource> VectorizedLookup::CreateParallelJoin(
    ResMgmt::BoundedMemoryResource *memory, Item *condition, JoinType join_type,
    std::unique_ptr<Parallel::ParallelSource> outer, const std::pmr::vector<Field *> &output_fields,
    const std::pmr::vector<Field *> &outer_fields, const std::pmr::vector<Field *> &inner_fields,
    const std::pmr::vector<ParallelJoinColumn> &output_columns) {
  if (!memory || !outer || m_or_null || m_reverse || m_ref == nullptr || m_table == nullptr ||
      m_table->part_info != nullptr || m_ref->key < 0 || m_ref->key >= static_cast<int>(m_table->s->keys) ||
      m_ref->key_parts != 1 || !m_ref->items || !m_ref->items[0] || (m_ref->cond_guards && m_ref->cond_guards[0]) ||
      !SupportsBatchRead() || !m_handler || !m_handler->m_rpd_table)
    return {};

  auto *cursor = m_handler->m_cursor.get();
  if (!cursor || !cursor->m_scan_context || cursor->m_scan_imcus.empty()) return {};
  auto *table = m_handler->m_rpd_table;
  const size_t span = table->meta().rows_per_imcu;
  if (span == 0) return {};
  auto *index = table->get_index(m_ref->key);
  const auto *descriptor = table->get_art_index_descriptor(m_ref->key);
  if (!descriptor || !index || !index->initialized() || !index->impl() || index->has_versioned_keys()) return {};

  Item *item = m_ref->items[0]->real_item();
  if (item->type() != Item::FIELD_ITEM) return {};
  Field *key_field = down_cast<Item_field *>(item)->field;
  const auto &part = m_table->key_info[m_ref->key].key_part[0];
  if (!key_field || key_field->is_nullable() || key_field->table->is_nullable() || part.null_bit ||
      (key_field->type() != MYSQL_TYPE_LONG && key_field->type() != MYSQL_TYPE_LONGLONG) ||
      !key_field->eq_def(part.field) || key_field->is_unsigned() != part.field->is_unsigned() ||
      key_field->pack_length() != m_ref->key_length || part.store_length != m_ref->key_length ||
      Utils::Util::normalized_length(key_field) != key_field->pack_length())
    return {};

  size_t outer_key_source{SIZE_MAX};
  for (size_t i = 0; i < outer_fields.size(); ++i) {
    if (outer_fields[i] == key_field) {
      outer_key_source = i;
      break;
    }
  }
  if (outer_key_source == SIZE_MAX) return {};

  for (Field *field : inner_fields) {
    if (field == nullptr || field->table != m_table || Utils::Util::is_off_page(field)) return {};
  }

  std::vector<std::unique_ptr<Imcs::Predicate>> storage_predicates;
  std::vector<Item *> residual_items;
  if (condition != nullptr && condition->is_non_deterministic()) return {};
  SplitLookupCondition(thd(), condition, storage_predicates, residual_items);

  std::pmr::vector<VectorizedExpression> programs(memory);
  std::vector<Field *> residual_fields;
  for (Item *residual : residual_items) {
    programs.emplace_back(memory);
    if (!programs.back().Compile(residual)) return {};
    std::vector<Field *> fields;
    if (!programs.back().FieldList(&fields)) return {};
    for (Field *field : fields) {
      if (field == nullptr || Utils::Util::is_off_page(field) ||
          Utils::Util::normalized_length(field) != field->pack_length())
        return {};
      if (std::find(residual_fields.begin(), residual_fields.end(), field) == residual_fields.end())
        residual_fields.push_back(field);
    }
  }

  std::vector<LookupJoinSource::ResidualField> residual_source_fields;
  residual_source_fields.reserve(residual_fields.size());
  for (Field *field : residual_fields) {
    const size_t width = field->pack_length();
    size_t index{SIZE_MAX};
    bool inner{false};
    for (size_t i = 0; i < inner_fields.size(); ++i) {
      if (inner_fields[i] == field) {
        index = i;
        inner = true;
        break;
      }
    }
    if (index == SIZE_MAX) {
      for (size_t i = 0; i < outer_fields.size(); ++i) {
        if (outer_fields[i] == field) {
          index = i;
          break;
        }
      }
    }
    if (index == SIZE_MAX) return {};
    residual_source_fields.push_back({field, inner, index, width});
  }

  const Rapid_scan_context &scan = *cursor->m_scan_context;
  LookupJoinSource::Snapshot snapshot;
  snapshot.trx = scan.m_trx;
  snapshot.trxid = scan.m_extra_info.m_trxid;
  snapshot.scn = scan.m_extra_info.m_scn;
  snapshot.schema_name = scan.m_schema_name;
  snapshot.table_name = scan.m_table_name;
  snapshot.imcus = cursor->m_scan_imcus;
  snapshot.span = span;
  snapshot.keynr = scan.m_extra_info.m_keynr;

  return std::make_unique<LookupJoinSource>(
      memory, std::move(outer), join_type, output_fields, outer_fields, inner_fields, output_columns, outer_key_source,
      key_field->pack_length(), index->impl(), descriptor, std::move(snapshot), std::move(storage_predicates),
      std::move(programs), std::move(residual_source_fields));
}

int VectorizedLookup::PrefetchWindow(std::pmr::vector<ProbeWindow::Range> &ranges, std::pmr::vector<uchar> &values,
                                     ResMgmt::BoundedMemoryResource &budget) {
  auto &window = *m_window;
  if (window.count < 2 * LookupSource::kKeys || m_table->part_info || !m_handler->m_rpd_table) return 0;

  // Target several claims per worker. A worker per claim makes short
  // probes contend on the ART shared lock and the launch barrier.
  const size_t lanes = std::max<size_t>(2, window.count / (4 * LookupSource::kKeys));
  size_t workers = std::min<size_t>(Parallel::MaxThreads(thd()), lanes);
  if (workers < 2) return 0;

  const auto mode = ResMgmt::work_governor().mode();
  if (mode == ResMgmt::IsolationMode::AUTO || mode == ResMgmt::IsolationMode::STRICT_CPU) return 0;

  auto *table = m_handler->m_rpd_table;
  auto *index = table->get_index(m_ref->key);
  const auto *desc = table->get_art_index_descriptor(m_ref->key);
  if (!desc || !index || !index->initialized() || !index->impl() || index->has_versioned_keys()) return 0;
  if (!Utils::Reserve(ranges, window.count)) return 0;

  ranges.resize(window.count);
  LookupSource source(window, index->impl(), *desc, ranges);
  auto *cursor = m_handler->m_cursor.get();
  const size_t span = table->meta().rows_per_imcu;
  if (!cursor || !span) return 0;

  const auto &projection = cursor->projection_columns();
  const auto &imcus = cursor->m_scan_imcus;
  size_t stride = IndexProbeWindow::MaskBytes(projection.size());
  std::vector<size_t> widths;
  // Off-page payloads require owned varlen storage. Keep the normal
  // cursor path for those, and for predicates with mutable scan state.
  bool gather = cursor->m_scan_context && cursor->m_scan_predicates.empty() && !projection.empty();
  for (uint32_t col : projection) {
    if (col >= m_table->s->fields || Utils::Util::is_off_page(m_table->field[col])) {
      gather = false;
      break;
    }
    widths.push_back(table->meta().fields[col].normalized_length);
    stride += widths.back();
  }

  const size_t claims = source.MaxThreads();
  struct Dependency {
    std::shared_ptr<Parallel::PipelineEvent> ready;
    bool waiting{false};
  };
  std::vector<Dependency> dependencies;
  ResMgmt::BoundedMemoryResource::Reservation scratch;
  const size_t per_worker = LookupGather::ScratchBytes(imcus.size(), stride);
  const size_t fixed = claims * (sizeof(Dependency) + sizeof(Parallel::PipelineEvent) + 128);
  const size_t headroom = 2 * window.positions->capacity() * sizeof(uint32_t);
  // The previous window has drained. Count its reusable allocation once,
  // including when a short initial batch is followed by a larger one.
  size_t available = budget.limit() - budget.used() + values.capacity();

  DBUG_EXECUTE_IF("rapid_lookup_no_gather_budget", { available = 0; });

  const size_t reserved = fixed + headroom;
  const size_t room = available - std::min(available, reserved);
  const size_t min_values = IndexProbeWindow::kRangeRows * stride;
  const size_t affordable = (room - std::min(room, min_values)) / per_worker;
  if (gather && affordable >= 2) {
    workers = std::min(workers, affordable);
    const size_t temporary = fixed + workers * per_worker;
    size_t bytes = std::min(room - workers * per_worker, window.count * min_values);
    DBUG_EXECUTE_IF("rapid_lookup_one_range_budget", { bytes = min_values; });
    // Release before growing: reserve() alone would require both allocations
    // at peak. Keep the existing buffer when it fits the next dispatch.
    if (values.capacity() > room - workers * per_worker || values.capacity() < bytes)
      std::pmr::vector<uchar>(&budget).swap(values);
    if (scratch.try_acquire(&budget, temporary) && Utils::Reserve(values, bytes))
      values.resize(bytes);
    else
      values.clear();
    gather = !values.empty() && Utils::Allocation([&] {
      dependencies.resize(claims);
      for (auto &dep : dependencies) dep.ready = std::make_shared<Parallel::PipelineEvent>();
    });
  } else {
    gather = false;
  }

  std::atomic<size_t> used{0};
  std::atomic<bool> fallback{false};
  std::optional<Parallel::PipelineScheduler> scheduler;
  if (!Utils::Allocation([&] { scheduler.emplace(gather ? claims * 2 : claims); })) return 0;

  const auto result = Parallel::WorkerScheduler::ScheduleParallel(
      thd(), workers, [&](size_t, THD *worker, const std::atomic<bool> &cancelled) -> const char * {
        ResMgmt::BoundedMemoryResource memory(source.LocalStateBytes());
        Parallel::ExecutionContext context{worker, &memory, &cancelled};
        DataChunk chunk(&memory);
        LookupSource::Local local(source);
        std::optional<LookupGather> reader;
        const auto scan = scheduler->Drain(context, [&](size_t task, Parallel::ExecutionContext &ctx) {
          using Result = Parallel::ParallelResultType;
          const size_t slot = gather ? task / 2 : task;
          if (gather && task % 2 == 0) {
            auto &dep = dependencies[slot];
            if (!std::exchange(dep.waiting, true)) return ctx.BlockOn(dep.ready);

            if (fallback.load(std::memory_order_relaxed) || source.retry.load(std::memory_order_relaxed))
              return Result::kFinished;

            if (!reader) reader.emplace(worker, *cursor->m_scan_context);

            if (!reader->Read(slot, ranges, imcus, span, projection, widths, values, used, stride, ctx))
              fallback.store(true, std::memory_order_relaxed);
            return Result::kFinished;
          }
          local.Assign(slot);
          const auto state = local.GetData(ctx, chunk);
          if (state == Result::kBlocked) return state;

          if (gather && ctx.Ok() && !ctx.Cancelled()) dependencies[slot].ready->Signal();

          return Result::kFinished;
        });
        if (scan == Parallel::ParallelResult::kSerialRetry) source.retry.store(true, std::memory_order_relaxed);
        return scan == Parallel::ParallelResult::kError ? "Rapid parallel lookup failed" : nullptr;
      });

  if (result == Parallel::ScheduleResult::kError) return 1;

  if (result == Parallel::ScheduleResult::kRetry || source.retry || index->has_versioned_keys()) return 0;

  if (gather && !fallback && used.load(std::memory_order_relaxed)) {
    window.values = values.data();
    window.stride = stride;
  }

  // Sample adjacent key boundaries to choose the gather window in index_batch().
  size_t adjacent = 0, same = 0;
  row_id_t last = INVALID_ROW_ID;
  for (const auto &range : ranges) {
    if (!range.count) continue;

    if (last != INVALID_ROW_ID) {
      ++adjacent;
      same += last / span == range.ids[0] / span;
    }
    last = range.ids[range.count - 1];
    if (adjacent == LookupSource::kKeys) break;
  }

  window.clustered = same * 2 >= adjacent;
  window.ranges = &ranges;
  if (thd()->opt_trace.is_started()) {
    Opt_trace_object wrapper(&thd()->opt_trace);
    Opt_trace_object trace(&thd()->opt_trace, "rapid_parallel_lookup");
    size_t candidates = 0;
    for (const auto &range : ranges) candidates += range.count;

    const size_t gathered = window.values ? used.load(std::memory_order_relaxed) : 0;
    trace.add("workers", static_cast<ulonglong>(workers))
        .add("clustered", window.clustered)
        .add("parallel_gather", window.values != nullptr)
        .add("gather_candidates", static_cast<ulonglong>(candidates))
        .add("gathered_rows", static_cast<ulonglong>(gathered))
        .add("cursor_rows", static_cast<ulonglong>(candidates - gathered))
        .add("gather_bytes", static_cast<ulonglong>(gather ? values.size() : 0));
  }
  return 0;
}

int VectorizedLookup::ReadWindow(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  auto &window = *m_window;
  auto &positions = *window.positions;
  for (auto &column : chunks) column.clear();

  positions.clear();

  capacity = std::min(capacity, positions.capacity());
  while (rows < capacity && window.next < window.count) {
    if (thd()->killed) {
      thd()->send_kill_message();
      return 1;
    }
    if (!window.positioned) {
      const size_t row = window.physical_row();
      if (window.keys->nullable_fast(row)) {
        ++window.next;
        continue;
      }
      if (!window.ranges) {
        const int error = m_handler->rnd_pos(window.keys->data_fast(row), m_ref->key_length, false);
        if (error) return Error(error);
      } else {
        ++thd()->status_var.ha_read_key_count;
      }
      window.positioned = true;
    }

    size_t found{0};
    bool done{false};
    const int result = m_handler->append_index_range(chunks, capacity - rows, found, done, window);
    if (result && result != HA_ERR_END_OF_FILE && result != HA_ERR_KEY_NOT_FOUND) return Error(result);

    if (positions.size() != rows + found) return Error(HA_ERR_INTERNAL_ERROR);

    if (window.extra_seeks && thd()->opt_trace.is_started()) {
      Opt_trace_object wrapper(&thd()->opt_trace);
      Opt_trace_object trace(&thd()->opt_trace, "rapid_lookup_gather");
      trace.add("extra_seeks", static_cast<ulonglong>(window.extra_seeks)).add("rows", static_cast<ulonglong>(found));
    }
    rows += found;
    if (done || !found) {
      ++window.next;
      window.offset = 0;
      window.positioned = false;
    }
    if (m_examined) *m_examined += found;
  }

  return window.next == window.count ? HA_ERR_END_OF_FILE : 0;
}

int VectorizedLookup::ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  rows = 0;
  if (!capacity) return 0;

  if (!SupportsBatchRead()) return BatchError();

  if (m_done) return HA_ERR_END_OF_FILE;

  if (thd()->killed) {
    thd()->send_kill_message();
    return 1;
  }

  if (m_window) return ReadWindow(chunks, capacity, rows);

  if (m_first) {
    m_first = false;
    const bool impossible = m_ref->impossible_null_ref();
    m_ref->key_err = impossible || construct_lookup(thd(), m_table, m_ref);
    if (thd()->is_error()) return 1;

    if (m_ref->key_err) {
      m_cache_valid = false;
      if (!m_or_null) {
        m_done = true;
        m_table->set_no_row();
        return HA_ERR_END_OF_FILE;
      }

      m_null_phase = true;
      *m_ref->null_ref_key = true;
    }
    // construct_lookup() can itself produce the NULL range for a nullable
    // outer key. Do not search that same range a second time at equality EOF.
    if (m_or_null) m_null_phase = *m_ref->null_ref_key;
    if (m_unique && m_cache_valid && !m_ref->disable_cache && m_key.size() == m_ref->key_length &&
        std::memcmp(m_key.data(), m_ref->key_buff, m_key.size()) == 0) {
      if (chunks.size() != m_cached.size()) return BatchError();

      for (size_t col = 0; col < chunks.size(); ++col) {
        if (chunks[col].valid() && !chunks[col].append_from(m_cached[col], 0)) return BatchError();
      }

      m_done = true;
      rows = 1;
      if (m_examined) ++*m_examined;
      return 0;
    }
    m_cache_valid = false;
    const int error = Start();
    if (error) return Error(error);
  }

  for (;;) {
    const int result = m_handler->rnd_next(chunks, m_unique ? 1 : capacity, rows);
    if (result != 0 && result != HA_ERR_END_OF_FILE && result != HA_ERR_KEY_NOT_FOUND) return Error(result);

    if (rows) {
      if (m_examined) *m_examined += rows;
      if (m_unique) {
        m_done = true;
        if (!SaveCache(chunks)) {
          // The one-key cache is optional. Keep the already-produced row and
          // use direct columnar probes when its allocation is refused.
          m_cache_valid = false;
          m_cache_disabled = true;
          decltype(m_key)(&m_memory).swap(m_key);
          decltype(m_cached)(&m_memory).swap(m_cached);
        }
      }

      return 0;
    }

    if (m_or_null && !m_null_phase) {
      m_null_phase = true;
      *m_ref->null_ref_key = true;
      const int error = Start();
      if (error) return Error(error);

      continue;
    }

    m_done = true;
    m_table->set_no_row();
    return HA_ERR_END_OF_FILE;
  }
}

int VectorizedLookup::Start() { return m_handler->rnd_pos(m_ref->key_buff, m_ref->key_length, m_reverse); }

int VectorizedLookup::Error(int error) {
  m_table->file->print_error(error, MYF(0));
  return 1;
}

bool VectorizedLookup::SaveCache(const std::pmr::vector<ColumnChunk> &chunks) {
  if (m_ref->disable_cache || m_cache_disabled) return true;

  DBUG_EXECUTE_IF("rapid_batch_lookup_cache_bad_alloc", { return false; });

  if (!ShannonBase::Utils::Reserve(m_key, m_ref->key_length)) return false;

  m_key.assign(m_ref->key_buff, m_ref->key_buff + m_ref->key_length);
  if (m_cached.empty()) {
    if (!ShannonBase::Utils::Reserve(m_cached, chunks.size())) return false;

    for (const auto &chunk : chunks) {
      m_cached.emplace_back(chunk.valid() ? chunk.source_field() : nullptr, 1, &m_memory);
      if (m_cached.back().failed()) return false;
    }
  }

  if (m_cached.size() != chunks.size()) return false;

  for (size_t col = 0; col < chunks.size(); ++col) {
    m_cached[col].clear();
    if (chunks[col].valid() && !m_cached[col].append_from(chunks[col], 0)) return false;
  }

  m_cache_valid = true;
  return true;
}
}  // namespace detail

unique_ptr_destroy_only<RowIterator> CreateVectorizedLookup(THD *thd, unique_ptr_destroy_only<RowIterator> native,
                                                            AccessPath *path, ha_rows *examined) {
  TABLE *table{nullptr};
  Index_lookup *ref{nullptr};
  bool reverse{false};
  if (path->type == AccessPath::REF) {
    table = path->ref().table;
    ref = path->ref().ref;
    reverse = path->ref().reverse;
  } else if (path->type == AccessPath::EQ_REF) {
    table = path->eq_ref().table;
    ref = path->eq_ref().ref;
  } else {
    table = path->ref_or_null().table;
    ref = path->ref_or_null().ref;
  }

  if (!HasDirectLookupCursor(table)) return native;

  return NewIterator<detail::VectorizedLookup>(thd, thd->mem_root, std::move(native), table, ref, reverse,
                                               path->type == AccessPath::EQ_REF, path->type == AccessPath::REF_OR_NULL,
                                               examined);
}
}  // namespace Executor
}  // namespace ShannonBase
