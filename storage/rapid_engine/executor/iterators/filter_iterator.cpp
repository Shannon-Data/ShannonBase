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
#include "storage/rapid_engine/executor/iterators/filter_iterator.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "my_time.h"
#include "mysql/strings/m_ctype.h"  // my_wildcmp
#include "sql/debug_sync.h"
#include "sql/field.h"
#include "sql/item.h"
#include "sql/item_cmpfunc.h"
#include "sql/item_func.h"
#include "sql/item_strfunc.h"
#include "sql/opt_trace.h"
#include "sql/sql_class.h"
#include "sql/table.h"  // TABLE
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/executor/iterators/table_scan_iterator.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/optimizer/optimizer.h"
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
bool VectorizedFilterIterator::CollectConditionFields() {
  m_condition_fields.clear();
  if (m_condition == nullptr) return false;

  bool failed{false};
  WalkItem(m_condition, enum_walk::POSTFIX, [this, &failed](Item *item) -> bool {
    if (item == nullptr || item->type() != Item::FIELD_ITEM) return false;

    Field *field = down_cast<Item_field *>(item)->field;
    if (field != nullptr &&
        std::find(m_condition_fields.begin(), m_condition_fields.end(), field) == m_condition_fields.end()) {
      if (!ShannonBase::Utils::Grow(m_condition_fields, m_condition_fields.size() + 1)) {
        failed = true;
        return true;
      }

      m_condition_fields.push_back(field);
    }
    return false;
  });
  return failed;
}

void VectorizedFilterIterator::CompileDictionaryPredicate(Item *condition, bool like_only) {
  if (!condition || m_dictionary_predicate || condition->is_non_deterministic()) return;

  if (condition->type() == Item::COND_ITEM) {
    auto *cond = down_cast<Item_cond *>(condition);
    if (cond->functype() != Item_func::COND_AND_FUNC) return;

    List_iterator<Item> children(*cond->argument_list());
    while (Item *child = children++) {
      CompileDictionaryPredicate(child, like_only);
      if (m_dictionary_predicate) return;
    }

    return;
  }

  if (condition->type() != Item::FUNC_ITEM) return;

  auto *func = down_cast<Item_func *>(condition);
  auto *match = func;
  if (func->functype() == Item_func::NOT_FUNC) {
    if (func->argument_count() != 1 || func->arguments()[0]->type() != Item::FUNC_ITEM) return;

    match = down_cast<Item_func *>(func->arguments()[0]);
    if (match->functype() != Item_func::LIKE_FUNC) return;
  }

  if (like_only && match->functype() != Item_func::LIKE_FUNC) return;

  switch (match->functype()) {
    case Item_func::LIKE_FUNC:
    case Item_func::EQ_FUNC:
    case Item_func::NE_FUNC:
    case Item_func::LT_FUNC:
    case Item_func::LE_FUNC:
    case Item_func::GT_FUNC:
    case Item_func::GE_FUNC:
      break;
    default:
      return;
  }

  if (match->argument_count() < 2) return;

  Field *field{nullptr};
  for (uint i = 0; i < 2; ++i) {
    Item *arg = match->arguments()[i]->real_item();
    if (arg->type() == Item::FIELD_ITEM) field = down_cast<Item_field *>(arg)->field;
  }

  if (!field || !Utils::Util::is_string(field->type()) || !Dictionary(field)) return;

  auto predicate = Optimizer::Optimizer::convert_item_to_predicate(thd(), condition);
  if (!predicate || predicate->is_compound() || !Optimizer::Utils::is_storage_index_predicate_safe(predicate.get()))
    return;

  m_dictionary_predicate = std::move(predicate);
  m_dictionary_field = field;
  m_dictionary_residual = condition != m_condition;
}

BatchReadable *VectorizedFilterIterator::LocalLookupInput(TABLE *table) const {
  if (!m_condition || !table->pos_in_table_list || (m_condition->used_tables() & ~table->pos_in_table_list->map()))
    return nullptr;

  if (m_dictionary_predicate && !m_dictionary_residual && m_dictionary_field->table == table) return m_batch_source;

  // A local packed date filter emits physical positions, just like the
  // dictionary filter. The lookup window can still map them to outer keys.
  if (m_condition_fields.size() != 1 || m_condition_fields.front()->table != table ||
      m_condition_fields.front()->real_type() != MYSQL_TYPE_NEWDATE)
    return nullptr;

  return m_simple_predicate.op == SimplePredicateOp::DATE_BETWEEN || m_expression.compiled() ? m_batch_source : nullptr;
}

namespace {
// For bytewise single-byte collations, a full-width literal with no
// trailing space is an exact prefix test even with PAD SPACE semantics.
// Leave shorter strings, coercions and other collations to MySQL.
bool SelectDictionaryPrefixes(Item *condition, BatchReadable *source, const std::pmr::vector<ColumnChunk> &chunks,
                              size_t rows, const std::pmr::vector<uint32_t> &input,
                              std::pmr::vector<uint32_t> &output) {
  auto *in = dynamic_cast<Item_func_in *>(condition);
  constexpr size_t max_literals = 8;
  if (!in || in->negated || in->argument_count() < 2 || in->argument_count() > max_literals + 1) return false;

  auto *prefix = dynamic_cast<Item_func_substr *>(in->arguments()[0]);
  if (!prefix || prefix->argument_count() != 3) return false;

  auto args = prefix->arguments();
  if (args[0]->type() != Item::FIELD_ITEM || args[1]->type() != Item::INT_ITEM || args[2]->type() != Item::INT_ITEM ||
      args[1]->val_int() != 1)
    return false;

  const auto width = static_cast<size_t>(args[2]->val_int());
  Field *field = down_cast<Item_field *>(args[0])->field;
  if (!field || !width || width > sizeof(uint64_t) ||
      (field->real_type() != MYSQL_TYPE_STRING && field->real_type() != MYSQL_TYPE_VARCHAR))
    return false;

  const auto *cs = field->charset();
  if (cs->mbmaxlen != 1 || !(cs->state & MY_CS_BINSORT) || cs != in->compare_collation() ||
      cs != prefix->collation.collation)
    return false;

  uint64_t literals[max_literals]{};
  const size_t count = in->argument_count() - 1;
  for (size_t i = 0; i < count; ++i) {
    Item *arg = in->arguments()[i + 1];
    if (arg->type() != Item::STRING_ITEM) return false;

    String buffer;
    const auto *value = arg->val_str(&buffer);
    if (!value || value->length() != width || value->ptr()[width - 1] == ' ' || !my_charset_same(cs, value->charset()))
      return false;

    std::memcpy(&literals[i], value->ptr(), width);
  }

  auto dictionary = source->Dictionary(field);
  if (!dictionary) return false;

  for (const auto &column : chunks) {
    if (!column.valid() || column.source_field() != field || column.width() != sizeof(uint32_t)) continue;

    output.clear();
    if (!Utils::Reserve(output, rows)) return false;
    for (size_t i = 0; i < rows; ++i) {
      const auto row = input.empty() ? i : input[i];
      if (column.nullable_fast(row)) continue;

      uint32_t code;
      std::memcpy(&code, column.data_fast(row), sizeof(code));
      const auto text = dictionary->get_view(code);
      if (!text.data()) return false;  // Compressed entry needs the ordinary decoder.
      if (text.size() < width) continue;

      uint64_t key{0};
      std::memcpy(&key, text.data(), width);
      if (std::find(literals, literals + count, key) != literals + count) output.push_back(row);
    }
    RAPID_COUNT(query_dictionary_predicate_rows_total, rows);
    return true;
  }
  return false;
}
}  // namespace

