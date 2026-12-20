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
#include "storage/rapid_engine/executor/iterators/stream_iterator.h"

#include <algorithm>
#include <cassert>

#include "scope_guard.h"
#include "sql/current_thd.h"
#include "sql/iterators/timing_iterator.h"
#include "sql/sql_optimizer.h"
#include "sql/temp_table_param.h"
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/executor/iterators/record_iterator.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {

namespace {
// Non-null integer markers are introduced by NOT EXISTS decorrelation.
bool IsIntegerLiteral(Item *item, Field *target) {
  return item->type() == Item::INT_ITEM && !item->is_nullable() && Utils::Util::is_integer(target->type()) &&
         Utils::Util::normalized_length(target) == target->pack_length();
}

bool fields_eq(Field *source, Field *target) {
  return source != nullptr && target != nullptr && source != target && source->eq_def(target) &&
         source->decimals() == target->decimals() && source->field_length == target->field_length &&
         source->is_flag_set(UNSIGNED_FLAG) == target->is_flag_set(UNSIGNED_FLAG) && !Utils::Util::is_off_page(source);
}

}  // namespace

namespace detail {
ProjectionSource::ProjectionSource(ResMgmt::BoundedMemoryResource *memory) : targets(memory), inputs(memory) {}

size_t ProjectionSource::MaxThreads() const { return child->MaxThreads(); }

uint64_t ProjectionSource::MaxOrdinal() const { return child->MaxOrdinal(); }

void ProjectionSource::CommitStats() { child->CommitStats(); }

size_t ProjectionSource::LocalStateBytes() const {
  size_t bytes = child->LocalStateBytes() + kBatchRows * (sizeof(uint64_t) + sizeof(uint32_t));
  for (Field *field : targets) bytes += sizeof(ColumnChunk) + kBatchRows * (Utils::Util::normalized_length(field) + 1);
  for (size_t i = targets.size(); i < inputs.size(); ++i)
    bytes += sizeof(ColumnChunk) + kBatchRows * (Utils::Util::normalized_length(inputs[i]) + 1);
  return bytes;
}

class ProjectionSource::LocalState final : public Parallel::LocalSourceState {
 public:
  LocalState(ProjectionSource *source, ResMgmt::BoundedMemoryResource *memory,
             std::unique_ptr<Parallel::LocalSourceState> child)
      : m_source(source), m_input(memory), m_child(std::move(child)) {}

  Parallel::ParallelResultType GetData(Parallel::ExecutionContext &context, DataChunk &chunk) override {
    if (context.Cancelled()) return Parallel::ParallelResultType::kFinished;

    if (!chunk.Prepare(m_source->targets, Parallel::ParallelSource::kBatchRows)) {
      context.Fail();
      return Parallel::ParallelResultType::kFinished;
    }

    for (;;) {
      if (context.Cancelled()) return Parallel::ParallelResultType::kFinished;

      const Parallel::ParallelResultType result = m_child->GetData(context, m_input);
      if (result != Parallel::ParallelResultType::kHaveMoreOutput) return result;

      if (m_input.columns.size() != m_source->inputs.size()) {
        context.Fail();
        return Parallel::ParallelResultType::kFinished;
      }
      // Preserve physical positions so both selection indices and scan ordinals
      // reach the consumer unchanged. Workers never touch the JOIN's ref slice.
      for (size_t i = 0; i < chunk.columns.size(); ++i) {
        if (!chunk.columns[i].append_rows_from(m_input.columns[i], nullptr, m_input.columns[i].size())) {
          context.Fail();
          return Parallel::ParallelResultType::kFinished;
        }
      }

      chunk.rows = m_input.rows;
      chunk.selection.swap(m_input.selection);
      chunk.ordinals.swap(m_input.ordinals);
      return Parallel::ParallelResultType::kHaveMoreOutput;
    }
  }

 private:
  ProjectionSource *m_source;
  DataChunk m_input;
  std::unique_ptr<Parallel::LocalSourceState> m_child;
};

std::unique_ptr<Parallel::LocalSourceState> ProjectionSource::CreateLocalState(Parallel::ExecutionContext &context) {
  auto child_state = child->CreateLocalState(context);
  if (!child_state) {
    if (context.Ok()) context.Fail();
    return nullptr;
  }

  return std::make_unique<LocalState>(this, context.memory, std::move(child_state));
}

bool VectorizedStreamIterator::CanVectorize(const Temp_table_param *param, TABLE *table, bool provide_rowid) {
  if (param == nullptr || table == nullptr || provide_rowid || !param->copy_fields.empty() ||
      param->items_to_copy == nullptr)
    return false;

  DBUG_EXECUTE_IF("rapid_disable_vectorized_stream", { return false; });

  for (const Func_ptr &copy : *param->items_to_copy) {
    if (copy.func() == nullptr || copy.result_field() == nullptr) return false;

    Item *item = copy.func()->real_item();
    if (IsIntegerLiteral(item, copy.result_field())) continue;

    if (item->type() != Item::FIELD_ITEM) return false;

    Field *source = down_cast<Item_field *>(item)->field;
    if (!fields_eq(source, copy.result_field()) || source->is_flag_set(NOT_SECONDARY_FLAG)) return false;

    if ((source->is_nullable() || source->table->is_nullable()) && !copy.result_field()->is_nullable()) return false;

    if (Utils::Util::is_string(source->type())) {
      if (!RecordDictionary(source)) return false;
    } else if (Utils::Util::normalized_length(source) != source->pack_length())
      return false;
  }

  for (uint i = 0; i < table->s->fields; ++i) {
    if (!bitmap_is_set(table->read_set, i)) continue;

    bool mapped{false};
    for (const Func_ptr &copy : *param->items_to_copy) {
      if (copy.result_field() != table->field[i]) continue;

      mapped = true;
    }

    if (!mapped) return false;
  }

  return true;
}

VectorizedStreamIterator::VectorizedStreamIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source,
                                                   Temp_table_param *param, TABLE *table, bool provide_rowid,
                                                   JOIN *join, int ref_slice,
                                                   const Prealloced_array<TABLE *, 4> &input_tables, size_t budget)
    : RowIterator(thd),
      m_reservation(ResMgmt::reserve_query_memory(thd, ResMgmt::QueryMemoryOperator::kBatchTransport, budget)),
      m_memory(m_reservation.bytes()),
      m_source(std::move(source)),
      // m_native borrows m_source.get(): m_source must be declared before
      // m_native in the class definition.
      m_native(thd, NewIterator<detail::BorrowedRows>(thd, thd->mem_root, m_source.get()), param, table, provide_rowid,
               join, ref_slice),
      m_param(param),
      m_table(table),
      m_join(join),
      m_output_slice(ref_slice),
      m_provide_rowid(provide_rowid),
      m_input_fields(&m_memory),
      m_input(&m_memory),
      m_bindings(&m_memory) {
  for (TABLE *input : input_tables) {
    for (uint i = 0; i < input->s->fields; ++i) {
      m_input_fields.push_back(bitmap_is_set(input->read_set, i) ? input->field[i] : nullptr);
    }
  }
}

int VectorizedStreamIterator::Error() {
  my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid stream could not preserve its columnar projection");
  return 1;
}

bool VectorizedStreamIterator::Init() {
  m_input.clear();
  m_bindings.clear();
  m_batch = nullptr;
  if (!m_reservation) return Error();

  m_input_slice = m_join->get_ref_item_slice();
  if (m_native.Init()) return true;

  auto *batch = dynamic_cast<BatchReadable *>(m_source->real_iterator());
  if (batch == nullptr || !batch->SupportsBatchRead() || !CanVectorize(m_param, m_table, m_provide_rowid)) return false;

  // Falling back to the row path must give back what the batch path reserved.
  const auto fall_back = [this] {
    m_input.clear();
    m_input.shrink_to_fit();
    m_bindings.clear();
    m_bindings.shrink_to_fit();
    m_batch = nullptr;
    return false;
  };

  if (!ShannonBase::Utils::Reserve(m_input, m_input_fields.size())) return Error();

  for (Field *field : m_input_fields) {
    m_input.emplace_back(field, field ? 1 : 0, &m_memory);
    if (m_input.back().failed()) return Error();
  }

  // One binding per copied output field: source chunk, output field, dictionary.
  if (!ShannonBase::Utils::Reserve(m_bindings, m_param->items_to_copy->size())) return Error();

  for (const Func_ptr &copy : *m_param->items_to_copy) {
    Field *target = copy.result_field();
    if (target == nullptr || !bitmap_is_set(m_table->read_set, target->field_index())) continue;

    Item *item = copy.func()->real_item();
    if (IsIntegerLiteral(item, target)) {
      m_bindings.push_back({nullptr, target, SIZE_MAX, nullptr, item});
      continue;
    }

    Field *source = down_cast<Item_field *>(item)->field;
    const auto found = std::find(m_input_fields.begin(), m_input_fields.end(), source);
    if (found == m_input_fields.end()) return fall_back();

    auto dictionary = batch->Dictionary(source);
    if (Utils::Util::is_string(source->type()) && dictionary == nullptr) return fall_back();

    if (!dictionary && Utils::Util::normalized_length(source) != source->pack_length()) return fall_back();

    m_bindings.push_back({source, target, static_cast<size_t>(found - m_input_fields.begin()), std::move(dictionary)});
  }

  size_t row_bytes = sizeof(uint32_t);
  for (const auto &column : m_input) {
    if (column.valid()) row_bytes += column.width() + 1;
  }

  m_batch_capacity = SelectBatchRows(row_bytes, m_memory.limit() - m_memory.used(), 3);

  if (m_batch_capacity == 0) return Error();

  m_batch = batch;
  return false;
}

std::unique_ptr<Parallel::ParallelSource> VectorizedStreamIterator::CreateParallelSource(
    ResMgmt::BoundedMemoryResource *memory, const std::pmr::vector<Field *> &fields) {
  if (!m_batch || !m_batch->ParallelSource()) return {};

  auto source = std::make_unique<ProjectionSource>(memory);
  for (Field *field : fields) {
    const auto binding = std::find_if(m_bindings.begin(), m_bindings.end(),
                                      [field](const Binding &entry) { return entry.target == field; });
    if (binding == m_bindings.end() || binding->literal) return {};

    source->targets.push_back(field);
    source->inputs.push_back(binding->source);
  }
  // A filter may need columns absent from the derived projection. Append
  // them after the requested fields and discard them at the stream boundary.
  if (dynamic_cast<VectorizedFilterIterator *>(m_batch)) {
    for (Field *field : m_input_fields) {
      if (field && std::find(source->inputs.begin(), source->inputs.end(), field) == source->inputs.end())
        source->inputs.push_back(field);
    }
  }

  source->child = m_batch->CreateParallelSource(memory, source->inputs);
  if (!source->child) return {};
  return source;
}

std::shared_ptr<Compress::Dictionary> VectorizedStreamIterator::Dictionary(const Field *field) const {
  for (const auto &binding : m_bindings) {
    if (binding.target == field) return binding.dictionary;
  }

  return {};
}

int VectorizedStreamIterator::Read() { return m_native.Read(); }

int VectorizedStreamIterator::ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  rows = 0;
  auto report_batches = create_scope_guard([&] {
    if (rows != 0) RAPID_COUNT(query_vectorized_stream_batch_rows_total, rows);
  });
  if (m_batch == nullptr) return Error();

  // ReadBatch mutates JOIN ref-slice state shared by every iterator of the query,
  // so it may only run on the thread owning this iterator's THD.
  ut_a(current_thd == thd());
  capacity = std::min(capacity, m_batch_capacity);
  if (capacity == 0) return 0;

  m_join->set_ref_item_slice(m_input_slice);
  // Leave the JOIN as it was found unless this reader publishes into its own slice.
  const uint entry_slice = m_join->get_ref_item_slice();
  auto output_slice = create_scope_guard([&] {
    if (m_output_slice >= 0 && !m_join->ref_items[m_output_slice].is_null()) {
      m_join->set_ref_item_slice(m_output_slice);
    } else {
      m_join->set_ref_item_slice(entry_slice);
    }
  });
  for (auto &chunk : m_input) {
    chunk.clear();
    if (chunk.valid() && chunk.capacity() < capacity && !chunk.grow(capacity)) return Error();
  }

  const int result = m_batch->ReadSelectedBatch(m_input, capacity, rows, m_input_selection);
  if (result != 0 && result != HA_ERR_END_OF_FILE) return result;

  for (auto &chunk : chunks) {
    if (!chunk.valid()) continue;

    const Binding *binding{nullptr};
    // First match, exactly as Dictionary() resolves it.
    for (const auto &candidate : m_bindings) {
      if (candidate.target == chunk.source_field()) {
        binding = &candidate;
        break;
      }
    }

    if (binding == nullptr) return Error();

    if (binding->literal) {
      // Convert once per batch using the destination field's storage format.
      Field *field = binding->target;
      if (!rows) continue;

      if (chunk.width() != field->pack_length() || binding->literal->save_in_field(field, false) != TYPE_OK)
        return Error();

      for (size_t i = 0; i < rows; ++i) {
        if (!chunk.add(field->field_ptr(), chunk.width(), false)) return Error();
      }

      continue;
    }

    const auto &input = m_input[binding->index];
    if (chunk.width() != input.width()) return Error();

    // One bulk append per column: dense batches are a single memcpy, selective ones
    // walk the selection once (input and output chunks belong to different tables).
    if (!chunk.append_rows_from(input, m_input_selection.empty() ? nullptr : m_input_selection.data(), rows))
      return Error();
  }

  return result;
}

