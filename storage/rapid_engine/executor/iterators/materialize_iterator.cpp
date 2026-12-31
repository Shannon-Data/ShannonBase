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
#include "storage/rapid_engine/executor/iterators/materialize_iterator.h"

#include <array>

#include "scope_guard.h"
#include "sql/join_optimizer/access_path.h"
#include "sql/join_optimizer/materialize_path_parameters.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/resource_management/io_scheduler.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
bool VectorizedMaterializeIterator::CanVectorize(const AccessPath *path) {
  if (path == nullptr || path->type != AccessPath::MATERIALIZE) return false;

  DBUG_EXECUTE_IF("rapid_disable_vectorized_materialize", { return false; });

  const auto &materialize = path->materialize();
  const auto *param = materialize.param;
  if (param == nullptr || param->table == nullptr || param->cte != nullptr || param->rematerialize ||
      param->invalidators != nullptr || materialize.table_path == nullptr ||
      materialize.table_path->type != AccessPath::TABLE_SCAN)
    return false;

  for (const auto &operand : param->m_operands) {
    if (operand.is_recursive_reference) return false;
  }

  TABLE *table = param->table;
  if (table->s->fields > SHANNON_MAX_COLUMNS || table->read_set == nullptr || bitmap_is_clear_all(table->read_set))
    return false;

  for (uint i = 0; i < table->s->fields; ++i) {
    if (!bitmap_is_set(table->read_set, i)) continue;

    const Field *field = table->field[i];
    // Temp-table strings have no immutable IMCS dictionary, so they stay on the SQL path.
    // Native DECIMAL slots keep their scaled-integer width in the column cache and are
    // converted only when a row image is restored; only other normalized widths must
    // match the MySQL record layout.
    const bool native_decimal = Utils::Decimal::WidthForField(field) != 0;
    if (Utils::Util::is_off_page(field) || Utils::Util::is_string(field->type()) ||
        (!native_decimal && Utils::Util::normalized_length(field) != field->pack_length()))
      return false;
  }

  return true;
}

bool VectorizedMaterializeIterator::WriteBlock() {
  if (m_rows == 0) return false;

  if (!m_file) {
    const size_t buffer_bytes = ResMgmt::TempFile::BufferBytesFor(m_memory.limit(), m_memory.used());
    if (buffer_bytes == 0) return Error("Rapid materialization spool workspace is exhausted");

    struct Owner {
      ResMgmt::BoundedMemoryResource::Reservation charge;
      ResMgmt::TempFile file;

      Owner(ResMgmt::BoundedMemoryResource *memory, THD *query, size_t buffer)
          : charge(memory, buffer), file("rapid_materialize", query, buffer) {}
    };

    std::shared_ptr<Owner> owner;
    if (!ShannonBase::Utils::Allocation([&] {
          owner = std::allocate_shared<Owner>(std::pmr::polymorphic_allocator<Owner>(&m_memory), &m_memory, thd(),
                                              buffer_bytes);
        }))
      return Error("Rapid materialization spool descriptor allocation failed");

    if (!owner->file.valid()) return Error("Rapid materialization could not create its column spool");

    m_file = std::shared_ptr<ResMgmt::TempFile>(owner, &owner->file);
  }

  ResMgmt::SpillIoScope io(thd(), m_file->fd());
  if (!io) return true;

  const uint32_t count = static_cast<uint32_t>(m_rows);
  if (!m_file->append(&count, sizeof(count))) return Error("Rapid materialization spool write failed");

  const size_t null_bytes = (m_rows + 7) / 8;
  for (auto &column : *m_columns) {
    if (!column.valid()) continue;

    const size_t width = column.width();
    const uint8_t *nulls = column.null_mask_data();
    if (null_bytes != 0 && !m_file->append(nulls, null_bytes))
      return Error("Rapid materialization column null write failed");

    if (width != 0 && !m_file->append(column.data_fast(0), m_rows * width))
      return Error("Rapid materialization column write failed");

    column.clear();
  }

  m_rows = 0;
  return false;
}

bool VectorizedMaterializeIterator::Init() { return InitImpl(); }