bool VectorizedFilterIterator::EvaluateDictionaryPredicateBatch(const std::pmr::vector<ColumnChunk> &chunks,
                                                                size_t rows) {
  const auto evaluate_residual = [&](Item *residual) {
    const size_t candidates = m_selection.size();
    size_t kept{0};
    for (uint32_t row : m_selection) {
      if (MaterializeConditionRow(chunks, row)) {
        AllocationError("Rapid dictionary predicate could not restore residual fields");
        return false;
      }

      const bool matched = residual->val_bool() && !residual->null_value;
      if (thd()->is_error()) return false;

      if (matched) m_selection[kept++] = row;
    }

    m_selection.resize(kept);
    m_stats.scalar_fallback_rows += candidates;
    RAPID_COUNT(query_scalar_expression_rows_total, candidates);
    return true;
  };

  if (!m_dictionary_predicate) {
    if (!m_condition || !m_batch_source || m_condition->is_non_deterministic()) return false;
    const auto select_prefix = [&](Item *item) {
      return SelectDictionaryPrefixes(item, m_batch_source, chunks, rows, m_input_selection, m_selection);
    };
    if (m_condition->type() != Item::COND_ITEM) return select_prefix(m_condition);
    auto *cond = down_cast<Item_cond *>(m_condition);
    if (cond->functype() != Item_func::COND_AND_FUNC) return false;
    for (Item &child : *cond->argument_list()) {
      if (!select_prefix(&child)) continue;
      // The dictionary already proved this conjunct for every selected row.
      // A single remaining term can be evaluated without rebuilding the AND.
      if (cond->argument_list()->elements == 2) {
        for (Item &other : *cond->argument_list()) {
          if (&other != &child) return evaluate_residual(&other);
        }
      }
      return evaluate_residual(m_condition);
    }
    return false;
  }

  const ColumnChunk *column{nullptr};
  for (const auto &chunk : chunks) {
    if (chunk.valid() && chunk.source_field() == m_dictionary_field) column = &chunk;
  }

  if (!column || column->width() != sizeof(uint32_t)) return false;

  if (!m_dictionary_cache) m_dictionary_cache = Dictionary(m_dictionary_field);
  const auto &dictionary = m_dictionary_cache;
  if (!dictionary) return false;

  auto *predicate = static_cast<Imcs::Simple_Predicate *>(m_dictionary_predicate.get());
  std::shared_ptr<const std::vector<uint8_t>> mask;
  const size_t max_mask_entries = m_filter_invocations > 1 ? (size_t{1} << 20) : (size_t{1} << 16);
  if (dictionary->size() <= max_mask_entries) {
    const uint64_t generation = dictionary->generation();
    if (m_dictionary_mask_source != dictionary || m_dictionary_mask_generation != generation) {
      m_dictionary_mask = predicate->dictionary_mask(dictionary, max_mask_entries);
      m_dictionary_mask_source = dictionary;
      m_dictionary_mask_generation = generation;
    }

    mask = m_dictionary_mask;
  }

  m_selection.clear();
  if (!ShannonBase::Utils::Reserve(m_selection, rows)) {
    AllocationError("Rapid dictionary predicate selection allocation failed");
    return false;
  }

  size_t masked{0}, scalar{0};
  for (size_t logical = 0; logical < rows; ++logical) {
    const size_t row = m_input_selection.empty() ? logical : m_input_selection[logical];
    if (column->nullable_fast(row)) continue;

    uint32_t id;
    std::memcpy(&id, column->data_fast(row), sizeof(id));
    bool matched;
    if (mask && id < mask->size()) {
      ++masked;
      matched = (*mask)[id];
    } else {
      ++scalar;
      const auto value = DecodeDictionaryValue(*dictionary, id, m_condition_decode, m_condition_decode.size());
      if (!value.data()) {
        AllocationError("Rapid dictionary predicate could not decode a value");
        return false;
      }
      matched = predicate->evaluate(reinterpret_cast<const uchar *>(value.data()), value.size()) ==
                Imcs::TruthValue::TRUE_VALUE;
    }

    if (matched) m_selection.push_back(row);
  }

  if (predicate->has_mysql_like()) {
    RAPID_COUNT(query_like_mask_rows_total, masked);
    RAPID_COUNT(query_like_scalar_rows_total, scalar);
    RAPID_COUNT(query_vectorized_like_rows_total, rows);
  } else {
    RAPID_COUNT(query_dictionary_predicate_rows_total, masked);
  }

  return !m_dictionary_residual || evaluate_residual(m_condition);
}