// BatchReadable contract: true means the tail could NOT be buffered and the caller
// must fail the query. This inner source never buffers (its owner does), so being
// called here is a bug and is reported as an error.
bool VectorizedStreamIterator::PushbackBatchTail(const std::pmr::vector<ColumnChunk> &, size_t, size_t) {
  return Error() != 0;
}

bool VectorizedStreamIterator::PreservesBatchNullRows() const { return true; }

bool VectorizedStreamIterator::BatchNullRow(TABLE *table, size_t) const {
  return table == m_table && m_table->has_null_row();
}
}  // namespace detail

namespace {
Prealloced_array<TABLE *, 4> StreamOutputTables(TABLE *table) {
  Prealloced_array<TABLE *, 4> tables(PSI_NOT_INSTRUMENTED);
  tables.push_back(table);
  return tables;
}
}  // namespace

bool VectorizedStreamIterator::CanVectorize(const Temp_table_param *param, TABLE *table, bool provide_rowid) {
  return detail::VectorizedStreamIterator::CanVectorize(param, table, provide_rowid);
}

VectorizedStreamIterator::VectorizedStreamIterator(THD *thd, unique_ptr_destroy_only<RowIterator> source,
                                                   Temp_table_param *param, TABLE *table, bool provide_rowid,
                                                   JOIN *join, int ref_slice,
                                                   const Prealloced_array<TABLE *, 4> &input_tables, size_t budget)
    : VectorizedRecordIterator(
          thd,
          NewIterator<detail::VectorizedStreamIterator>(thd, thd->mem_root, std::move(source), param, table,
                                                        provide_rowid, join, ref_slice, input_tables, budget / 2),
          StreamOutputTables(table), budget - budget / 2, -1.0, "stream") {}
}  // namespace Executor
}  // namespace ShannonBase