bool VectorizedMaterializeIterator::InitImpl() {
  if (m_ready && m_query_id == thd()->query_id) {
    m_tail.clear();
    m_tail_start = m_tail_count = m_position = m_emitted = 0;
    if (m_file) {
      m_rows = 0;
      if (m_file->rewind()) return Error("Rapid materialization cache rewind failed");
    }

    return false;
  }

  m_ready = false;
  m_file.reset();
  m_columns->clear();
  m_tail.clear();
  m_input.clear();
  m_input_selection.clear();
  m_rows = m_position = m_total = m_emitted = m_tail_start = m_tail_count = 0;

  if (!m_reservation) return Error("Rapid materialization memory reservation exhausted");

  if (m_source->Init()) return true;

  // Row width decides both the batch size and the retained block bound.
  size_t width{0};
  for (uint i = 0; i < m_table->s->fields; ++i) {
    if (!bitmap_is_set(m_table->read_set, i)) continue;

    width += Utils::Util::normalized_length(m_table->field[i]) + 1;
  }

  if (width == 0 || width > m_reservation.bytes() / 8)
    return Error("Rapid materialization row exceeds its memory budget");

  // Leave room for growth overlap, input chunks and lookahead.
  m_max_rows = std::min<size_t>(UINT32_MAX, m_reservation.bytes() / (8 * width));
  DBUG_EXECUTE_IF("rapid_materialize_tiny_cache", { m_max_rows = std::min<size_t>(m_max_rows, 8); });

  m_batch_capacity = std::min(m_max_rows, SelectBatchRows(width, m_reservation.bytes(), 8));

  if (m_batch_capacity == 0) return Error("Rapid materialization batch exceeds its memory budget");

  size_t capacity = m_batch_capacity;
  if (!ShannonBase::Utils::Reserve(*m_columns, m_table->s->fields))
    return Error("Rapid materialization column descriptors allocation failed");

  for (uint i = 0; i < m_table->s->fields; ++i) {
    m_columns->emplace_back(bitmap_is_set(m_table->read_set, i) ? m_table->field[i] : nullptr,
                            bitmap_is_set(m_table->read_set, i) ? capacity : 0, &m_memory);
    if (m_columns->back().failed()) return Error("Rapid materialization could not retain a column");
  }

  // Batch input fills the retained columns directly; row input reads records.
  auto *batch = dynamic_cast<BatchReadable *>(m_source->real_iterator());
  if (batch != nullptr && !batch->SupportsBatchRead()) batch = nullptr;
  if (batch != nullptr) {
    if (!ShannonBase::Utils::Reserve(m_input, m_table->s->fields))
      return Error("Rapid materialization input descriptors allocation failed");

    for (uint i = 0; i < m_table->s->fields; ++i) {
      m_input.emplace_back(bitmap_is_set(m_table->read_set, i) ? m_table->field[i] : nullptr,
                           bitmap_is_set(m_table->read_set, i) ? std::min(m_batch_capacity, capacity) : 0, &m_memory);
      if (m_input.back().failed()) return Error("Rapid materialization could not allocate an input chunk");
    }
  }

  std::array<uchar, 16> native_decimal{};
  for (;;) {
    if (thd()->killed) {
      thd()->send_kill_message();
      return true;
    }

    if (m_total >= m_limit) break;

    // Grow the retained block within the reservation, then spool a full block.
    if (m_rows == capacity) {
      if (capacity < m_max_rows) {
        const size_t next = std::min(m_max_rows, capacity * 2);
        for (auto &column : *m_columns) {
          if (column.valid() && !column.grow(next)) return Error("Rapid materialization column growth failed");
        }

        capacity = next;
      } else if (WriteBlock())
        return true;
    }

    if (batch != nullptr) {
      for (auto &column : m_input) column.clear();
      size_t rows{0};
      const size_t requested = std::min<size_t>({m_batch_capacity, capacity - m_rows, m_limit - m_total});
      const int result = batch->ReadSelectedBatch(m_input, requested, rows, m_input_selection);
      if (result != 0 && result != HA_ERR_END_OF_FILE) return true;

      for (size_t i = 0; i < m_columns->size(); ++i) {
        if (!(*m_columns)[i].valid()) continue;

        if (m_input_selection.empty()) {
          if (!(*m_columns)[i].append_range_from(m_input[i], 0, rows))
            return Error("Rapid materialization batch append failed");

          continue;
        }

        for (size_t row = 0; row < rows; ++row) {
          const size_t physical = m_input_selection[row];
          if (!(*m_columns)[i].append_from(m_input[i], physical))
            return Error("Rapid materialization batch append failed");
        }
      }

      m_rows += rows;
      m_total += rows;

      if (result == HA_ERR_END_OF_FILE) break;

      if (rows == 0) return Error("Rapid materialization input batch made no progress");

      continue;
    }

    const int result = m_source->Read();
    if (result == -1) break;

    if (result != 0) return true;

    for (auto &column : *m_columns) {
      if (!column.valid()) continue;

      Field *field = column.source_field();
      const bool is_null = field->is_null();
      const uchar *data = is_null ? nullptr : field->field_ptr();
      size_t length = is_null ? 0 : field->pack_length();
      if (!is_null) {
        const uint8_t native_width = Utils::Decimal::WidthForField(field);
        if (native_width != 0) {
          if (!Utils::Decimal::EncodeFieldImageToSlot(field, data, length, native_decimal.data()))
            return Error("Rapid materialization could not encode a DECIMAL column");
          data = native_decimal.data();
          length = native_width;
        }
      }

      if (!column.add(data, length, is_null)) return Error("Rapid materialization could not retain a column");
    }

    ++m_rows;
    ++m_total;
  }

  if (m_file) {
    if (WriteBlock() || m_file->rewind()) return Error("Rapid materialization could not rewind its column spool");
  }

  m_query_id = thd()->query_id;
  m_ready = true;
  return false;
}