void VectorizedFilterIterator::CompileSimplePredicate() {
  m_simple_predicate = SimplePredicate{};
  if (m_condition == nullptr || m_condition->type() != Item::FUNC_ITEM) return;

  auto *func = down_cast<Item_func *>(m_condition);
  if (func->functype() == Item_func::BETWEEN && func->argument_count() == 3) {
    auto *between = down_cast<Item_func_between *>(func);
    Item *arg = func->arguments()[0]->real_item();
    if (between->negated || arg->type() != Item::FIELD_ITEM) return;

    Field *field = down_cast<Item_field *>(arg)->field;
    if (!field || field->real_type() != MYSQL_TYPE_NEWDATE || field->pack_length() != 3) return;

    // Only exact DATE constants can use the packed calendar ordering.
    // Preserve MySQL coercions, warnings and correlated bounds otherwise.
    uint32_t bounds[2];
    for (size_t i = 0; i < 2; ++i) {
      Item *bound = func->arguments()[i + 1];
      if (!bound->const_item() || bound->data_type() != MYSQL_TYPE_DATE) return;

      MYSQL_TIME date;
      if (bound->get_date(&date, 0) || bound->null_value || thd()->is_error()) return;

      uchar packed[3] = {0};
      my_date_to_binary(&date, packed);
      bounds[i] = uint3korr(packed);
    }
    m_simple_predicate.op = SimplePredicateOp::DATE_BETWEEN;
    m_simple_predicate.field = field;
    m_simple_predicate.integer_constant = bounds[0];
    m_simple_predicate.upper_date = bounds[1];
    m_simple_predicate.valid = true;
    return;
  }

  if (func->argument_count() != 2) return;

  SimplePredicateOp op{SimplePredicateOp::NONE};
  switch (func->functype()) {
    case Item_func::EQ_FUNC:
      op = SimplePredicateOp::EQ;
      break;
    case Item_func::NE_FUNC:
      op = SimplePredicateOp::NE;
      break;
    case Item_func::LT_FUNC:
      op = SimplePredicateOp::LT;
      break;
    case Item_func::LE_FUNC:
      op = SimplePredicateOp::LE;
      break;
    case Item_func::GT_FUNC:
      op = SimplePredicateOp::GT;
      break;
    case Item_func::GE_FUNC:
      op = SimplePredicateOp::GE;
      break;
    default:
      return;
  }

  Item *left = func->arguments()[0]->real_item();
  Item *right = func->arguments()[1]->real_item();
  Item_field *field_item{nullptr};
  Item *constant{nullptr};
  bool reversed{false};
  if (left->type() == Item::FIELD_ITEM && right->const_item()) {
    field_item = down_cast<Item_field *>(left);
    constant = right;
  } else if (right->type() == Item::FIELD_ITEM && left->const_item()) {
    field_item = down_cast<Item_field *>(right);
    constant = left;
    reversed = true;
  } else {
    return;
  }

  Field *field = field_item->field;
  if (field == nullptr || field->is_unsigned()) return;

  if (field->type() != MYSQL_TYPE_LONG && field->type() != MYSQL_TYPE_LONGLONG) return;

  // Do not guess MySQL coercion for string/decimal/temporal constants. Those
  // stay on Item::val_int() row semantics; the fast kernel is intentionally
  // limited to an integer field compared with an integer constant.
  switch (constant->data_type()) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG:
    case MYSQL_TYPE_YEAR:
      break;
    default:
      return;
  }

  const longlong constant_value = constant->val_int();
  if (constant->null_value || constant->unsigned_flag || thd()->is_error()) return;

  if (reversed) {
    switch (op) {
      case SimplePredicateOp::LT:
        op = SimplePredicateOp::GT;
        break;
      case SimplePredicateOp::LE:
        op = SimplePredicateOp::GE;
        break;
      case SimplePredicateOp::GT:
        op = SimplePredicateOp::LT;
        break;
      case SimplePredicateOp::GE:
        op = SimplePredicateOp::LE;
        break;
      default:
        break;
    }
  }

  m_simple_predicate.op = op;
  m_simple_predicate.field = field;
  m_simple_predicate.integer_constant = constant_value;
  m_simple_predicate.valid = true;
}

bool VectorizedFilterIterator::EvaluateSimplePredicateBatch(const std::pmr::vector<ColumnChunk> &chunks, size_t rows) {
  if (!m_simple_predicate.valid || m_simple_predicate.chunk_idx >= chunks.size()) return false;

  const ColumnChunk &chunk = chunks[m_simple_predicate.chunk_idx];
  if (!chunk.valid() || rows > chunk.size()) return false;

  m_selection.clear();
  if (!ShannonBase::Utils::Reserve(m_selection, rows) || !ShannonBase::Utils::Reserve(m_simd_selection, rows)) {
    AllocationError("Rapid filter selection allocation failed");
    return false;
  }

  Utils::SIMD::CompareOp op;
  switch (m_simple_predicate.op) {
    case SimplePredicateOp::DATE_BETWEEN: {
      if (chunk.width() != 3 || chunk.source_field() != m_simple_predicate.field) return false;

      for (size_t i = 0; i < rows; ++i) {
        const size_t row = m_input_selection.empty() ? i : m_input_selection[i];
        if (chunk.nullable_fast(row)) continue;

        const uint32_t date = uint3korr(chunk.data_fast(row));
        if (date >= m_simple_predicate.integer_constant && date <= m_simple_predicate.upper_date)
          m_selection.push_back(row);
      }
      m_stats.expression_batch_rows += rows;
      RAPID_COUNT(query_vectorized_expression_rows_total, rows);
      return true;
    }
    case SimplePredicateOp::EQ:
      op = Utils::SIMD::CompareOp::EQ;
      break;
    case SimplePredicateOp::NE:
      op = Utils::SIMD::CompareOp::NE;
      break;
    case SimplePredicateOp::LT:
      op = Utils::SIMD::CompareOp::LT;
      break;
    case SimplePredicateOp::LE:
      op = Utils::SIMD::CompareOp::LE;
      break;
    case SimplePredicateOp::GT:
      op = Utils::SIMD::CompareOp::GT;
      break;
    case SimplePredicateOp::GE:
      op = Utils::SIMD::CompareOp::GE;
      break;
    default:
      return false;
  }

  if (!m_input_selection.empty()) {
    const bool int32 = m_simple_predicate.field->type() == MYSQL_TYPE_LONG && chunk.width() == sizeof(int32_t);
    const bool int64 = m_simple_predicate.field->type() == MYSQL_TYPE_LONGLONG && chunk.width() == sizeof(int64_t);
    if (!int32 && !int64) return false;

    for (uint32_t physical : m_input_selection) {
      if (chunk.nullable_fast(physical)) continue;

      int64_t value;
      if (int32) {
        int32_t raw;
        std::memcpy(&raw, chunk.data_fast(physical), sizeof(raw));
        value = raw;
      } else
        std::memcpy(&value, chunk.data_fast(physical), sizeof(value));
      if (Utils::SIMD::compare_scalar<int64_t>(value, m_simple_predicate.integer_constant, op))
        m_selection.push_back(physical);
    }

    m_stats.scalar_fallback_rows += rows;
    return true;
  }

  if (m_simple_predicate.field->type() == MYSQL_TYPE_LONG && chunk.width() == sizeof(int32_t)) {
    if (m_simple_predicate.integer_constant < std::numeric_limits<int32_t>::min() ||
        m_simple_predicate.integer_constant > std::numeric_limits<int32_t>::max())
      return false;

    m_simd_selection.clear();
    const auto *data = reinterpret_cast<const int32_t *>(chunk.data_fast(0));
    Kernels::FilterCompareInt32(data, chunk.get_null_mask()->data, rows,
                                static_cast<int32_t>(m_simple_predicate.integer_constant), op, m_simd_selection);
    if (!ShannonBase::Utils::Reserve(m_selection, m_simd_selection.size())) return false;

    for (size_t row : m_simd_selection) m_selection.push_back(static_cast<uint32_t>(row));
  } else if (m_simple_predicate.field->type() == MYSQL_TYPE_LONGLONG && chunk.width() == sizeof(int64_t)) {
    m_simd_selection.clear();
    const auto *data = reinterpret_cast<const int64_t *>(chunk.data_fast(0));
    Kernels::FilterCompareInt64(data, chunk.get_null_mask()->data, rows,
                                static_cast<int64_t>(m_simple_predicate.integer_constant), op, m_simd_selection);
    if (!ShannonBase::Utils::Reserve(m_selection, m_simd_selection.size())) return false;

    for (size_t row : m_simd_selection) m_selection.push_back(static_cast<uint32_t>(row));
  } else {
    return false;
  }

  if (Kernels::CompareUsesSimd(m_simple_predicate.field->type() == MYSQL_TYPE_LONG, op))
    m_stats.simd_rows += rows;
  else
    m_stats.scalar_fallback_rows += rows;
  return true;
}

