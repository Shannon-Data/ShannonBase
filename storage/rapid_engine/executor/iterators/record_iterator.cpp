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
#include <shared_mutex>
#include <utility>

#include "scope_guard.h"
#include "sql/debug_sync.h"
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
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
namespace detail {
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
    } else if (Utils::Decimal::WidthForField(field) == 0 &&
               Utils::Util::normalized_length(field) != field->pack_length())
      return false;
  }

  return true;
}

namespace detail {
// Partition_helper owns pruning, per-partition cursors and ordered merges, so its
// native row interface must keep driving that state.
bool HasDirectLookupCursor(const TABLE *table) { return table != nullptr && table->part_info == nullptr; }
}  // namespace detail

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

  if (!detail::HasDirectLookupCursor(table) || !CanBatchRecords(table)) return false;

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
      std::min<size_t>(Optimizer::Utils::hash_join_memory_budget(thd), 2 * SHANNON_MB),
      RapidCostConstants::kHashBuildPerRow, RapidCostConstants::kVectorDecompCostPerCell,
      RapidCostConstants::kHashLookupPerRow, RapidCostConstants::kArtRangeSetupCost,
      RapidCostConstants::kHashBuildCopyPerByte);
  // A selected batch NLJ already priced transport, so do not re-price per probe.
  return costed_batch_consumer ? work.valid : work.choose_batches();
}

namespace detail {
int BatchTransportError() {
  my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid record transport could not preserve its batch input");
  return 1;
}
}  // namespace detail

bool VectorizedRecordIterator::Init() {
  if (!m_reservation) return detail::BatchTransportError();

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

    if (!ShannonBase::Utils::Reserve(m_encodings, column_count)) return detail::BatchTransportError();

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

    if (!ShannonBase::Utils::Reserve(m_decode_storage, decode_width)) return detail::BatchTransportError();

    if (m_decode_storage.size() < decode_width) m_decode_storage.resize(decode_width);

    if (!PrepareBudgetedString(&m_resume, &m_resume_storage, pack_rows::ComputeRowSizeUpperBound(m_tables)))
      return detail::BatchTransportError();

    m_batch_capacity = SelectBatchRows(row_bytes, m_memory.limit() - m_memory.used(), 2);
    if (m_batch_capacity == 0 || !ShannonBase::Utils::Reserve(m_batch_nulls, m_batch_capacity))
      return detail::BatchTransportError();

    m_setup_done = true;
  }

  DBUG_EXECUTE_IF("rapid_nlj_aux_bad_alloc", { return detail::BatchTransportError(); });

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
    } else if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(field) != 0) {
      uchar slot[16];
      if (!Utils::Decimal::EncodeFieldImageToSlot(field, field->field_ptr(), field->pack_length(), slot) ||
          !chunk.add(slot, Utils::Decimal::WidthForField(field), false))
        return true;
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
      auto *dict = encoding->dictionary.get();
      const auto decoded = DecodeDictionaryValue(*dict, id, m_decode_storage, field->pack_length());
      if (!decoded.data()) return true;

      Utils::ColumnMapGuard write_guard(field->table, Utils::ColumnMapGuard::TYPE::WRITE);
      if (field->store(decoded.data(), decoded.size(), field->charset()) != TYPE_OK) return true;
    } else if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(field) != 0) {
      if (!Utils::Decimal::StoreSlotToField(field, chunk.data_fast(row), chunk.width())) return true;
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
    if (RestoreRow(m_tail, m_tail_start, m_tail_nulls[m_tail_start])) return detail::BatchTransportError();

    ++m_tail_start;
    --m_tail_count;
    m_replayed_row = true;
    return 0;
  }

  if (m_batch_source) {
    if (m_scalar_chunks.empty()) {
      size_t count{0};
      for (const auto &entry : m_tables.tables()) count += entry.table->s->fields;

      if (!ShannonBase::Utils::Reserve(m_scalar_chunks, count)) return detail::BatchTransportError();

      // The transport grant can be as small as half a join buffer. Size
      // prefetch after paying for the chunk descriptors and batch NULL flags.
      const size_t available = m_memory.limit() - m_memory.used();
      const size_t headers = m_encodings.size() * sizeof(bit_array_t);
      size_t row_bytes = sizeof(uint64_t);
      for (const auto &encoding : m_encodings) row_bytes += Utils::Util::normalized_length(encoding.field) + 1;
      if (available <= headers) return detail::BatchTransportError();

      m_batch_capacity = std::min(m_batch_capacity, (available - headers) / row_bytes);
      if (!m_batch_capacity || !ShannonBase::Utils::Reserve(m_row_nulls, m_batch_capacity))
        return detail::BatchTransportError();

      for (const auto &entry : m_tables.tables()) {
        for (uint i = 0; i < entry.table->s->fields; ++i) {
          Field *field = bitmap_is_set(entry.table->read_set, i) ? entry.table->field[i] : nullptr;
          m_scalar_chunks.emplace_back(field, m_batch_capacity, &m_memory);
          if (m_scalar_chunks.back().failed()) return detail::BatchTransportError();
        }
      }
    }

    if (m_scalar_pos < m_scalar_count) {
      const size_t row = m_scalar_pos++;
      if (RestoreRow(m_scalar_chunks, row, m_row_nulls[row])) return detail::BatchTransportError();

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

    if (rows > m_batch_capacity || m_batch_nulls.size() < rows) return detail::BatchTransportError();

    m_row_nulls.assign(m_batch_nulls.begin(), m_batch_nulls.begin() + rows);
    m_scalar_pos = 1;
    m_scalar_count = rows;
    m_scalar_eof = (result == HA_ERR_END_OF_FILE);
    if (RestoreRow(m_scalar_chunks, 0, m_row_nulls[0])) return detail::BatchTransportError();

    m_replayed_row = true;
    return 0;
  }

  if (RestoreResume()) return detail::BatchTransportError();

  return ReadLive();
}

