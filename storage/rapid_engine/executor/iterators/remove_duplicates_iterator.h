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
#ifndef __SHANNON_REMOVE_DUPLICATES_ITERATOR_H__
#define __SHANNON_REMOVE_DUPLICATES_ITERATOR_H__

#include <algorithm>
#include <cstring>

#include "sql/opt_trace.h"
#include "sql/sql_class.h"
#include "storage/rapid_engine/executor/iterators/record_iterator.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
// The outer record adapter owns scalar replay and pushback. The input adapter
// lets a native filesort feed the same kernel as a columnar sort.
class VectorizedRemoveDuplicatesIterator final : public RowIterator, public BatchReadable {
 public:
  VectorizedRemoveDuplicatesIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source,
                                     const Prealloced_array<TABLE *, 4> &tables, Field *key, size_t budget,
                                     double estimate)
      : RowIterator(thd),
        m_input(thd, std::move(source), tables, budget / 2, estimate, "ordered_input"),
        m_reservation(ResMgmt::reserve_query_memory(thd, ResMgmt::QueryMemoryOperator::kBatchTransport, budget / 2)),
        m_memory(m_reservation.bytes()),
        m_tables(tables, false, 0, ~table_map{0}),
        m_key(key) {}

  bool Init() override {
    m_first = true;
    m_pos = m_rows = 0;
    m_eof = false;

    if (m_input.Init()) return true;
    if (!m_reservation || !m_input.SupportsBatchRead()) return Error();

    m_chunks.clear();
    m_key_index = SIZE_MAX;

    size_t count = 0, width = sizeof(uint32_t);
    for (const auto &entry : m_tables.tables()) {
      count += entry.table->s->fields;
      for (const auto &col : entry.columns) width += Utils::Util::normalized_length(col.field) + 1;
    }

    m_capacity = SelectBatchRows(width, m_memory.limit(), 2);

    if (!m_capacity || !Utils::Reserve(m_chunks, count) || !Utils::Reserve(m_selected, m_capacity)) return Error();

    for (const auto &entry : m_tables.tables()) {
      TABLE *table = entry.table;
      for (uint i = 0; i < table->s->fields; ++i) {
        Field *field = bitmap_is_set(table->read_set, i) ? table->field[i] : nullptr;
        if (field == m_key) m_key_index = m_chunks.size();

        m_chunks.emplace_back(field, m_capacity, &m_memory);
        if (m_chunks.back().failed()) return Error();
      }
    }

    if (m_key_index == SIZE_MAX) return Error();
    if (thd()->opt_trace.is_started()) {
      Opt_trace_object trace(&thd()->opt_trace);
      trace.add_alnum("iterator", "rapid_ordered_dedup");
    }
    return false;
  }

  int ReadBatch(std::pmr::vector<ColumnChunk> &output, size_t capacity, size_t &rows) override {
    rows = 0;
    if (!capacity) return 0;

    while (m_pos == m_rows) {
      if (m_eof) return HA_ERR_END_OF_FILE;
      if (thd()->killed) {
        thd()->send_kill_message();
        return 1;
      }

      for (auto &chunk : m_chunks) chunk.clear();

      size_t input_rows{0};
      const int rc = m_input.ReadBatch(m_chunks, m_capacity, input_rows);
      if (rc && rc != HA_ERR_END_OF_FILE) return rc;

      m_eof = rc == HA_ERR_END_OF_FILE || !input_rows;
      const auto &key = m_chunks[m_key_index];

      if (key.size() != input_rows || key.width() > sizeof(m_previous)) return Error();

      m_selected.clear();

      for (size_t i = 0; i < input_rows; ++i) {
        const bool is_null = key.nullable_fast(i);
        uint64_t value = 0;
        if (!is_null) std::memcpy(&value, key.data_fast(i), key.width());
        if (m_first || is_null != m_null || value != m_previous) m_selected.push_back(i);

        m_first = false;
        m_null = is_null;
        m_previous = value;
      }
      m_pos = 0;
      m_rows = m_selected.size();
    }

    rows = std::min(capacity, m_rows - m_pos);
    for (auto &target : output) {
      if (!target.valid()) continue;

      const auto field = target.source_field();
      const auto source = std::find_if(m_chunks.begin(), m_chunks.end(),
                                       [field](const auto &chunk) { return chunk.source_field() == field; });
      if (source == m_chunks.end() || !target.append_rows_from(*source, m_selected.data() + m_pos, rows))
        return Error();
    }

    m_last = m_pos;
    m_pos += rows;
    return m_eof && m_pos == m_rows ? HA_ERR_END_OF_FILE : 0;
  }

  bool PreservesBatchNullRows() const override { return true; }

  bool BatchNullRow(TABLE *table, size_t row) const override {
    return m_input.BatchNullRow(table, m_selected[m_last + row]);
  }

  std::shared_ptr<Compress::Dictionary> Dictionary(const Field *field) const override {
    return m_input.Dictionary(field);
  }

  void SetNullRowFlag(bool flag) override { m_input.SetNullRowFlag(flag); }

  void EndPSIBatchModeIfStarted() override { m_input.EndPSIBatchModeIfStarted(); }

  void UnlockRow() override { m_input.UnlockRow(); }

  // Only VectorizedRecordIterator calls this internal batch producer.
  int Read() override { return Error(); }

  bool PushbackBatchTail(const std::pmr::vector<ColumnChunk> &, size_t, size_t) override { return Error(); }

 private:
  bool Error() {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid ordered duplicate removal could not preserve its batch");
    return true;
  }

  VectorizedRecordIterator m_input;
  ResMgmt::MemoryBudget::Reservation m_reservation;
  ResMgmt::BoundedMemoryResource m_memory;

  pack_rows::TableCollection m_tables;
  Field *m_key{nullptr};

  std::pmr::vector<ColumnChunk> m_chunks{&m_memory};
  std::pmr::vector<uint32_t> m_selected{&m_memory};

  size_t m_key_index{}, m_capacity{}, m_pos{}, m_rows{}, m_last{};
  uint64_t m_previous{};
  bool m_first{}, m_null{}, m_eof{};
};
}  // namespace Executor
}  // namespace ShannonBase
#endif