bool VectorizedFilterIterator::FilterSource::Compile(Item *condition) {
  if (!condition || condition->is_non_deterministic()) return false;

  if (condition->type() == Item::COND_ITEM &&
      down_cast<Item_cond *>(condition)->functype() == Item_func::COND_AND_FUNC) {
    for (Item &part : *down_cast<Item_cond *>(condition)->argument_list()) {
      if (!Compile(&part)) return false;
    }

    return true;
  }
  programs.emplace_back(programs.get_allocator().resource());
  return programs.back().Compile(condition);
}

bool VectorizedFilterIterator::PushJoinKeysToScan(Parallel::ParallelSource *source, Field *key,
                                                  const RuntimeJoinKeySet &keys) {
  // Storage predicate pushdown can remove the filter entirely. The scan
  // already applies those predicates before gathering the selected rows.
  if (auto *scan = dynamic_cast<Parallel::TableScanSource *>(source)) return scan->SetJoinKeys(key, keys, {});

  auto *filter = dynamic_cast<FilterSource *>(source);
  if (!filter || filter->programs.size() != 2) return false;

  VectorizedExpression::DateRange range;
  if (!filter->programs[0].GetDateRange(filter->programs[1], &range)) return false;

  auto *scan = dynamic_cast<Parallel::TableScanSource *>(filter->child.get());
  return scan && scan->SetJoinKeys(key, keys, range);
}

size_t VectorizedFilterIterator::FilterSource::MaxThreads() const { return child->MaxThreads(); }

void VectorizedFilterIterator::FilterSource::CommitStats() { child->CommitStats(); }

size_t VectorizedFilterIterator::FilterSource::LocalStateBytes() const {
  size_t bytes = child->LocalStateBytes() + 64 * 1024;
  for (const auto &program : programs) bytes += program.row_bytes() * 1024 + 4096;
  return bytes;
}

class VectorizedFilterIterator::FilterSource::LocalState final : public Parallel::LocalSourceState {
 public:
  friend class VectorizedFilterIterator::FilterSource;

  explicit LocalState(ResMgmt::BoundedMemoryResource *memory) : m_expressions(memory), m_kept(memory) {}

  Parallel::ParallelResultType GetData(Parallel::ExecutionContext &context, DataChunk &chunk) override {
    if (context.Cancelled()) return Parallel::ParallelResultType::kFinished;

    for (;;) {
      if (context.Cancelled()) return Parallel::ParallelResultType::kFinished;

      const Parallel::ParallelResultType result = m_child->GetData(context, chunk);
      if (result != Parallel::ParallelResultType::kHaveMoreOutput) return result;

      const size_t count = chunk.selection.empty() ? chunk.rows : chunk.selection.size();
      m_kept.clear();
      if ((m_expressions.size() == 1 &&
           m_expressions[0].SelectDateComparison(chunk.columns, count, chunk.selection, m_kept)) ||
          (m_expressions.size() == 2 &&
           m_expressions[0].SelectDateRange(m_expressions[1], chunk.columns, count, chunk.selection, m_kept))) {
        if (m_kept.empty()) continue;
        chunk.selection.swap(m_kept);
        return Parallel::ParallelResultType::kHaveMoreOutput;
      }
      for (auto &expression : m_expressions) {
        if (!expression.Evaluate(chunk.columns, count, &chunk.selection)) {
          context.RequestSerialRetry();
          return Parallel::ParallelResultType::kFinished;
        }
      }

      m_kept.clear();
      for (size_t i = 0; i < count; ++i) {
        bool matches{true};
        for (const auto &expression : m_expressions) matches &= expression.Matches(i);
        if (matches) m_kept.push_back(chunk.selection.empty() ? i : chunk.selection[i]);
      }
      // An all-rejected batch is not output; pull the next child batch.
      if (m_kept.empty()) continue;

      chunk.selection.swap(m_kept);
      return Parallel::ParallelResultType::kHaveMoreOutput;
    }
  }

 private:
  std::pmr::vector<VectorizedExpression> m_expressions;
  std::pmr::vector<uint32_t> m_kept;
  std::unique_ptr<Parallel::LocalSourceState> m_child;
};

std::unique_ptr<Parallel::LocalSourceState> VectorizedFilterIterator::FilterSource::CreateLocalState(
    Parallel::ExecutionContext &context) {
  auto state = std::make_unique<LocalState>(context.memory);
  for (const auto &program : programs) {
    state->m_expressions.emplace_back(context.memory);
    if (!state->m_expressions.back().CopyProgram(program)) {
      context.Fail();
      return nullptr;
    }
  }

  state->m_child = child->CreateLocalState(context);
  if (!state->m_child) {
    if (context.Ok()) context.Fail();
    return nullptr;
  }

  return state;
}