int VectorizedMaterializeIterator::EnsureBlock() {
  if (m_position < m_rows) return 0;

  if (m_emitted >= m_total) return -1;

  if (!m_file) return Error("Rapid materialization lost its retained columns");

  ResMgmt::SpillIoScope io(thd(), m_file->fd());
  if (!io) return 1;

  uint32_t rows{0};
  if (!m_file->read(&rows, sizeof(rows)) || rows == 0 || rows > m_max_rows)
    return Error("Rapid materialization spool header is invalid");

  const size_t null_bytes = (rows + 7) / 8;
  for (auto &column : *m_columns) {
    if (!column.valid()) continue;

    column.clear();
    if (column.capacity() < rows && !column.grow(rows))
      return Error("Rapid materialization spool column growth failed");

    const size_t width = column.width();
    uint8_t *nulls = column.mutable_null_mask_data();
    if (null_bytes != 0 && nulls == nullptr) return Error("Rapid materialization spool null mask missing");

    if (null_bytes != 0 && !m_file->read(nulls, null_bytes))
      return Error("Rapid materialization spool column is truncated");

    if (null_bytes != 0 && (rows & 7) != 0) nulls[null_bytes - 1] &= static_cast<uint8_t>((1u << (rows & 7)) - 1);
    if (width != 0 && !m_file->read(column.mutable_data_base(), rows * width))
      return Error("Rapid materialization spool column is truncated");

    column.resize(rows);
  }

  m_rows = rows;
  m_position = 0;
  return 0;
}

bool VectorizedMaterializeIterator::Restore(const std::pmr::vector<ColumnChunk> &chunks, size_t row) {
  m_table->reset_null_row();
  for (const auto &column : chunks) {
    if (!column.valid()) continue;

    Field *field = column.source_field();
    if (column.nullable_fast(row))
      field->set_null();
    else {
      field->set_notnull();
      if (column.holds_native_slots() && Utils::Decimal::WidthForField(field) != 0) {
        if (!Utils::Decimal::StoreSlotToField(field, column.data_fast(row), column.width())) return true;
      } else {
        memcpy(field->field_ptr(), column.data_fast(row), field->pack_length());
      }
    }
  }

  return false;
}

int VectorizedMaterializeIterator::Read() {
  if (m_tail_count != 0) {
    const bool failed = Restore(m_tail, m_tail_start++);
    --m_tail_count;
    return failed ? Error("Rapid materialization could not restore a DECIMAL row") : 0;
  }

  const int result = EnsureBlock();
  if (result != 0) return result;

  if (Restore(*m_columns, m_position++)) return Error("Rapid materialization could not restore a DECIMAL row");

  ++m_emitted;
  return 0;
}