int VectorizedRecordIterator::ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  rows = 0;
  if (!SupportsBatchRead()) return detail::BatchTransportError();

  if (!capacity) return 0;

  capacity = std::min(capacity, m_batch_capacity);
  m_batch_nulls.clear();
  if (m_tail_count) {
    while (rows < capacity && m_tail_count) {
      if (AppendTail(chunks, m_tail_start)) return detail::BatchTransportError();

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
        return detail::BatchTransportError();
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
      if (!thd()->is_error() && !thd()->killed) return detail::BatchTransportError();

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

  if (RestoreResume()) return detail::BatchTransportError();

  while (rows < capacity) {
    const int result = ReadLive();
    if (result != 0) {
      if (result == -1 && rows != 0) {
        ++m_stats.batches;
        m_replayed_row = true;
      }

      return result == -1 ? HA_ERR_END_OF_FILE : result;
    }

    if (AppendRow(chunks)) return detail::BatchTransportError();

    m_batch_nulls.push_back(NullTables());
    ++rows;
  }

  if (SaveResume()) return detail::BatchTransportError();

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

  if (total > m_batch_nulls.size()) return detail::BatchTransportError();

  std::pmr::vector<uint64_t> flags(&m_memory);
  if (!ShannonBase::Utils::Reserve(flags, total - from + m_tail_count)) return detail::BatchTransportError();

  flags.insert(flags.end(), m_batch_nulls.begin() + from, m_batch_nulls.begin() + total);
  flags.insert(flags.end(), m_tail_nulls.begin() + m_tail_start, m_tail_nulls.begin() + m_tail_start + m_tail_count);
  if (PushbackBatchTailShared(chunks, from, total, &m_tail, &m_tail_start, &m_tail_count, &m_stats.bytes_copied,
                              &m_memory))
    return detail::BatchTransportError();

  m_tail_nulls = std::move(flags);
  m_cardinality.Invalidate();

  return false;
}

namespace detail {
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
  return m_handler && detail::HasDirectLookupCursor(m_table) && !m_table->file->pushed_cond &&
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
  return detail::BatchTransportError();  // The owning record adapter handles lookahead.
}

Field *ParallelLookupKey(const TABLE *table, const Index_lookup *ref) {
  if (ref == nullptr || table == nullptr || ref->key < 0 || ref->key >= static_cast<int>(table->s->keys) ||
      ref->key_parts != 1 || !ref->items || !ref->items[0] || (ref->cond_guards && ref->cond_guards[0]))
    return nullptr;

  Item *item = ref->items[0]->real_item();
  if (item->type() != Item::FIELD_ITEM) return nullptr;

  Field *field = down_cast<Item_field *>(item)->field;
  const auto &part = table->key_info[ref->key].key_part[0];
  if (!field || !field->table || field->is_nullable() || field->table->is_nullable() || part.null_bit ||
      (field->type() != MYSQL_TYPE_LONG && field->type() != MYSQL_TYPE_LONGLONG) || !field->eq_def(part.field) ||
      field->is_unsigned() != part.field->is_unsigned() || field->pack_length() != ref->key_length ||
      part.store_length != ref->key_length)
    return nullptr;

  return field;
}

Field *VectorizedLookup::ParallelProbeField() const {
  if (m_or_null || m_reverse) return nullptr;
  Field *field = ParallelLookupKey(m_table, m_ref);
  return field && SupportsBatchRead() ? field : nullptr;
}

// Parallel probes bind one fixed-width integer. A composite index can
// still have trailing parts, in which case the probe names a prefix.
static size_t LookupRowIds(Imcs::Index::ART *index, const Imcs::ArtIndexDescriptor &descriptor,
                           Imcs::Index::Art_Iterator &cursor, const Imcs::Index::RapidKeyCodec::KeyBuffer &key,
                           row_id_t *out, size_t capacity) {
  if (descriptor.parts.size() == 1) return index->ART_search_rowids(key.data(), key.size(), out, capacity);
  return cursor.init_scan_rowids(key.data(), key.size(), true, key.data(), key.size(), true, out, capacity, false);
}

Parallel::ParallelResultType LookupSource::Local::GetData(Parallel::ExecutionContext &ctx, DataChunk &chunk) {
  using Result = Parallel::ParallelResultType;
  using Codec = Imcs::Index::RapidKeyCodec;
  const auto &window = m_source.m_window;
  const size_t begin = m_begin ? *m_begin : m_source.m_next.fetch_add(LookupSource::kKeys, std::memory_order_relaxed);
  if (begin >= window.count || m_source.retry.load(std::memory_order_relaxed)) return Result::kFinished;

  const size_t end = std::min(window.count, begin + LookupSource::kKeys);
  const uint width = window.keys->width();
  chunk.Reset();

  // ParallelProbeField admits only fixed-width 4/8 byte integers. Keep
  // encoded keys alive across a single shared lock for this entire claim.
  constexpr size_t max_length = 2 + 2 * sizeof(uint64_t);
  std::array<std::array<uchar, max_length>, LookupSource::kKeys> keys;
  std::array<Imcs::Index::ART::RowidProbe, LookupSource::kKeys> probes{};
  const bool exact = m_source.m_descriptor.parts.size() == 1;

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

    if (exact) {
      if (m_key.size() > max_length) {
        ctx.RequestSerialRetry();
        return Result::kFinished;
      }
      auto &key = keys[i - begin];
      std::memcpy(key.data(), m_key.data(), m_key.size());
      probes[i - begin] = {key.data(), static_cast<int>(m_key.size()), range.ids.data(), range.ids.size(), 0};
    } else {
      range.count =
          LookupRowIds(m_source.m_index, m_source.m_descriptor, m_cursor, m_key, range.ids.data(), range.ids.size());
    }
  }

  if (exact) m_source.m_index->ART_search_batch(std::span(probes).first(end - begin));
  for (size_t i = begin; i < end; ++i) {
    auto &range = m_source.m_ranges[i];
    if (exact) range.count = probes[i - begin].count;
    if (range.count == range.ids.size()) {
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

// Keep common fixed-width gathers inline. The source can end exactly at
// the page boundary, so even odd widths must not read a padding byte.
static inline void CopyLookupCell(uchar *out, const uchar *cell, size_t width) {
  switch (width) {
    case 3:
      std::memcpy(out, cell, 3);
      break;
    case 4:
      std::memcpy(out, cell, 4);
      break;
    case 7:
      std::memcpy(out, cell, 7);
      break;
    case 8:
      std::memcpy(out, cell, 8);
      break;
    default:
      std::memcpy(out, cell, width);
  }
}

struct AcceptAllRows {
  bool operator()(size_t, const std::vector<const uchar *> &) const { return true; }
};

// For an unfiltered, fully visible IMCU, resolve each column once and
// gather directly into the original ART slots. Fall back before writing
// anything if the normal scan needs to decode or resolve versions.
bool LookupBatch::GatherVisibleRows(Imcs::Imcu &imcu, Rapid_scan_context &scan, const Candidate *rows, size_t count,
                                    const std::vector<uint32_t> &projection, const std::vector<size_t> &widths,
                                    uchar *values, size_t stride) {
  if (count > SHANNON_BATCH_NUM || scan.limit || projection.size() != widths.size()) return false;
  if (scan.m_thd) {
    DEBUG_SYNC(scan.m_thd, "rapid_before_gather_chunk");
  }
  std::shared_lock lock(imcu.mutation_mutex());
  if (!imcu.scan_visibility_state(scan.m_trx).fully_visible) return false;
  const size_t size = imcu.get_row_count();
  for (size_t i = 0; i < count; ++i)
    if (rows[i].offset >= size) return false;

  auto &bases = scan.row_buffer;
  auto &masks = scan.proj_null_masks;
  bases.resize(widths.size());
  masks.resize(widths.size());
  for (size_t col = 0; col < widths.size(); ++col) {
    auto *cu = imcu.get_cu(projection[col]);
    if (!cu || cu->is_bitpacked() || cu->is_compressed() || cu->get_normalized_length() != widths[col]) return false;
    bases[col] = cu->get_data_address(0);
    if (!bases[col]) return false;
    masks[col] = imcu.null_mask_for(projection[col]);
  }

  const size_t mask_bytes = IndexProbeWindow::MaskBytes(widths.size());
  for (size_t i = 0; i < count; ++i) {
    auto *mask = values + rows[i].slot * stride;
    mask[0] = 1;
    if (mask_bytes > 1) std::memset(mask + 1, 0, mask_bytes - 1);
  }
  size_t offset = mask_bytes;
  for (size_t col = 0; col < widths.size(); ++col) {
    const auto *base = bases[col];
    const auto *nulls = masks[col] ? masks[col]->data : nullptr;
    const size_t width = widths[col];
    // Dispatch once per projected column so fixed-size copies inline even
    // for odd packed widths. Never read past the last cell of the page.
    const auto gather = [&]<size_t Width>() {
      const size_t bytes = Width ? Width : width;
      for (size_t i = 0; i < count; ++i) {
        const auto [row, slot] = rows[i];
        uchar *dst = values + slot * stride;
        if (nulls && Utils::Util::bit_array_get_fast(nulls, row))
          dst[(col + 1) / 8] |= 1u << ((col + 1) % 8);
        else
          std::memcpy(dst + offset, base + row * bytes, bytes);
      }
    };
    switch (width) {
      case 1:
        gather.operator()<1>();
        break;
      case 2:
        gather.operator()<2>();
        break;
      case 3:
        gather.operator()<3>();
        break;
      case 4:
        gather.operator()<4>();
        break;
      case 5:
        gather.operator()<5>();
        break;
      case 6:
        gather.operator()<6>();
        break;
      case 7:
        gather.operator()<7>();
        break;
      case 8:
        gather.operator()<8>();
        break;
      default:
        gather.operator()<0>();
        break;
    }
    offset += width;
  }
  scan.rows_returned += count;
  RAPID_COUNT(query_visibility_base_image_rows_total, count);
  return true;
}

// Visit the same IDs twice in logical order. The prefix sums start as
// write cursors and become exclusive ends after the stable scatter.
template <class Visit, class Accept>
bool LookupBatch::Read(Parallel::ExecutionContext &context, const std::vector<std::shared_ptr<Imcs::Imcu>> &imcus,
                       size_t span, const std::vector<std::unique_ptr<Imcs::Predicate>> &predicates,
                       const std::vector<uint32_t> &projection, const std::vector<size_t> &widths, uchar *values,
                       size_t stride, size_t count, Visit visit, Accept accept) {
  if (!span || count > UINT32_MAX) return false;
  m_ends.assign(imcus.size() + 1, 0);
  bool valid = true;
  visit([&](row_id_t id) {
    const size_t imcu = id / span;
    if (imcu >= imcus.size() || !imcus[imcu])
      valid = false;
    else
      ++m_ends[imcu + 1];
  });
  if (!valid) return false;
  for (size_t i = 1; i < m_ends.size(); ++i) m_ends[i] += m_ends[i - 1];
  if (m_ends.back() != count) return false;

  m_candidates.resize(count);
  uint32_t slot = 0;
  visit([&](row_id_t id) {
    const size_t imcu = id / span;
    m_candidates[m_ends[imcu]++] = {static_cast<uint32_t>(id - imcu * span), slot++};
  });

  const size_t mask_bytes = IndexProbeWindow::MaskBytes(widths.size());
  size_t begin = 0;
  for (size_t i = 0; i < imcus.size(); ++i) {
    const size_t end = m_ends[i];
    if (begin == end) continue;
    if (context.Cancelled()) return false;

    if constexpr (std::is_same_v<Accept, AcceptAllRows>) {
      if (predicates.empty() && GatherVisibleRows(*imcus[i], scan, m_candidates.data() + begin, end - begin, projection,
                                                  widths, values, stride)) {
        begin = end;
        continue;
      }
    }

    const row_id_t imcu_start = imcus[i]->get_start_row();
    m_offsets.clear();
    for (size_t j = begin; j < end; ++j) {
      // Only the visibility/predicate path can leave a slot unwritten.
      values[m_candidates[j].slot * stride] = 0;
      m_offsets.push_back(m_candidates[j].offset);
    }
    size_t next = begin;
    auto collect = [&](row_id_t id, const std::vector<const uchar *> &cells) {
      // scan_rows_vectorized passes the global row id; subtracting this IMCU's
      // start row avoids an integer division per gathered row.
      const size_t offset = static_cast<size_t>(id - imcu_start);
      while (next < end && m_candidates[next].offset != offset) ++next;
      if (next == end) {
        valid = false;
        return;
      }
      const size_t target = m_candidates[next++].slot;
      if (!accept(target, cells)) return;

      // Copy under the IMCU read lock. No version-image pointer escapes.
      uchar *mask = values + target * stride;
      if (mask_bytes == 1) {
        mask[0] = 1;
      } else {
        std::memset(mask, 0, mask_bytes);
        mask[0] = 1;
      }
      uchar *out = mask + mask_bytes;
      for (size_t col = 0; col < widths.size(); ++col) {
        if (col < cells.size() && cells[col])
          CopyLookupCell(out, cells[col], widths[col]);
        else
          mask[(col + 1) / 8] |= 1u << ((col + 1) % 8);
        out += widths[col];
      }
    };
    imcus[i]->scan_rows_vectorized(&scan, m_offsets, predicates, projection, collect);
    if (!valid) return false;
    begin = end;
  }
  return true;
}

LookupGather::LookupGather(THD *worker, const Rapid_scan_context &snapshot) {
  m_batch.scan.m_thd = worker;
  m_batch.scan.m_trx = snapshot.m_trx;
  m_batch.scan.m_extra_info.m_trxid = snapshot.m_extra_info.m_trxid;
  m_batch.scan.m_extra_info.m_scn = snapshot.m_extra_info.m_scn;
  m_batch.scan.m_schema_name = snapshot.m_schema_name;
  m_batch.scan.m_table_name = snapshot.m_table_name;
  m_batch.scan.limit = m_batch.scan.rows_returned = 0;
}

bool LookupGather::ReadRange(size_t first, size_t end, Ranges &ranges, const Imcus &imcus, size_t span,
                             const std::vector<uint32_t> &projection, const std::vector<size_t> &widths,
                             std::pmr::vector<uchar> &values, std::atomic<size_t> &used, size_t stride,
                             Parallel::ExecutionContext &ctx) {
  end = std::min(end, ranges.size());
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

  // Coalesce adjacent ART claims up to the scratch limit. Split only
  // between keys so a range always has one contiguous value_offset.
  while (first < end) {
    size_t limit = first, rows = 0;
    while (limit < end && rows + ranges[limit].count <= kMaxCandidates) {
      auto &range = ranges[limit++];
      range.value_offset = (base + rows) * stride;
      rows += range.count;
    }
    auto visit = [&](auto emit) {
      for (size_t i = first; i < limit; ++i) {
        const auto &range = ranges[i];
        for (size_t j = 0; j < range.count; ++j) emit(range.ids[j]);
      }
    };
    if (!m_batch.Read(ctx, imcus, span, m_empty, projection, widths, values.data() + base * stride, stride, rows, visit,
                      AcceptAllRows{}))
      return false;
    base += rows;
    first = limit;
  }
  return true;
}

size_t LookupGather::ScratchBytes(size_t imcus, size_t stride) {
  return kMaxCandidates * (sizeof(LookupBatch::Candidate) + sizeof(uint32_t)) + (imcus + 1) * sizeof(size_t) +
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
      m_counts(memory),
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
  size_t value_offset = IndexProbeWindow::MaskBytes(m_inner_fields.size());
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

bool LookupJoinSource::EnablePartialCount(size_t group_column, size_t count_column) {
  if (m_type != JoinType::OUTER || m_count_field != SIZE_MAX || group_column >= m_output_columns.size() ||
      count_column >= m_output_columns.size() || m_output_columns[group_column].inner ||
      !m_output_columns[count_column].inner)
    return false;

  // Reuse the group column's fixed INT layout for the private partial.
  // Only the original fields participate in representative row storage.
  Field *layout = m_output_fields[group_column];
  if (layout->type() != MYSQL_TYPE_LONG || !Utils::Reserve(m_output_fields, m_output_fields.size() + 1)) return false;
  m_output_fields.push_back(layout);
  m_count_field = m_output_columns[count_column].source;
  return true;
}

// Count the filtered inner side once for a dense outer primary-key scan.
// Keep just the first matching RowID for representative field restoration.
// The ordinary window handles sparse keys, correlated predicates and grants
// too small for this optional directory.
bool LookupJoinSource::PrepareCountScan(THD *thd, size_t group_column, double estimated_groups) {
  if (m_count_field == SIZE_MAX || !m_residual_programs.empty() || m_key_width != sizeof(uint32_t) ||
      m_output_columns[group_column].source != m_outer_key_source || !m_outer->ProducesUniqueRows())
    return false;

  const Field *key = m_outer_fields[m_outer_key_source];
  const TABLE *table = key->table;
  const uint pk = table->s->primary_key;
  if (pk >= table->s->keys || table->key_info[pk].user_defined_key_parts != 1 ||
      table->key_info[pk].key_part[0].field != key)
    return false;

  const uint64_t last = m_outer->MaxOrdinal();
  if (last >= UINT32_MAX || estimated_groups < (last + 1) / 2.0) return false;
  const size_t domain = last + 2;  // Include both zero- and one-based IDs.
  uint64_t rows = 0;
  for (const auto &imcu : m_snapshot.imcus) {
    if (!imcu) return false;
    rows += imcu->get_row_count();
  }
  if (rows < domain || rows > UINT32_MAX || rows > domain * IndexProbeWindow::kRangeRows) return false;

  std::pmr::vector<CountEntry> counts(m_counts.get_allocator());
  if (!Utils::Reserve(counts, domain)) return false;
  counts.resize(domain);
  Rapid_scan_context scan;
  scan.m_thd = thd;
  scan.m_trx = m_snapshot.trx;
  scan.m_extra_info.m_trxid = m_snapshot.trxid;
  scan.m_extra_info.m_scn = m_snapshot.scn;
  scan.m_extra_info.m_keynr = m_snapshot.keynr;
  scan.m_schema_name = m_snapshot.schema_name;
  scan.m_table_name = m_snapshot.table_name;
  scan.limit = scan.rows_returned = 0;
  const std::vector<uint32_t> projection{m_snapshot.key_column, m_projection[m_count_field]};
  bool supported = true;
  for (const auto &imcu : m_snapshot.imcus) {
    const size_t size = imcu->get_row_count();
    for (size_t offset = 0; offset < size; offset += Parallel::ParallelScanState::kClaimRows) {
      if (thd->killed) return false;
      imcu->scan(&scan, offset, Parallel::ParallelScanState::kClaimRows, m_storage_predicates, projection,
                 [&](row_id_t id, const std::vector<const uchar *> &cells) {
                   if (!cells[0]) return;
                   uint32_t index;
                   std::memcpy(&index, cells[0], sizeof(index));
                   if (index >= domain || id >= UINT32_MAX) {
                     supported = false;
                     return;
                   }
                   auto &entry = counts[index];
                   if (entry.first == UINT32_MAX) entry.first = static_cast<uint32_t>(id);
                   entry.count += cells[1] != nullptr;
                 });
      if (!supported || thd->is_error()) return false;
    }
  }
  m_counts.swap(counts);
  m_outer_key_unique = true;
  return true;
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
  m_batch.scan.m_thd = context.worker;
  m_batch.scan.m_trx = source->m_snapshot.trx;
  m_batch.scan.m_extra_info.m_trxid = source->m_snapshot.trxid;
  m_batch.scan.m_extra_info.m_scn = source->m_snapshot.scn;
  m_batch.scan.m_extra_info.m_keynr = source->m_snapshot.keynr;
  m_batch.scan.m_schema_name = source->m_snapshot.schema_name;
  m_batch.scan.m_table_name = source->m_snapshot.table_name;
  m_batch.scan.limit = 0;
  m_batch.scan.rows_returned = 0;
  m_ids.resize(LookupJoinSource::kOrdinalStride);
  m_key.reserve(source->m_descriptor != nullptr ? source->m_descriptor->max_art_key_length : 0);
  m_slot_rowids.reserve(LookupJoinSource::kMaxCandidates);
  if (!source->m_residual_programs.empty()) m_slot_window_row.reserve(LookupJoinSource::kMaxCandidates);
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

      if (m_source->m_count_field != SIZE_MAX) {
        // A window never splits one outer row. Preserve the first visible
        // match even when its COUNT argument is NULL. Only an empty match
        // set needs the null-complemented representative.
        const size_t bit = m_source->m_count_field + 1;
        size_t first = SIZE_MAX;
        uint32_t count = 0;
        for (size_t slot = row.begin_slot; slot < row.begin_slot + row.slot_count; ++slot) {
          if (!Present(slot)) continue;
          if (first == SIZE_MAX) first = slot;
          const uchar *stored = m_values.data() + slot * m_source->m_value_stride;
          count += (stored[bit / 8] & (1u << (bit % 8))) == 0;
        }
        if (!m_source->m_counts.empty()) {
          if (row.slot_count && first == SIZE_MAX) {
            context.RequestSerialRetry();
            return Result::kFinished;
          }
          count = row.partial_count;
        }
        const bool ok = first == SIZE_MAX
                            ? AppendComplement(chunk, row)
                            : AppendStoredMatch(chunk, row, first, row.base_ordinal + (first - row.begin_slot));
        if (!ok || !chunk.columns.back().add(reinterpret_cast<const uchar *>(&count), sizeof(count), false)) {
          context.Fail();
          return Result::kFinished;
        }
        row_done();
        continue;
      }

      if (type == JoinType::SEMI) {
        size_t slot = m_emit_slot;
        while (slot < row.slot_count && !Present(row.begin_slot + slot)) ++slot;
        if (slot >= row.slot_count) {
          row_done();
          continue;
        }

        if (!AppendStoredMatch(chunk, row, row.begin_slot + slot, row.base_ordinal + slot)) {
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
        if (!AppendStoredMatch(chunk, row, row.begin_slot + slot, row.base_ordinal + slot)) {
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

  m_ids_count = LookupRowIds(m_source->m_art, *m_source->m_descriptor, m_cursor, m_key, m_ids.data(), m_ids.size());
  if (m_ids_count == LookupJoinSource::kOrdinalStride) {
    context.RequestSerialRetry();
    return false;
  }
  return true;
}

bool LookupJoinSource::LocalState::BuildWindow(Parallel::ExecutionContext &context) {
  m_window_rows.clear();
  m_slot_rowids.clear();
  m_slot_window_row.clear();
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
    WindowRow window_row;
    if (!m_source->m_counts.empty()) {
      const auto &keys = m_outer_chunk.columns[m_source->m_outer_key_source];
      if (!keys.valid() || row >= keys.size() || keys.width() != sizeof(uint32_t)) {
        context.RequestSerialRetry();
        return false;
      }
      m_ids_count = 0;
      if (!keys.nullable_fast(row)) {
        uint32_t index;
        std::memcpy(&index, keys.data_fast(row), sizeof(index));
        if (index < m_source->m_counts.size()) {
          const auto &entry = m_source->m_counts[index];
          window_row.partial_count = entry.count;
          if (entry.first != UINT32_MAX) m_ids[m_ids_count++] = entry.first;
        }
      }
    } else if (!LoadIds(context)) {
      return false;
    }
    if (slots + m_ids_count > LookupJoinSource::kMaxCandidates && !m_window_rows.empty()) break;

    window_row.outer_phys = row;
    window_row.base_ordinal = base;
    window_row.begin_slot = slots;
    window_row.slot_count = m_ids_count;
    m_window_rows.push_back(window_row);
    m_slot_rowids.insert(m_slot_rowids.end(), m_ids.begin(), m_ids.begin() + m_ids_count);
    if (!m_residuals.empty()) m_slot_window_row.insert(m_slot_window_row.end(), m_ids_count, m_window_rows.size() - 1);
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
    m_residual_retry = false;
    auto visit = [&](auto emit) {
      for (row_id_t id : m_slot_rowids) emit(id);
    };

    // A semi or anti join needs only the first passing candidate. IMCU
    // visits can arrive out of order, so still test earlier logical slots.
    const bool existence = m_source->m_type == JoinType::SEMI || m_source->m_type == JoinType::ANTI;
    size_t matched = SIZE_MAX;
    auto accept = [&](size_t slot, const std::vector<const uchar *> &cells) {
      const size_t index = m_slot_window_row[slot];
      if (existence && matched < slot && m_slot_window_row[matched] == index) return false;
      if (m_residual_retry || !ResidualPass(cells, m_window_rows[index].outer_phys)) return false;
      matched = slot;
      return true;
    };
    const bool read =
        m_residuals.empty()
            ? m_batch.Read(context, m_source->m_snapshot.imcus, span, m_predicates, m_source->m_projection,
                           m_source->m_inner_widths, m_values.data(), stride, slots, visit, AcceptAllRows{})
            : m_batch.Read(context, m_source->m_snapshot.imcus, span, m_predicates, m_source->m_projection,
                           m_source->m_inner_widths, m_values.data(), stride, slots, visit, accept);
    if (!read || m_residual_retry) {
      if (!context.Cancelled()) context.RequestSerialRetry();
      return false;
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
  size_t bytes = m_outer->LocalStateBytes() + 64 * SHANNON_KB;
  const auto chunk_bytes = [](const std::pmr::vector<Field *> &fields) {
    size_t total{0};
    for (const Field *field : fields) {
      total += sizeof(ColumnChunk) + kBatchRows * (Utils::Util::normalized_length(field) + 1) + SHANNON_KB;
    }
    return total;
  };

  bytes += chunk_bytes(m_outer_fields) + chunk_bytes(m_output_fields);
  size_t projected{0};
  for (const Field *field : m_inner_fields) projected += Utils::Util::normalized_length(field);

  bytes += SHANNON_BATCH_NUM * (sizeof(const uchar *) * (m_projection.size() + 8) + 2 * projected) + SHANNON_KB;
  bytes += kOrdinalStride * sizeof(row_id_t);
  bytes += m_descriptor != nullptr ? m_descriptor->max_art_key_length : 0;

  for (const auto &field : m_residual_fields) bytes += sizeof(ColumnChunk) + field.width + 64;

  for (const auto &program : m_residual_programs) bytes += program.row_bytes() + 256;
  bytes += kMaxCandidates * (m_value_stride + sizeof(row_id_t) + 16) + SHANNON_KB * 64;
  if (!m_residual_programs.empty()) bytes += kMaxCandidates * sizeof(size_t);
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

// Parallel nested-loop lookup. Workers own private ART cursors and scan the
// coordinator's pinned IMCU snapshot; the probe row is never materialized into
// a shared TABLE record buffer.
bool VectorizedLookup::LookupPredicateLeavesSafe(const Imcs::Predicate *predicate) {
  if (predicate == nullptr) return false;
  if (predicate->is_compound()) {
    const auto *compound = static_cast<const Imcs::Compound_Predicate *>(predicate);
    if (compound->children.empty()) return false;

    for (const auto &child : compound->children) {
      if (!LookupPredicateLeavesSafe(child.get())) return false;
    }
    return true;
  }
  return Optimizer::Utils::is_storage_index_predicate_safe(predicate);
}

bool VectorizedLookup::ConvertLookupCondition(THD *thd, Item *item, std::unique_ptr<Imcs::Predicate> *out) {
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

void VectorizedLookup::SplitLookupCondition(THD *thd, Item *item,
                                            std::vector<std::unique_ptr<Imcs::Predicate>> &storage,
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
  snapshot.key_column = part.field->field_index();

  return std::make_unique<LookupJoinSource>(
      memory, std::move(outer), join_type, output_fields, outer_fields, inner_fields, output_columns, outer_key_source,
      key_field->pack_length(), index->impl(), descriptor, std::move(snapshot), std::move(storage_predicates),
      std::move(programs), std::move(residual_source_fields));
}

int VectorizedLookup::PrefetchWindow(std::pmr::vector<ProbeWindow::Range> &ranges, std::pmr::vector<row_id_t> &ids,
                                     size_t range_rows, std::pmr::vector<uchar> &values,
                                     ResMgmt::BoundedMemoryResource &budget) {
  auto &window = *m_window;
  const auto decline = [&](const char *reason) {
    if (!m_traced_window_fallback && thd()->opt_trace.is_started()) {
      Opt_trace_object wrapper(&thd()->opt_trace);
      Opt_trace_object trace(&thd()->opt_trace, "rapid_lookup_fallback");
      trace.add_utf8("table", m_table->alias).add_alnum("reason", reason).add("keys", window.count);
      m_traced_window_fallback = true;
    }
    return 0;
  };
  if (window.count < 2 * LookupSource::kKeys) return decline("short_window");
  if (m_table->part_info || !m_handler->m_rpd_table) return decline("table_metadata");

  // Target several claims per worker. A worker per claim makes short
  // probes contend on the ART shared lock and the launch barrier.
  const size_t lanes = std::max<size_t>(2, window.count / (4 * LookupSource::kKeys));
  size_t workers = std::min<size_t>(Parallel::MaxThreads(thd()), lanes);
  if (workers < 2) return decline("worker_limit");

  const auto mode = ResMgmt::work_governor().mode();
  if (!Parallel::WorkersAllowed(mode)) return decline("isolation");

  auto *table = m_handler->m_rpd_table;
  auto *index = table->get_index(m_ref->key);
  const auto *desc = table->get_art_index_descriptor(m_ref->key);
  if (!desc || !index || !index->initialized() || !index->impl() || index->has_versioned_keys())
    return decline("index_metadata");
  if (!Utils::Reserve(ranges, window.count)) return decline("range_budget");

  if (!Utils::Reserve(ids, window.count * range_rows)) return decline("rowid_budget");

  ids.resize(window.count * range_rows);
  ranges.resize(window.count);
  for (size_t i = 0; i < window.count; ++i) ranges[i].ids = {ids.data() + i * range_rows, range_rows};

  LookupSource source(window, index->impl(), *desc, ranges);
  auto *cursor = m_handler->m_cursor.get();
  const size_t span = table->meta().rows_per_imcu;
  if (!cursor || !span) return decline("cursor");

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
  ResMgmt::BoundedMemoryResource::Reservation scratch;
  const size_t per_worker = LookupGather::ScratchBytes(imcus.size(), stride);
  const size_t headroom = 2 * window.positions->capacity() * sizeof(uint32_t);
  // The previous window has drained. Count its reusable allocation once,
  // including when a short initial batch is followed by a larger one.
  size_t available = budget.limit() - budget.used() + values.capacity();

  DBUG_EXECUTE_IF("rapid_lookup_no_gather_budget", { available = 0; });

  const size_t room = available - std::min(available, headroom);
  const size_t min_values = range_rows * stride;
  const size_t affordable = (room - std::min(room, min_values)) / per_worker;
  if (gather && affordable >= 2)
    workers = std::min(workers, affordable);
  else
    gather = false;
  // A short unique probe yields at most one live row per key. Keep
  // batched ART and visibility checks, but avoid a launch barrier for
  // a single pipeline batch of candidates. Nonunique probes can still
  // expand to many batches, even with very few keys.
  const bool local_gather = gather && m_unique && window.count < Parallel::ParallelSource::kBatchRows / 2;
  auto admission = local_gather ? ResMgmt::WorkGovernor::WorkerLease{}
                                : ResMgmt::work_governor().try_acquire_parallel_workers(workers, 2);
  if (!local_gather && !admission) return decline("admission");

  workers = local_gather ? 1 : admission.size();
  if (gather) {
    const size_t temporary = workers * per_worker;
    size_t bytes = std::min(room - workers * per_worker, window.count * (m_unique ? stride : min_values));

    DBUG_EXECUTE_IF("rapid_lookup_one_range_budget", { bytes = min_values; });

    // Release before growing: reserve() alone would require both allocations
    // at peak. Keep the existing buffer when it fits the next dispatch.
    if (values.capacity() > room - workers * per_worker || values.capacity() < bytes)
      std::pmr::vector<uchar>(&budget).swap(values);
    if (scratch.try_acquire(&budget, temporary) && Utils::Reserve(values, bytes))
      values.resize(bytes);
    else
      values.clear();
    gather = !values.empty();
  }

  std::atomic<size_t> used{0};
  std::atomic<bool> fallback{false};
  const auto probe = [&](size_t index, THD *worker, const std::atomic<bool> &cancelled) -> const char * {
    ResMgmt::BoundedMemoryResource memory(source.LocalStateBytes());
    Parallel::ExecutionContext context{worker, &memory, &cancelled};
    DataChunk chunk(&memory);
    LookupSource::Local local(source);
    const size_t claim_begin = index * claims / workers;
    const size_t claim_end = (index + 1) * claims / workers;
    for (size_t slot = claim_begin; slot < claim_end; ++slot) {
      local.Assign(slot);
      if (local.GetData(context, chunk) != Parallel::ParallelResultType::kHaveMoreOutput) break;
    }

    if (gather && context.Ok() && !context.Cancelled() && !source.retry.load(std::memory_order_relaxed) &&
        !fallback.load(std::memory_order_relaxed)) {
      LookupGather reader(worker, *cursor->m_scan_context);
      if (!reader.ReadRange(claim_begin * LookupSource::kKeys, claim_end * LookupSource::kKeys, ranges, imcus, span,
                            projection, widths, values, used, stride, context))
        fallback.store(true, std::memory_order_relaxed);
    }

    if (context.result == Parallel::ParallelResult::kSerialRetry) source.retry.store(true);
    return context.result == Parallel::ParallelResult::kError ? "Rapid parallel lookup failed" : nullptr;
  };

  if (local_gather) {
    const std::atomic<bool> cancelled{false};
    bool failed{false};
    if (!Utils::Allocation([&] {
          if (const char *error = probe(0, thd(), cancelled)) {
            my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), error);
            failed = true;
          }
        }))
      return 0;
    if (failed || thd()->is_error()) return 1;
  } else {
    const auto result = Parallel::WorkerScheduler::ScheduleParallel(thd(), admission, probe);
    if (result == Parallel::ScheduleResult::kError) return 1;
    if (result == Parallel::ScheduleResult::kRetry) return decline("scheduler_retry");
  }
  if (source.retry || index->has_versioned_keys()) return decline("version_or_retry");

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
        .add("parallel_gather", !local_gather && window.values != nullptr)
        .add("local_gather", local_gather && window.values != nullptr)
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

  if (!SupportsBatchRead()) return detail::BatchTransportError();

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
      if (chunks.size() != m_cached.size()) return detail::BatchTransportError();

      for (size_t col = 0; col < chunks.size(); ++col) {
        if (chunks[col].valid() && !chunks[col].append_from(m_cached[col], 0)) return detail::BatchTransportError();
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

  if (!detail::HasDirectLookupCursor(table)) return native;

  return NewIterator<detail::VectorizedLookup>(thd, thd->mem_root, std::move(native), table, ref, reverse,
                                               path->type == AccessPath::EQ_REF, path->type == AccessPath::REF_OR_NULL,
                                               examined);
}
}  // namespace Executor
}  // namespace ShannonBase