std::unique_ptr<Parallel::ParallelSource> VectorizedFilterIterator::CreateParallelSource(
    ResMgmt::BoundedMemoryResource *memory, const std::pmr::vector<Field *> &fields) {
  if (!m_batch_source || !m_batch_source->ParallelSource() || m_stats.rows_in != 0 || m_lookahead_count != 0) return {};
  for (auto *field : m_condition_fields) {
    if (std::find(fields.begin(), fields.end(), field) == fields.end()) return {};
  }

  auto source = std::make_unique<FilterSource>(memory);
  if (!source->Compile(m_condition)) return {};
  source->fields.assign(fields.begin(), fields.end());
  source->child = m_batch_source->CreateParallelSource(memory, fields);
  return source->child ? std::move(source) : nullptr;
}

bool VectorizedFilterIterator::Init() {
  if (m_filter_invocations < 2) ++m_filter_invocations;
  m_cardinality.Reset();
  m_replayed_row = false;
  DBUG_EXECUTE_IF("rapid_iterator_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid iterator allocation failure");
    return true;
  });

  // Buffered rows and scratch buffers never survive an execution.
  m_lookahead_start = 0;
  m_lookahead_count = 0;
  for (ColumnChunk &chunk : m_lookahead_chunks) chunk.clear();
  m_condition_chunk_map.clear();
  m_selection.clear();
  m_input_selection.clear();
  m_batch_nulls.clear();
  m_lookahead_nulls.clear();
  m_simd_selection.clear();

  m_stats = VectorizedOperatorStats{};
  // A re-Init must not inherit the previous execution's two-phase decision.
  m_late_input_rows = 0;
  m_late_kept_rows = 0;
  m_late_width = 0;
  m_late_dictionary_columns = 0;
  m_late_decided = false;
  m_late_disabled = false;

  if (m_source->Init()) return true;

  m_batch_source = dynamic_cast<BatchReadable *>(m_source.get());
  if (m_batch_source == nullptr) m_batch_source = dynamic_cast<BatchReadable *>(m_source->real_iterator());
  // Implementing BatchReadable does not mean this execution can serve a batch.
  if (m_batch_source != nullptr && !m_batch_source->SupportsBatchRead()) m_batch_source = nullptr;
  // A nested-loop inner filter is Init()ed once per outer row. Its condition,
  // fields and dictionary source do not change, so compile them only once.
  const bool cacheable = m_condition == nullptr || !m_condition->is_non_deterministic();
  const bool need_compile =
      !cacheable || !m_condition_compiled || m_compiled_condition != m_condition || m_compiled_source != m_batch_source;
  if (need_compile) {
    if (m_batch_source && (!m_reservation || CollectConditionFields()))
      return AllocationError("Rapid filter condition fields allocation failed");

    // Pick the cheapest predicate evaluator this condition allows.
    m_dictionary_predicate.reset();
    m_dictionary_field = nullptr;
    m_dictionary_mask.reset();
    m_dictionary_mask_source.reset();
    m_dictionary_mask_generation = 0;
    m_dictionary_residual = false;
    if (m_condition && !m_condition->is_non_deterministic()) {
      CompileDictionaryPredicate(m_condition, true);
      CompileDictionaryPredicate(m_condition, false);
    }

    CompileSimplePredicate();
    m_expression.Compile(m_simple_predicate.valid ? nullptr : m_condition);
    m_condition_compiled = cacheable;
    m_compiled_condition = m_condition;
    m_compiled_source = m_batch_source;
    m_dictionary_cache = (m_dictionary_predicate && m_batch_source) ? Dictionary(m_dictionary_field) : nullptr;
  }

  return false;
}

// Materializes one chunk value into its Field: a dictionary code or a packed image.
bool VectorizedFilterIterator::StoreChunkValue(Field *field, const ColumnChunk &chunk, size_t row, bool pack_image,
                                               Compress::Dictionary *dictionary) {
  if (dictionary) {
    uint32_t code;
    std::memcpy(&code, chunk.data_fast(row), sizeof(code));
    const auto decoded = DecodeDictionaryValue(*dictionary, code, m_condition_decode, field->pack_length());
    if (!decoded.data()) return false;

    Utils::ColumnMapGuard write_guard(field->table, Utils::ColumnMapGuard::TYPE::WRITE);
    return field->store(decoded.data(), decoded.size(), field->charset()) == TYPE_OK;
  }

  if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(field) != 0)
    return Utils::Decimal::StoreSlotToField(field, chunk.data_fast(row), chunk.width());

  if (pack_image) {
    field->pack(const_cast<uchar *>(field->data_ptr()), chunk.data_fast(row), chunk.width());
  } else {
    std::memcpy(field->field_ptr(), chunk.data_fast(row), chunk.width());
  }

  return true;
}

int VectorizedFilterIterator::Read() {
  if (m_lookahead_count) {
    const size_t row = m_lookahead_start;
    const uint64_t flags = m_lookahead_nulls[row];
    for (size_t bit = 0; bit < m_null_tables.size(); ++bit) {
      m_null_tables[bit]->set_found_row();
      if (flags & (uint64_t{1} << bit)) m_null_tables[bit]->set_null_row();
    }

    for (const auto &chunk : m_lookahead_chunks) {
      if (!chunk.valid()) continue;

      Field *field = chunk.source_field();
      if (field->table->has_null_row()) continue;

      if (chunk.nullable_fast(row)) {
        field->set_null();
        continue;
      }

      field->set_notnull();
      if (!StoreChunkValue(field, chunk, row, false, Dictionary(field).get()))
        return AllocationError("Rapid filter could not decode its replay row");
    }

    ++m_lookahead_start;
    --m_lookahead_count;
    m_replayed_row = true;
    return 0;
  }

  m_replayed_row = false;
  for (;;) {
    const int result = m_source->Read();
    if (result != 0) {
      if (result == -1) m_cardinality.Finish(thd(), "filter", m_stats.rows_out);
      return result;
    }

    ++m_stats.rows_in;
    if (m_condition == nullptr) {
      ++m_stats.rows_out;
      return 0;
    }

    const bool matched = m_condition->val_int() != 0;
    if (thd()->is_error()) return 1;

    if (matched && !m_condition->null_value) {
      ++m_stats.rows_out;
      return 0;
    }

    m_source->UnlockRow();
  }
}

void VectorizedFilterIterator::SetNullRowFlag(bool is_null_row) { m_source->SetNullRowFlag(is_null_row); }