int VectorizedMaterializeIterator::ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  rows = 0;
  auto report_batches = create_scope_guard([&] {
    if (rows != 0) RAPID_COUNT(query_vectorized_materialize_batch_rows_total, rows);
  });

  capacity = std::min(capacity, m_batch_capacity);
  while (rows < capacity) {
    if (thd()->killed) {
      thd()->send_kill_message();
      return 1;
    }

    // Rows pushed back by a child are served before the resident block.
    const auto *source = m_columns.get();
    size_t position = m_position;
    size_t available{0};
    bool from_tail = m_tail_count != 0;
    if (from_tail) {
      source = &m_tail;
      position = m_tail_start;
      available = m_tail_count;
    } else {
      const int result = EnsureBlock();
      if (result != 0) return result == -1 ? HA_ERR_END_OF_FILE : result;

      position = m_position;
      available = m_rows > m_position ? m_rows - m_position : 0;
    }

    if (available == 0) {
      if (from_tail) {
        m_tail_start = m_tail_count = 0;
        continue;
      }

      return HA_ERR_END_OF_FILE;
    }

    const size_t take = std::min(capacity - rows, available);
    for (auto &target : chunks) {
      if (!target.valid()) continue;

      const ColumnChunk *column{nullptr};
      for (const auto &candidate : *source) {
        if (candidate.valid() && candidate.source_field() == target.source_field()) {
          column = &candidate;
          break;
        }
      }

      if (column == nullptr) return Error("Rapid materialization batch replay failed");

      if (!target.append_range_from(*column, position, take)) {
        for (size_t r = 0; r < take; ++r) {
          if (!target.append_from(*column, position + r)) return Error("Rapid materialization batch replay failed");
        }
      }
    }

    if (from_tail) {
      m_tail_start += take;
      m_tail_count -= take;
      if (m_tail_count == 0) m_tail_start = 0;
    } else {
      m_position += take;
      m_emitted += take;
    }

    rows += take;
  }

  return 0;
}

bool VectorizedMaterializeIterator::PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from,
                                                      size_t total) {
  return PushbackBatchTailShared(chunks, from, total, &m_tail, &m_tail_start, &m_tail_count, nullptr, &m_memory);
}

std::unique_ptr<Parallel::ParallelSource> VectorizedMaterializeIterator::CreateParallelSource(
    ResMgmt::BoundedMemoryResource *memory, const std::pmr::vector<Field *> &fields) {
  // Only the resident block is safe to hand out: a spool file is positioned by the
  // coordinator's cursor, and the tail holds rows already served to it.
  if (!m_ready || m_file || m_tail_count != 0 || m_position != 0 || m_emitted != 0 || fields.empty()) return {};
  if (m_rows != m_total) return {};
  return std::make_unique<Parallel::MaterializedSource>(memory, m_columns, m_total, fields);
}

namespace Parallel {
ParallelResultType MaterializedSource::LocalState::GetData(ExecutionContext &context, DataChunk &chunk) {
  if (context.Cancelled()) return ParallelResultType::kFinished;

  if (!chunk.Prepare(m_source->m_fields, ParallelSource::kBatchRows)) {
    context.Fail();
    return ParallelResultType::kFinished;
  }

  for (;;) {
    if (context.Cancelled()) return ParallelResultType::kFinished;

    if (!m_has_range) {
      if (!m_source->m_queue.NextTask(&m_range)) return ParallelResultType::kFinished;

      m_offset = 0;
      m_has_range = true;
    }

    if (m_offset >= m_range.count) {
      m_has_range = false;
      continue;
    }

    const size_t count = std::min(ParallelSource::kBatchRows, m_range.count - m_offset);
    const size_t begin = m_range.begin + m_offset;
    for (size_t col = 0; col < chunk.columns.size(); ++col) {
      const ColumnChunk *column = m_source->Find(m_source->m_fields[col]);
      if (column == nullptr || chunk.columns[col].width() != column->width() ||
          !chunk.columns[col].append_range_from(*column, begin, count)) {
        context.Fail();
        return ParallelResultType::kFinished;
      }
    }

    for (size_t i = 0; i < count; ++i) chunk.ordinals.push_back(begin + i);
    chunk.rows = count;
    m_offset += count;
    return ParallelResultType::kHaveMoreOutput;
  }
}

std::unique_ptr<LocalSourceState> MaterializedSource::CreateLocalState(ExecutionContext &context) {
  for (Field *field : m_fields) {
    if (Find(field) == nullptr) {
      // A field with no resident column means the caller wants something this
      // block does not own, so refuse rather than emit a partial row.
      context.Fail();
      return nullptr;
    }
  }

  return std::make_unique<LocalState>(this);
}
}  // namespace Parallel
}  // namespace Executor
}  // namespace ShannonBase