void VectorizedFilterIterator::StartPSIBatchMode() { m_source->StartPSIBatchMode(); }

void VectorizedFilterIterator::EndPSIBatchModeIfStarted() { m_source->EndPSIBatchModeIfStarted(); }

void VectorizedFilterIterator::UnlockRow() {
  if (!m_replayed_row) m_source->UnlockRow();
}

bool VectorizedFilterIterator::BuildConditionChunkMap(const std::pmr::vector<ColumnChunk> &chunks) {
  m_condition_chunk_map.clear();
  if (!ShannonBase::Utils::Reserve(m_condition_chunk_map, m_condition_fields.size())) {
    AllocationError("Rapid filter condition map allocation failed");
    return false;
  }

  for (Field *field : m_condition_fields) {
    size_t found = std::numeric_limits<size_t>::max();
    for (size_t idx = 0; idx < chunks.size(); ++idx) {
      if (!chunks[idx].valid()) continue;

      if (chunks[idx].table() == field->table && chunks[idx].field_index() == field->field_index()) {
        found = idx;
        break;
      }
    }

    if (found == std::numeric_limits<size_t>::max()) {
      // A parameter from the outer side remains bound in its TABLE buffer.
      // A missing column of a local table is a projection mismatch, not a parameter.
      bool local{false};
      for (const auto &chunk : chunks) local |= chunk.valid() && chunk.table() == field->table;
      if (local) return false;

      m_condition_chunk_map.push_back({found, nullptr});
      continue;
    }

    if (Utils::Util::is_off_page(field)) return false;

    auto dictionary = Dictionary(field);
    if (dictionary) {
      if (!ShannonBase::Utils::Reserve(m_condition_decode, field->pack_length())) {
        AllocationError("Rapid filter dictionary decode allocation failed");
        return false;
      }

      if (m_condition_decode.size() < field->pack_length()) m_condition_decode.resize(field->pack_length());
    } else if (chunks[found].width() != Utils::Util::normalized_length(field))
      return false;

    m_condition_chunk_map.push_back({found, std::move(dictionary)});
    if (m_simple_predicate.valid && m_simple_predicate.field == field) m_simple_predicate.chunk_idx = found;
  }

  return true;
}

bool VectorizedFilterIterator::MaterializeConditionRow(const std::pmr::vector<ColumnChunk> &chunks, size_t row) {
  if (m_condition_chunk_map.size() != m_condition_fields.size()) return true;
  // A NULL from an outer join may belong to a NOT NULL marker column. Such
  // fields have no null bit; restore the table-level flag, just as the join's
  // scalar row materializer does. Clear it before materializing each new row.
  for (size_t i = 0; i < m_condition_fields.size(); ++i) {
    if (m_condition_chunk_map[i].index != std::numeric_limits<size_t>::max())
      m_condition_fields[i]->table->reset_null_row();
  }

  for (size_t i = 0; i < m_condition_fields.size(); ++i) {
    Field *field = m_condition_fields[i];
    if (m_condition_chunk_map[i].index == std::numeric_limits<size_t>::max()) continue;

    const ColumnChunk &chunk = chunks[m_condition_chunk_map[i].index];
    if (row >= chunk.size()) return true;

    if (chunk.nullable_fast(row)) {
      if (field->is_nullable())
        field->set_null();
      else
        field->table->set_null_row();
      continue;
    }

    field->set_notnull();
    if (!StoreChunkValue(field, chunk, row, true, m_condition_chunk_map[i].dictionary.get())) return true;

    m_stats.bytes_copied += chunk.width();
  }

  ++m_stats.row_materializations;
  return false;
}

bool VectorizedFilterIterator::DrainLookahead(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity,
                                              size_t *rows_read) {
  if (rows_read == nullptr || m_lookahead_count == 0) return false;

  const size_t count = std::min(capacity, m_lookahead_count);
  if (col_chunks.size() != m_lookahead_chunks.size() || !ShannonBase::Utils::Reserve(m_batch_nulls, count))
    return false;

  for (size_t col = 0; col < col_chunks.size(); ++col) {
    if (!col_chunks[col].valid()) continue;

    const ColumnChunk &source = m_lookahead_chunks[col];
    if (!source.valid()) return false;

    for (size_t row = 0; row < count; ++row) {
      if (!col_chunks[col].append_from(source, m_lookahead_start + row)) return false;

      if (!source.nullable_fast(m_lookahead_start + row)) m_stats.bytes_copied += source.width();
    }
  }

  if (!ShannonBase::Utils::Reserve(m_batch_nulls, count)) return false;

  m_batch_nulls.assign(m_lookahead_nulls.begin() + m_lookahead_start,
                       m_lookahead_nulls.begin() + m_lookahead_start + count);
  m_lookahead_start += count;
  m_lookahead_count -= count;
  if (m_lookahead_count == 0) {
    m_lookahead_start = 0;
    for (ColumnChunk &chunk : m_lookahead_chunks) chunk.clear();
  }

  *rows_read = count;
  return true;
}

// Row fallback for ReadBatch(): re-materializes each surviving row into the caller's chunks.
int VectorizedFilterIterator::ReadBatchViaRows(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity,
                                               size_t &rows_read) {
  rows_read = 0;
  while (rows_read < capacity) {
    const int result = Read();
    if (result != 0) return result == -1 ? HA_ERR_END_OF_FILE : result;

    for (ColumnChunk &chunk : col_chunks) {
      if (!chunk.valid()) continue;

      Field *field = chunk.source_field();
      if (field == nullptr) return 1;

      const bool is_null = field->is_null();
      if (is_null) {
        if (!chunk.add(nullptr, 0, true)) return 1;
      } else if (chunk.holds_native_slots() && Utils::Decimal::WidthForField(field) != 0) {
        uchar slot[16];
        if (!Utils::Decimal::EncodeFieldImageToSlot(field, field->field_ptr(), field->pack_length(), slot) ||
            !chunk.add(slot, Utils::Decimal::WidthForField(field), false))
          return 1;
      } else if (!chunk.add(field->field_ptr(), field->pack_length(), false))
        return 1;

      if (!is_null) m_stats.bytes_copied += chunk.width();
    }

    uint64_t flags{0};
    for (size_t bit = 0; bit < m_null_tables.size(); ++bit) {
      if (m_null_tables[bit]->has_null_row()) flags |= uint64_t{1} << bit;
    }

    m_batch_nulls.push_back(flags);
    ++rows_read;
  }

  return 0;
}

bool VectorizedFilterIterator::BatchNullRow(TABLE *table, size_t row) const {
  for (size_t bit = 0; bit < m_null_tables.size(); ++bit) {
    if (m_null_tables[bit] == table) return row < m_batch_nulls.size() && (m_batch_nulls[row] & (uint64_t{1} << bit));
  }

  return false;
}

int VectorizedFilterIterator::ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  std::pmr::vector<uint32_t> selection(&m_memory);
  const int result = ReadSelectedBatch(chunks, capacity, rows, selection);
  if (result != 0 && result != HA_ERR_END_OF_FILE) return result;

  if (!selection.empty()) {
    if (!ShannonBase::Utils::Reserve(m_selection, selection.size())) return 1;

    m_selection.assign(selection.begin(), selection.end());
    for (auto &chunk : chunks) {
      if (!chunk.valid()) continue;

      size_t bytes{0};
      if (!chunk.gather_in_place(m_selection, &bytes)) return 1;

      m_stats.bytes_copied += bytes;
    }
  }

  return result;
}

int VectorizedFilterIterator::ReadSelectedBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows,
                                                std::pmr::vector<uint32_t> &selection) {
  const int result = ReadSelectedBatchImpl(chunks, capacity, rows, selection);
  if (result != 0 && result != HA_ERR_END_OF_FILE && !thd()->is_error() && !thd()->killed)
    AllocationError("Rapid filter could not preserve its batch input or predicate");
  return result;
}

namespace {
// Rows to observe before deciding whether the two-phase read pays off at all.
// The size of the columns the first pass skips is measured over this sample and
// turned into a break-even survival rate in ReadSelectedBatchImpl().
constexpr size_t kLateDecisionRows{8192};
}  // namespace

bool VectorizedFilterIterator::HasDeferredColumn(const std::pmr::vector<ColumnChunk> &chunks) const {
  for (const auto &chunk : chunks) {
    Field *field = chunk.source_field();
    if (field == nullptr) continue;

    if (std::find(m_condition_fields.begin(), m_condition_fields.end(), field) != m_condition_fields.end()) continue;

    return true;
  }

  return false;
}

size_t VectorizedFilterIterator::DeferredBytesPerRow(const std::pmr::vector<ColumnChunk> &chunks) {
  size_t bytes{0};
  m_late_dictionary_columns = 0;
  for (const auto &chunk : chunks) {
    if (!chunk.valid()) continue;

    Field *field = chunk.source_field();
    if (field == nullptr) continue;

    if (std::find(m_condition_fields.begin(), m_condition_fields.end(), field) != m_condition_fields.end()) continue;
    // Walk what the scan actually moves, not what the column declares. A
    // dictionary-encoded column arrives as a 4-byte code, so deferring it saves
    // the code instead of the value.
    bytes += chunk.width();
    if (chunk.width() == sizeof(uint32_t) && m_batch_source != nullptr && m_batch_source->Dictionary(field) != nullptr)
      ++m_late_dictionary_columns;
  }

  return bytes;
}

int VectorizedFilterIterator::ReadSelectedBatchImpl(std::pmr::vector<ColumnChunk> &col_chunks, size_t capacity,
                                                    size_t &rows_read, std::pmr::vector<uint32_t> &selection) {
  selection.clear();
  rows_read = 0;
  if (capacity == 0) return 0;

  // Bound the batch by the row width so the predicate shapes always fit.
  size_t width = 4 * sizeof(uint64_t);
  width += m_expression.row_bytes();
  for (const auto &chunk : col_chunks) {
    if (chunk.valid()) width += chunk.width() + 1;
  }

  m_batch_capacity = SelectBatchRows(width, m_reservation.bytes(), 4);
  if (m_batch_capacity == 0) return AllocationError("Rapid filter batch exceeds its memory budget");

  capacity = std::min(capacity, m_batch_capacity);
  m_replayed_row = true;
  m_batch_nulls.clear();
  m_null_tables.clear();

  // The tables whose null-row flags travel with each output row.
  if (!ShannonBase::Utils::Reserve(m_null_tables, std::min<size_t>(64, col_chunks.size())) ||
      !ShannonBase::Utils::Reserve(m_batch_nulls, capacity))
    return 1;

  for (const auto &chunk : col_chunks) {
    if (!chunk.valid()) continue;

    if (std::find(m_null_tables.begin(), m_null_tables.end(), chunk.table()) == m_null_tables.end()) {
      if (m_null_tables.size() == 64) return 1;

      m_null_tables.push_back(chunk.table());
    }
  }

  if (m_null_tables.size() > 64) return 1;

  if (capacity == 0) return 0;

  // Buffered rows from a previous batch come first.
  if (m_lookahead_count != 0) {
    if (!DrainLookahead(col_chunks, capacity, &rows_read)) return 1;

    ++m_stats.batches;
    return 0;
  }

  // Direct batch input needs every condition field present in the projection.
  const bool direct_batch = m_batch_source != nullptr && BuildConditionChunkMap(col_chunks);
  if (thd()->is_error()) return 1;

  if (!direct_batch) {
    const int result = ReadBatchViaRows(col_chunks, capacity, rows_read);
    if (rows_read != 0) ++m_stats.batches;
    return result;
  }

  for (;;) {
    for (ColumnChunk &chunk : col_chunks) chunk.clear();
    size_t input_rows{0};
    auto *scan = dynamic_cast<VectorizedTableScanIterator *>(m_batch_source);
    // Two-phase only pays when the predicate rejects most rows and the deferred
    // columns are wide enough to pay for a second pass. The scan cannot see
    // either, so the filter decides here rather than in SupportsLateMaterialization().
    bool late = scan && !m_late_disabled && scan->SupportsLateMaterialization() && HasDeferredColumn(col_chunks);
    m_input_selection.clear();

    // Read one batch, then validate the selection it reports.
    int result = late ? scan->ReadPredicateBatch(col_chunks, capacity, input_rows, m_condition_fields)
                      : m_batch_source->ReadSelectedBatch(col_chunks, capacity, input_rows, m_input_selection);
    // WRONG_COMMAND is a preflight rejection: neither the scan nor the cursor
    // has consumed input. Never retry an execution/completion error, or a
    // partially filled batch, since that would skip or duplicate rows.
    if (late && result == HA_ERR_WRONG_COMMAND && input_rows == 0 && !thd()->is_error() &&
        std::all_of(col_chunks.begin(), col_chunks.end(), [](const auto &chunk) { return chunk.empty(); })) {
      late = false;
      result = m_batch_source->ReadSelectedBatch(col_chunks, capacity, input_rows, m_input_selection);
      DEBUG_SYNC(thd(), "rapid_late_read_fallback");
    }
    if (result != 0 && result != HA_ERR_END_OF_FILE) return result;

    if (!m_input_selection.empty()) {
      if (m_input_selection.size() != input_rows) return 1;

      for (size_t row = 1; row < input_rows; ++row) {
        if (m_input_selection[row - 1] >= m_input_selection[row]) return 1;
      }
    }

    const size_t extent = m_input_selection.empty() ? input_rows : size_t(m_input_selection.back()) + 1;
    for (const auto &chunk : col_chunks) {
      if (chunk.failed() || (chunk.valid() && chunk.size() < extent &&
                             (!late || std::find(m_condition_fields.begin(), m_condition_fields.end(),
                                                 chunk.source_field()) != m_condition_fields.end())))
        return 1;
    }

    m_stats.rows_in += input_rows;
    ++m_stats.batches;

    // Predicate evaluation: dictionary mask, then SIMD compare, then expression,
    // then scalar row semantics as the last resort.
    bool used_vector_predicate = EvaluateDictionaryPredicateBatch(col_chunks, input_rows);
    if (thd()->is_error()) return 1;

    if (!used_vector_predicate) used_vector_predicate = EvaluateSimplePredicateBatch(col_chunks, input_rows);
    if (!used_vector_predicate && m_expression.Evaluate(col_chunks, input_rows, &m_input_selection)) {
      m_selection.clear();
      if (!ShannonBase::Utils::Reserve(m_selection, input_rows)) return 1;

      for (size_t row = 0; row < input_rows; ++row) {
        if (m_expression.Matches(row)) m_selection.push_back(m_input_selection.empty() ? row : m_input_selection[row]);
      }

      used_vector_predicate = true;
      m_stats.expression_batch_rows += input_rows;
      RAPID_COUNT(query_vectorized_expression_rows_total, input_rows);
    }

    if (thd()->is_error()) return 1;

    if (!used_vector_predicate) {
      RAPID_COUNT(query_scalar_expression_rows_total, input_rows);
      m_stats.scalar_fallback_rows += input_rows;
      m_selection.clear();
      if (!ShannonBase::Utils::Reserve(m_selection, input_rows)) return 1;

      for (size_t logical = 0; logical < input_rows; ++logical) {
        const size_t row = m_input_selection.empty() ? logical : m_input_selection[logical];
        if (MaterializeConditionRow(col_chunks, row)) return 1;

        const bool matched = m_condition == nullptr || (m_condition->val_int() != 0 && !m_condition->null_value);
        if (thd()->is_error()) return 1;

        if (matched) m_selection.push_back(static_cast<uint32_t>(row));
      }
    }

    if (late) {
      // A high survival rate makes the second pass a net loss, so decide once the
      // sample is wide enough and then hold the answer for the statement.
      if (m_late_width == 0) m_late_width = DeferredBytesPerRow(col_chunks);
      m_late_input_rows += input_rows;
      m_late_kept_rows += m_selection.size();
      if (!m_late_decided && m_late_input_rows >= kLateDecisionRows) {
        m_late_decided = true;
        if (m_late_width == 0) {
          // Nothing measurable was deferred (every projected column was a
          // dictionary code). Keep the conservative rule rather than decide on
          // a width of zero.
          m_late_disabled = m_late_kept_rows * 2 >= m_late_input_rows;
        } else {
          const uint64_t saved = static_cast<uint64_t>(m_late_width) * m_late_input_rows;
          const uint64_t extra = static_cast<uint64_t>(m_late_width + kLateSecondPassCost) * m_late_kept_rows;
          m_late_disabled = extra >= saved;
        }
      }

      m_cardinality.RecordDeferredRead(m_late_width, m_late_input_rows, m_late_kept_rows, m_late_decided,
                                       !m_late_disabled, m_late_dictionary_columns);
    }

    // Emit the surviving rows together with their null-row flags.
    if (!m_selection.empty()) {
      if (late && scan->CompleteProjection(col_chunks, m_selection)) return 1;

      if (!ShannonBase::Utils::Reserve(selection, m_selection.size())) return 1;

      selection.assign(m_selection.begin(), m_selection.end());
      for (uint32_t physical : m_selection) {
        const size_t logical = m_input_selection.empty()
                                   ? physical
                                   : std::lower_bound(m_input_selection.begin(), m_input_selection.end(), physical) -
                                         m_input_selection.begin();
        uint64_t flags{0};
        for (size_t bit = 0; bit < m_null_tables.size(); ++bit) {
          if (m_batch_source->BatchNullRow(m_null_tables[bit], logical)) flags |= uint64_t{1} << bit;
        }

        m_batch_nulls.push_back(flags);
      }

      rows_read = m_selection.size();
      m_stats.rows_out += rows_read;
      if (result == HA_ERR_END_OF_FILE) m_cardinality.Finish(thd(), "filter", m_stats.rows_out);
      return result;
    }

    if (result == HA_ERR_END_OF_FILE || input_rows == 0) {
      m_cardinality.Finish(thd(), "filter", m_stats.rows_out);
      return HA_ERR_END_OF_FILE;
    }
  }
}

bool VectorizedFilterIterator::PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from_row,
                                                 size_t total_rows) {
  if (from_row >= total_rows) return false;

  if (total_rows > m_batch_nulls.size()) return true;

  std::pmr::vector<uint64_t> flags(&m_memory);
  if (!ShannonBase::Utils::Reserve(flags, total_rows - from_row + m_lookahead_count))
    return AllocationError("Rapid filter lookahead flags allocation failed");

  flags.insert(flags.end(), m_batch_nulls.begin() + from_row, m_batch_nulls.begin() + total_rows);
  flags.insert(flags.end(), m_lookahead_nulls.begin() + m_lookahead_start,
               m_lookahead_nulls.begin() + m_lookahead_start + m_lookahead_count);
  if (PushbackBatchTailShared(chunks, from_row, total_rows, &m_lookahead_chunks, &m_lookahead_start, &m_lookahead_count,
                              &m_stats.bytes_copied, &m_memory))
    return true;

  m_lookahead_nulls = std::move(flags);
  m_cardinality.Invalidate();
  return false;
}
}  // namespace Executor
}  // namespace ShannonBase
