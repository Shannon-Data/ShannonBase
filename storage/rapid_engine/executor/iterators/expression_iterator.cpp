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
#include "storage/rapid_engine/executor/iterators/expression_iterator.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include "my_byteorder.h"
#include "my_time.h"
#include "sql/item_cmpfunc.h"
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
namespace {
// int128 holds 38 decimal digits exactly. Wider DECIMAL columns are accepted and
// the batches whose values do not fit are refused by DecodePackedToScaled().
constexpr unsigned kMaxExactPrecision{38};
bool Rescale(int128_t value, unsigned scale, int128_t *result) {
  while (scale--) {
    if (SHANNON_MUL_OVERFLOW(value, int128_t{10}, &value)) return false;
  }

  *result = value;
  return true;
}

constexpr uint8_t kUnknownCode = 2;
constexpr size_t kMaxCaseCodes = 1u << 16;

// A dictionary condition is evaluated once per code on the coordinator.
// logic is UNKNOWN_FUNC at the top level, or the enclosing condition's
// COND_AND_FUNC/COND_OR_FUNC for a term of that condition.
bool CaseCondition(Item *condition, Field **column, Item_func::Functype logic = Item_func::UNKNOWN_FUNC,
                   std::pmr::vector<uint8_t> *mask = nullptr, const Compress::Dictionary *dictionary = nullptr) {
  if (condition->type() == Item::COND_ITEM) {
    auto *logical = down_cast<Item_cond *>(condition);
    const auto type = logical->functype();
    if (logic != Item_func::UNKNOWN_FUNC || (type != Item_func::COND_AND_FUNC && type != Item_func::COND_OR_FUNC))
      return false;

    const bool conjunction = type == Item_func::COND_AND_FUNC;
    if (mask) std::fill(mask->begin(), mask->end(), conjunction);

    for (Item &term : *logical->argument_list()) {
      if (!CaseCondition(&term, column, type, mask, dictionary)) return false;
    }
    return true;
  }
  if (condition->type() != Item::FUNC_ITEM) return false;

  auto *cmp = dynamic_cast<Item_bool_func2 *>(condition);
  if (!cmp || cmp->argument_count() != 2) return false;
  switch (cmp->functype()) {
    case Item_func::LIKE_FUNC:
    case Item_func::EQ_FUNC:
    case Item_func::NE_FUNC:
    case Item_func::LT_FUNC:
    case Item_func::LE_FUNC:
    case Item_func::GT_FUNC:
    case Item_func::GE_FUNC:
      break;
    default:
      return false;
  }

  Item *lhs = cmp->arguments()[0]->real_item();
  Item *rhs = cmp->arguments()[1]->real_item();
  if (lhs->type() != Item::FIELD_ITEM) return false;

  Field *field = down_cast<Item_field *>(lhs)->field;
  if (!field || (*column && *column != field)) return false;
  *column = field;
  const auto *like = dynamic_cast<Item_func_like *>(cmp);
  if (like && (field->type() != MYSQL_TYPE_VARCHAR || !like->escape_is_evaluated())) return false;
  if (!like && cmp->compare_type() != STRING_RESULT)
    return !mask && (cmp->compare_type() == INT_RESULT || cmp->compare_type() == DECIMAL_RESULT) &&
           (rhs->type() == Item::INT_ITEM || rhs->type() == Item::DECIMAL_ITEM) &&
           (lhs->result_type() == INT_RESULT || lhs->result_type() == DECIMAL_RESULT) && !lhs->unsigned_flag &&
           !rhs->unsigned_flag;

  const auto *cs = field->charset();
  if ((field->type() != MYSQL_TYPE_STRING && field->type() != MYSQL_TYPE_VARCHAR) || rhs->type() != Item::STRING_ITEM ||
      cmp->compare_collation() != cs || (!like && rhs->collation.collation != cs) ||
      (!like && cmp->functype() != Item_func::EQ_FUNC && cmp->functype() != Item_func::NE_FUNC))
    return false;
  if (!mask) return true;

  String scratch;
  String *literal = like ? eval_string_arg(cs, rhs, &scratch) : rhs->val_str(&scratch);
  if (!literal) return false;
  for (size_t id = 1; id < mask->size(); ++id) {
    auto value = dictionary->get_view(id);
    if (!value.data()) {
      (*mask)[id] = kUnknownCode;
      continue;
    }

    if (field->type() == MYSQL_TYPE_STRING) value = value.substr(0, cs->cset->lengthsp(cs, value.data(), value.size()));

    bool match;
    if (like) {
      const int escape = like->escape();
      match =
          my_wildcmp(cs, value.data(), value.data() + value.size(), literal->ptr(), literal->ptr() + literal->length(),
                     escape, escape == '_' ? -1 : '_', escape == '%' ? -1 : '%') == 0;
    } else {
      const bool equal = cs->coll->strnncollsp(cs, reinterpret_cast<const uchar *>(value.data()), value.size(),
                                               reinterpret_cast<const uchar *>(literal->ptr()), literal->length()) == 0;
      match = equal == (cmp->functype() == Item_func::EQ_FUNC);
    }
    if (logic == Item_func::COND_AND_FUNC)
      (*mask)[id] &= match;
    else
      (*mask)[id] |= match;
  }
  return true;
}

// Both arms run before selection. Exclude conversions, division, integer
// arithmetic and scale truncation that could warn on an unselected row.
bool ExactCaseArm(Item *item, unsigned depth = 0) {
  if (depth > 16 || item->unsigned_flag || item->decimal_precision() > kMaxExactPrecision) return false;
  if (item->type() == Item::INT_ITEM || item->type() == Item::DECIMAL_ITEM) return true;
  if (item->result_type() != DECIMAL_RESULT) return false;
  if (item->type() == Item::FIELD_ITEM) return item->data_type() == MYSQL_TYPE_NEWDECIMAL;
  if (item->type() != Item::FUNC_ITEM) return false;
  auto *func = down_cast<Item_func *>(item);
  const auto op = func->functype();
  if (op != Item_func::PLUS_FUNC && op != Item_func::MINUS_FUNC && op != Item_func::MUL_FUNC) return false;
  Item **args = func->arguments();
  if (!ExactCaseArm(args[0], depth + 1) || !ExactCaseArm(args[1], depth + 1)) return false;
  const auto scale = op == Item_func::MUL_FUNC ? args[0]->decimals + args[1]->decimals
                                               : std::max(args[0]->decimals, args[1]->decimals);
  return scale == item->decimals;
}
}  // namespace

bool VectorizedExpression::SupportsCase(Item *expression) {
  auto *item = dynamic_cast<Item_func_case *>(expression);
  if (!item || item->get_first_expr_num() != -1 || item->get_else_expr_num() != 2 || item->argument_count() != 3 ||
      item->unsigned_flag)
    return false;

  if (item->result_type() == DECIMAL_RESULT) {
    Item **args = item->arguments();
    if (args[2]->type() != Item::INT_ITEM || args[2]->unsigned_flag || args[2]->val_int() != 0 ||
        args[1]->result_type() != DECIMAL_RESULT || args[1]->decimals != item->decimals || !ExactCaseArm(args[1]))
      return false;
  } else {
    if (item->result_type() != INT_RESULT) return false;
    for (size_t i = 1; i <= 2; ++i) {
      Item *arm = item->arguments()[i];
      if ((arm->type() != Item::INT_ITEM && arm->type() != Item::NULL_ITEM) || arm->unsigned_flag) return false;
    }
  }
  Field *column = nullptr;
  return CaseCondition(item->arguments()[0], &column) && column;
}

bool VectorizedExpression::CompileDictionaryCase(Item *expression, const Compress::Dictionary &dictionary) {
  if (m_nodes.empty() || m_nodes.front().op != Op::DICTIONARY_TEST || !SupportsCase(expression)) return false;

  const size_t size = dictionary.publish_next_id();
  if (!size || size > kMaxCaseCodes || !Utils::Reserve(m_case_mask, size)) return false;

  m_case_mask.assign(size, 0);

  Field *field = nullptr;
  auto *item = down_cast<Item_func_case *>(expression);
  if (!CaseCondition(item->arguments()[0], &field, Item_func::UNKNOWN_FUNC, &m_case_mask, &dictionary) ||
      field != m_nodes.front().field) {
    m_case_mask.clear();
    return false;
  }
  m_case_mask[0] = kUnknownCode;
  return true;
}

// NOTE: unlike the MySQL convention used elsewhere in the executor
// (true == error), these helpers return true on SUCCESS.
bool VectorizedExpression::Compile(Item *expression) {
  m_nodes.clear();
  m_case_mask.clear();
  m_numbers.clear();
  m_nulls.clear();
  m_rows = 0;

  // NEWDATE packs year, month and day monotonically in 3 bytes. Date
  // predicates compare that physical integer with an encoded date literal.
  if (expression && expression->type() == Item::FUNC_ITEM) {
    auto *func = down_cast<Item_func *>(expression);
    Op op;
    bool comparison{false};
    switch (func->functype()) {
      case Item_func::EQ_FUNC:
        op = Op::EQ;
        comparison = true;
        break;
      case Item_func::NE_FUNC:
        op = Op::NE;
        comparison = true;
        break;
      case Item_func::LT_FUNC:
        op = Op::LT;
        comparison = true;
        break;
      case Item_func::LE_FUNC:
        op = Op::LE;
        comparison = true;
        break;
      case Item_func::GT_FUNC:
        op = Op::GT;
        comparison = true;
        break;
      case Item_func::GE_FUNC:
        op = Op::GE;
        comparison = true;
        break;
      default:
        break;
    }

    if (comparison && func->argument_count() == 2) {
      const auto date_field = [](Item *item) -> Field * {
        if (item == nullptr || item->type() != Item::FIELD_ITEM) return nullptr;

        Field *field = down_cast<Item_field *>(item)->field;
        return field != nullptr && field->real_type() == MYSQL_TYPE_NEWDATE && field->pack_length() == 3 ? field
                                                                                                         : nullptr;
      };
      Item *left = func->arguments()[0]->real_item();
      Item *right = func->arguments()[1]->real_item();
      Field *left_date = date_field(left);
      Field *right_date = date_field(right);
      if (left_date != nullptr || right_date != nullptr) {
        if (left_date != nullptr && right_date != nullptr) {
          if (!ShannonBase::Utils::Reserve(m_nodes, 3)) return false;

          for (Field *field : {left_date, right_date}) {
            Node node;
            node.op = Op::FIELD;
            node.field = field;
            node.integer = true;
            m_nodes.push_back(node);
          }

          Node cmp;
          cmp.op = op;
          cmp.integer = true;
          cmp.left = 0;
          cmp.right = 1;
          m_nodes.push_back(cmp);
          return true;
        }

        Item *constant = left_date != nullptr ? right : left;
        Field *field = left_date != nullptr ? left_date : right_date;
        const bool reversed = left_date == nullptr;
        if (constant != nullptr && constant->const_item() && !constant->is_null()) {
          MYSQL_TIME ltime;
          if (!constant->get_date(&ltime, 0)) {
            uchar packed[3] = {0, 0, 0};
            my_date_to_binary(&ltime, packed);
            const int128_t date_value = uint3korr(packed);
            if (reversed) {
              switch (op) {
                case Op::LT:
                  op = Op::GT;
                  break;
                case Op::LE:
                  op = Op::GE;
                  break;
                case Op::GT:
                  op = Op::LT;
                  break;
                case Op::GE:
                  op = Op::LE;
                  break;
                default:
                  break;
              }
            }

            if (!ShannonBase::Utils::Reserve(m_nodes, 3)) return false;

            Node field_node;
            field_node.op = Op::FIELD;
            field_node.field = field;
            field_node.integer = true;
            m_nodes.push_back(field_node);
            Node constant_node;
            constant_node.op = Op::CONSTANT;
            constant_node.constant = {date_value, false};
            constant_node.integer = true;
            m_nodes.push_back(constant_node);
            Node cmp;
            cmp.op = op;
            cmp.integer = true;
            cmp.left = 0;
            cmp.right = 1;
            m_nodes.push_back(cmp);
            return true;
          }
        }
      }
    }
  }

  size_t root{0};
  if (SupportsCase(expression)) {
    auto **args = down_cast<Item_func_case *>(expression)->arguments();
    Node result;
    result.op = Op::CASE_WHEN;
    result.integer = expression->result_type() == INT_RESULT;
    result.scale = result.integer ? 0 : expression->decimals;
    Node test;
    if (!CaseCondition(args[0], &test.field)) return false;

    if (test.field->type() == MYSQL_TYPE_STRING || test.field->type() == MYSQL_TYPE_VARCHAR) {
      test.op = Op::DICTIONARY_TEST;
      if (!Utils::Reserve(m_nodes, 4)) return false;
      m_nodes.push_back(test);
    } else if (!CompileNode(args[0], &result.left, 0)) {
      m_nodes.clear();
      return false;
    }
    if (CompileNode(args[1], &result.right, 0) && CompileNode(args[2], &root, 0) &&
        Utils::Grow(m_nodes, m_nodes.size() + 1)) {
      m_nodes.push_back(result);
      return true;
    }
  } else if (CompileNode(expression, &root, 0))
    return true;

  m_nodes.clear();
  return false;
}

bool VectorizedExpression::CompileNode(Item *expression, size_t *index, unsigned depth) {
  if (expression == nullptr || depth > 16 || m_nodes.size() >= 64) return false;

  if (expression->type() == Item::COND_ITEM) {
    auto *cond = down_cast<Item_cond *>(expression);
    const bool is_and = cond->functype() == Item_func::COND_AND_FUNC;
    const bool is_or = cond->functype() == Item_func::COND_OR_FUNC;
    if (!is_and && !is_or) return false;

    List_iterator<Item> args(*cond->argument_list());
    size_t combined{0};
    bool have{false};
    while (Item *arg = args++) {
      size_t child{0};
      if (!CompileNode(arg, &child, depth + 1)) return false;

      if (!have) {
        combined = child;
        have = true;
        continue;
      }

      Node logical;
      logical.op = is_and ? Op::AND : Op::OR;
      logical.left = combined;
      logical.right = child;
      logical.integer = true;
      if (!ShannonBase::Utils::Grow(m_nodes, m_nodes.size() + 1)) return false;

      combined = m_nodes.size();
      m_nodes.push_back(logical);
    }

    if (!have) return false;

    *index = combined;
    return true;
  }

  Item *item = expression->real_item();
  if (item != nullptr && item->type() == Item::FUNC_ITEM) {
    auto *func = down_cast<Item_func *>(item);
    Op op;
    bool comparison{false};
    switch (func->functype()) {
      case Item_func::EQ_FUNC:
        op = Op::EQ;
        comparison = true;
        break;
      case Item_func::NE_FUNC:
        op = Op::NE;
        comparison = true;
        break;
      case Item_func::LT_FUNC:
        op = Op::LT;
        comparison = true;
        break;
      case Item_func::LE_FUNC:
        op = Op::LE;
        comparison = true;
        break;
      case Item_func::GT_FUNC:
        op = Op::GT;
        comparison = true;
        break;
      case Item_func::GE_FUNC:
        op = Op::GE;
        comparison = true;
        break;
      default:
        break;
    }

    if (comparison && func->argument_count() == 2) {
      const auto date_field = [](Item *candidate) -> Field * {
        if (candidate == nullptr || candidate->type() != Item::FIELD_ITEM) return nullptr;

        Field *field = down_cast<Item_field *>(candidate)->field;
        return field != nullptr && field->real_type() == MYSQL_TYPE_NEWDATE && field->pack_length() == 3 ? field
                                                                                                         : nullptr;
      };
      Item *left = func->arguments()[0]->real_item();
      Item *right = func->arguments()[1]->real_item();
      Field *left_date = date_field(left);
      Field *right_date = date_field(right);
      if (left_date != nullptr || right_date != nullptr) {
        const size_t base = m_nodes.size();
        if (!ShannonBase::Utils::Grow(m_nodes, m_nodes.size() + 3)) return false;

        if (left_date != nullptr && right_date != nullptr) {
          for (Field *field : {left_date, right_date}) {
            Node node;
            node.op = Op::FIELD;
            node.field = field;
            node.integer = true;
            m_nodes.push_back(node);
          }

          Node cmp;
          cmp.op = op;
          cmp.integer = true;
          cmp.left = base;
          cmp.right = base + 1;
          m_nodes.push_back(cmp);
          *index = base + 2;
          return true;
        }

        Item *constant = left_date != nullptr ? right : left;
        Field *field = left_date != nullptr ? left_date : right_date;
        const bool reversed = left_date == nullptr;
        if (constant != nullptr && constant->const_item() && !constant->is_null()) {
          MYSQL_TIME ltime;
          if (!constant->get_date(&ltime, 0)) {
            uchar packed[3] = {0, 0, 0};
            my_date_to_binary(&ltime, packed);
            const int128_t date_value = uint3korr(packed);
            if (reversed) {
              switch (op) {
                case Op::LT:
                  op = Op::GT;
                  break;
                case Op::LE:
                  op = Op::GE;
                  break;
                case Op::GT:
                  op = Op::LT;
                  break;
                case Op::GE:
                  op = Op::LE;
                  break;
                default:
                  break;
              }
            }

            Node field_node;
            field_node.op = Op::FIELD;
            field_node.field = field;
            field_node.integer = true;
            m_nodes.push_back(field_node);
            Node constant_node;
            constant_node.op = Op::CONSTANT;
            constant_node.constant = {date_value, false};
            constant_node.integer = true;
            m_nodes.push_back(constant_node);
            Node cmp;
            cmp.op = op;
            cmp.integer = true;
            cmp.left = base;
            cmp.right = base + 1;
            m_nodes.push_back(cmp);
            *index = base + 2;
            return true;
          }
        }

        m_nodes.resize(base);
      }
    }
  }

  if (!item || item->unsigned_flag) return false;

  Node node;
  node.integer = item->result_type() == INT_RESULT;

  if (!node.integer && item->result_type() != DECIMAL_RESULT && item->type() != Item::NULL_ITEM) return false;

  node.scale = node.integer ? 0 : item->decimals;
  if (node.scale > DECIMAL_MAX_SCALE) return false;
  // A product's declared precision can exceed 38 even when every scaled
  // result fits. Arithmetic kernels check each operation for overflow and
  // reject the whole batch before it is published. Keep the literal bound.
  if (item->type() == Item::DECIMAL_ITEM && item->decimal_precision() > kMaxExactPrecision) return false;

  if (item->type() == Item::FIELD_ITEM) {
    node.op = Op::FIELD;
    node.field = down_cast<Item_field *>(item)->field;
    if (!node.field || node.field->is_unsigned()) return false;

    switch (node.field->real_type()) {
      case MYSQL_TYPE_TINY:
      case MYSQL_TYPE_SHORT:
      case MYSQL_TYPE_INT24:
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_LONGLONG:
        break;
      case MYSQL_TYPE_NEWDATE:
        break;
      case MYSQL_TYPE_NEWDECIMAL:
        // Accepted at any precision; Evaluate() refuses the batches that do not fit.
        break;
      default:
        return false;
    }
  } else if (item->type() == Item::INT_ITEM) {
    node.op = Op::CONSTANT;
    node.constant = {item->val_int(), false};
  } else if (item->type() == Item::DECIMAL_ITEM) {
    node.op = Op::CONSTANT;
    my_decimal buffer;
    const my_decimal *value = item->val_decimal(&buffer);
    uchar packed[DECIMAL_MAX_FIELD_SIZE] = {0};
    const unsigned precision = item->decimal_precision();
    if (!precision || precision > DECIMAL_MAX_PRECISION || node.scale > precision) return false;

    if (!value || my_decimal2binary(E_DEC_FATAL_ERROR, value, packed, precision, node.scale) != E_DEC_OK ||
        !Utils::Decimal::DecodePackedToScaled(packed, decimal_bin_size(precision, node.scale), precision, node.scale,
                                              &node.constant.number))
      return false;

    node.constant.is_null = false;
  } else if (item->type() == Item::NULL_ITEM) {
    node.op = Op::CONSTANT;
    node.constant = Value{};  // explicitly NULL, not an accident of defaults
    node.scale = 0;
  } else if (item->type() == Item::FUNC_ITEM) {
    auto *func = down_cast<Item_func *>(item);
    bool comparison{false};
    switch (func->functype()) {
      case Item_func::PLUS_FUNC:
        node.op = Op::ADD;
        break;
      case Item_func::MINUS_FUNC:
        node.op = Op::SUBTRACT;
        break;
      case Item_func::MUL_FUNC:
        node.op = Op::MULTIPLY;
        break;
      case Item_func::NEG_FUNC:
        node.op = Op::NEGATE;
        break;
      case Item_func::EQ_FUNC:
        node.op = Op::EQ;
        comparison = true;
        break;
      case Item_func::NE_FUNC:
        node.op = Op::NE;
        comparison = true;
        break;
      case Item_func::LT_FUNC:
        node.op = Op::LT;
        comparison = true;
        break;
      case Item_func::LE_FUNC:
        node.op = Op::LE;
        comparison = true;
        break;
      case Item_func::GT_FUNC:
        node.op = Op::GT;
        comparison = true;
        break;
      case Item_func::GE_FUNC:
        node.op = Op::GE;
        comparison = true;
        break;
      default:
        return false;
    }

    if (func->argument_count() != (node.op == Op::NEGATE ? 1U : 2U)) return false;

    if (comparison && down_cast<Item_bool_func2 *>(func)->compare_type() != INT_RESULT &&
        down_cast<Item_bool_func2 *>(func)->compare_type() != DECIMAL_RESULT)
      return false;

    if (!CompileNode(func->arguments()[0], &node.left, depth + 1)) return false;

    node.right = node.left;
    if (func->argument_count() == 2 && !CompileNode(func->arguments()[1], &node.right, depth + 1)) return false;

    const unsigned left_scale = m_nodes[node.left].scale, right_scale = m_nodes[node.right].scale;
    const unsigned exact_scale = node.op == Op::MULTIPLY ? left_scale + right_scale : std::max(left_scale, right_scale);
    // Avoid MySQL's scale clamp: it would change the value being accumulated.
    if (!comparison && exact_scale != node.scale) return false;
  } else {
    return false;
  }

  if (!ShannonBase::Utils::Grow(m_nodes, m_nodes.size() + 1)) return false;

  *index = m_nodes.size();
  m_nodes.push_back(node);
  return true;
}

// Both comparisons must already have passed CompileNode's date conversion.
// Filter packed dates in one pass, without materializing two int128 columns.
bool VectorizedExpression::GetDateRange(const VectorizedExpression &other, DateRange *range) const {
  const auto bound = [](const auto &nodes, Op op) {
    return nodes.size() == 3 && nodes[0].op == Op::FIELD && nodes[0].field->real_type() == MYSQL_TYPE_NEWDATE &&
           nodes[1].op == Op::CONSTANT && !nodes[1].constant.is_null && nodes[1].scale == 0 && nodes[2].op == op &&
           nodes[2].left == 0 && nodes[2].right == 1;
  };
  if (!bound(m_nodes, Op::GE) || !bound(other.m_nodes, Op::LT) || m_nodes[0].field != other.m_nodes[0].field)
    return false;

  // Packed NEWDATE occupies three bytes. Clamp both endpoints in the
  // expression's wide type before reducing the range test to one unsigned
  // comparison, including out-of-domain constants and inverted ranges.
  constexpr int128_t end = int128_t{1} << 24;
  const auto lower = static_cast<uint32_t>(std::clamp(m_nodes[1].constant.number, int128_t{0}, end));
  const auto upper = static_cast<uint32_t>(std::clamp(other.m_nodes[1].constant.number, int128_t{0}, end));
  *range = {m_nodes[0].field, lower, upper > lower ? upper - lower : 0};
  return true;
}

// Two packed DATE columns have the same order as their decoded values.
// Filter directly into the selection without building three int128 vectors.
bool VectorizedExpression::SelectDateComparison(const std::pmr::vector<ColumnChunk> &chunks, size_t rows,
                                                const std::pmr::vector<uint32_t> &selection,
                                                std::pmr::vector<uint32_t> &kept) const {
  if (m_nodes.size() != 3 || (m_nodes[2].op != Op::GT && m_nodes[2].op != Op::LT)) return false;
  const ColumnChunk *dates[2]{};
  for (size_t i = 0; i < 2; ++i) {
    const auto &node = m_nodes[i];
    if (node.op != Op::FIELD || !node.field || node.field->real_type() != MYSQL_TYPE_NEWDATE) return false;
    for (const auto &chunk : chunks) {
      if (chunk.valid() && chunk.source_field() == node.field && chunk.width() == 3) {
        dates[i] = &chunk;
        break;
      }
    }
    if (!dates[i]) return false;
  }
  if (m_nodes[2].op == Op::LT) std::swap(dates[0], dates[1]);
  kept.resize(rows);
  size_t count = 0;
  for (size_t i = 0; i < rows; ++i) {
    const size_t row = selection.empty() ? i : selection[i];
    if (row >= dates[0]->size() || row >= dates[1]->size()) return false;
    if (dates[0]->nullable_fast(row) || dates[1]->nullable_fast(row)) continue;
    kept[count] = row;
    count += uint3korr(dates[0]->data_fast(row)) > uint3korr(dates[1]->data_fast(row));
  }
  kept.resize(count);
  return true;
}

bool VectorizedExpression::SelectDateRange(const VectorizedExpression &other,
                                           const std::pmr::vector<ColumnChunk> &chunks, size_t rows,
                                           const std::pmr::vector<uint32_t> &selection,
                                           std::pmr::vector<uint32_t> &kept) const {
  DateRange range;
  if (!GetDateRange(other, &range)) return false;
  const auto [field, lower, span] = range;
  for (const auto &chunk : chunks) {
    if (!chunk.valid() || chunk.source_field() != field || chunk.width() != 3) continue;

    if (!span) return true;
    if (selection.empty()) {
      if (rows > chunk.size()) return false;
      // Compact dense scans without a data-dependent branch per date.
      kept.resize(rows);
      size_t count = 0;
      for (size_t row = 0; row < rows; ++row) {
        if (chunk.nullable_fast(row)) continue;
        kept[count] = row;
        const uint32_t date = uint3korr(chunk.data_fast(row));
        count += date - lower < span;
      }
      kept.resize(count);
    } else {
      for (size_t i = 0; i < rows; ++i) {
        const size_t row = selection[i];
        if (row >= chunk.size()) return false;
        if (chunk.nullable_fast(row)) continue;
        const uint32_t date = uint3korr(chunk.data_fast(row));
        if (date - lower < span) kept.push_back(row);
      }
    }
    return true;
  }
  return false;
}

// Programs are emitted in postorder. A matching complete program at the
// start of another is a subtree whose root is the only live result.
size_t VectorizedExpression::PrefixLength(const VectorizedExpression &prior) const {
  if ((!m_nodes.empty() && m_nodes.back().op == Op::CASE_WHEN) || prior.m_nodes.empty() ||
      prior.m_nodes.size() > m_nodes.size() || prior.m_nodes.back().op == Op::CONSTANT || !m_case_mask.empty() ||
      !prior.m_case_mask.empty())
    return 0;

  for (size_t i = 0; i < prior.m_nodes.size(); ++i) {
    const auto &a = m_nodes[i], &b = prior.m_nodes[i];
    if (a.op != b.op || a.field != b.field || a.left != b.left || a.right != b.right || a.integer != b.integer ||
        a.scale != b.scale || a.constant.is_null != b.constant.is_null || a.constant.number != b.constant.number)
      return 0;
  }
  return prior.m_nodes.size();
}

bool VectorizedExpression::Evaluate(const std::pmr::vector<ColumnChunk> &chunks, size_t rows,
                                    const std::pmr::vector<uint32_t> *selection) {
  return EvaluateWithPrefix(chunks, rows, selection, nullptr);
}

bool VectorizedExpression::EvaluateWithPrefix(const std::pmr::vector<ColumnChunk> &chunks, size_t rows,
                                              const std::pmr::vector<uint32_t> *selection,
                                              const VectorizedExpression *prior) {
  m_rows = 0;

  if (m_nodes.empty() || rows > SIZE_MAX / m_nodes.size()) return false;

  if (selection && !selection->empty() && selection->size() != rows) return false;

  if (rows == 0) return true;

  const size_t size = rows * m_nodes.size();
  if (!ShannonBase::Utils::Reserve(m_numbers, size) || !ShannonBase::Utils::Reserve(m_nulls, size)) return false;

  // Every slot read below is written first in this call, so existing slots need
  // no re-initialisation: only grow.
  if (m_numbers.size() < size) m_numbers.resize(size);
  if (m_nulls.size() < size) m_nulls.resize(size);
  const size_t start = prior && prior->m_rows == rows ? PrefixLength(*prior) : 0;
  if (start) {
    const size_t base = (start - 1) * rows;
    std::copy_n(prior->m_numbers.data() + base, rows, m_numbers.data() + base);
    std::copy_n(prior->m_nulls.data() + base, rows, m_nulls.data() + base);
  }

  for (size_t instruction = start; instruction < m_nodes.size(); ++instruction) {
    const Node &node = m_nodes[instruction];
    int128_t *out = m_numbers.data() + instruction * rows;
    uint8_t *out_null = m_nulls.data() + instruction * rows;
    if (node.op == Op::CONSTANT) {
      // Operands read a constant with stride 0, so only the root (whose column
      // Store()/Matches()/Result() read) needs all rows filled.
      const size_t fill = instruction + 1 == m_nodes.size() ? rows : 1;
      std::fill_n(out, fill, node.constant.number);
      std::fill_n(out_null, fill, static_cast<uint8_t>(node.constant.is_null));
      continue;
    }

    if (node.op == Op::CASE_WHEN) {
      // The ELSE literal immediately follows the complete THEN subtree.
      const auto &yes = m_nodes[node.right].constant;
      const auto &no = m_nodes[node.right + 1].constant;
      for (size_t row = 0; row < rows; ++row) {
        const size_t pos = node.left * rows + row;
        const bool take = !m_nulls[pos] && m_numbers[pos];
        if (take && m_nodes[node.right].op != Op::CONSTANT) {
          const size_t source = node.right * rows + row;
          out[row] = m_numbers[source];
          out_null[row] = m_nulls[source];
        } else {
          const auto &arm = take ? yes : no;
          out[row] = arm.number;
          out_null[row] = arm.is_null;
        }
      }
      continue;
    }
    if (node.op == Op::FIELD || node.op == Op::DICTIONARY_TEST) {
      const ColumnChunk *input{nullptr};
      for (const auto &chunk : chunks) {
        if (chunk.valid() && chunk.source_field() == node.field) {
          input = &chunk;
          break;
        }
      }

      if (node.op == Op::DICTIONARY_TEST) {
        if (m_case_mask.empty() || !input || input->width() != sizeof(uint32_t)) return false;

        for (size_t row = 0; row < rows; ++row) {
          const size_t pos = selection && !selection->empty() ? (*selection)[row] : row;
          if (pos >= input->size()) return false;

          out_null[row] = input->nullable_fast(pos);
          out[row] = 0;
          if (out_null[row]) continue;

          uint32_t id;
          std::memcpy(&id, input->data_fast(pos), sizeof(id));
          if (id >= m_case_mask.size() || m_case_mask[id] > 1) return false;
          out[row] = m_case_mask[id];
        }
        continue;
      }
      const Field *field = node.field;
      const uint8_t decimal_width =
          field->real_type() == MYSQL_TYPE_NEWDECIMAL ? Utils::Decimal::WidthForField(field) : 0;
      const size_t expected_width = decimal_width != 0 ? decimal_width : field->pack_length();
      if (!input || input->width() != expected_width || (decimal_width != 0 && !input->holds_native_slots()))
        return false;

      const bool has_selection = selection != nullptr && !selection->empty();
      const size_t capacity = input->size();
      if (!has_selection && rows > capacity) return false;

      const size_t width = input->width();

      bool no_nulls{false};
      if (!has_selection) {
        // Scanning the batch's null bitmap once is cheaper than a bit test per
        // row for the common non-null columns.
        const uint8_t *mask = input->null_mask_data();
        const size_t full_bytes = rows >> 3;
        uint8_t any{0};
        for (size_t i = 0; i < full_bytes; ++i) any |= mask[i];

        if ((rows & 7) != 0) any |= static_cast<uint8_t>(mask[full_bytes] & ((1u << (rows & 7)) - 1u));
        no_nulls = any == 0;
      }

      std::memset(out_null, 0, rows);
      if (no_nulls) {
        const uchar *base = input->data_fast(0);
        if (field->real_type() == MYSQL_TYPE_NEWDECIMAL && decimal_width == 8) {
          for (size_t row = 0; row < rows; ++row) out[row] = sint8korr(base + row * width);
          continue;
        }
        if (field->real_type() == MYSQL_TYPE_LONGLONG) {
          for (size_t row = 0; row < rows; ++row) {
            int64_t raw;
            std::memcpy(&raw, base + row * width, sizeof(raw));
            out[row] = raw;
          }
          continue;
        }
        if (field->real_type() == MYSQL_TYPE_LONG) {
          for (size_t row = 0; row < rows; ++row) {
            int32_t raw;
            std::memcpy(&raw, base + row * width, sizeof(raw));
            out[row] = raw;
          }
          continue;
        }
      }

      const auto decode_rows = [&](auto &&decode) -> bool {
        if (!has_selection) {
          const uchar *base = input->data_fast(0);
          if (no_nulls) {
            for (size_t row = 0; row < rows; ++row) {
              if (!decode(base + row * width, &out[row])) return false;
            }
            return true;
          }
          for (size_t row = 0; row < rows; ++row) {
            if (input->nullable_fast(row)) {
              out[row] = 0;
              out_null[row] = 1;
              continue;
            }
            if (!decode(base + row * width, &out[row])) return false;
          }
          return true;
        }

        for (size_t row = 0; row < rows; ++row) {
          const size_t physical = (*selection)[row];
          if (physical >= capacity) return false;

          if (input->nullable_fast(physical)) {
            out[row] = 0;
            out_null[row] = 1;
            continue;
          }

          if (!decode(input->data_fast(physical), &out[row])) return false;
        }

        return true;
      };

      bool ok{false};
      switch (field->real_type()) {
        case MYSQL_TYPE_NEWDATE:
          ok = decode_rows([](const uchar *data, int128_t *value) {
            *value = uint3korr(data);
            return true;
          });
          break;
        case MYSQL_TYPE_TINY:
          ok = decode_rows([](const uchar *data, int128_t *value) {
            *value = static_cast<int8_t>(data[0]);
            return true;
          });
          break;
        case MYSQL_TYPE_SHORT:
          ok = decode_rows([](const uchar *data, int128_t *value) {
            int16_t v;
            std::memcpy(&v, data, sizeof(v));
            *value = v;
            return true;
          });
          break;
        case MYSQL_TYPE_INT24:
          ok = decode_rows([](const uchar *data, int128_t *value) {
            const int32_t raw = data[0] | (data[1] << 8) | (data[2] << 16);
            *value = (raw ^ 0x800000) - 0x800000;
            return true;
          });
          break;
        case MYSQL_TYPE_LONG:
          ok = decode_rows([](const uchar *data, int128_t *value) {
            int32_t v;
            std::memcpy(&v, data, sizeof(v));
            *value = v;
            return true;
          });
          break;
        case MYSQL_TYPE_LONGLONG:
          ok = decode_rows([](const uchar *data, int128_t *value) {
            int64_t v;
            std::memcpy(&v, data, sizeof(v));
            *value = v;
            return true;
          });
          break;
        case MYSQL_TYPE_NEWDECIMAL:
          if (decimal_width != 0) {
            ok = decode_rows(
                [&](const uchar *data, int128_t *value) { return Utils::Decimal::Load(data, decimal_width, value); });
          } else {
            const unsigned precision = down_cast<Field_new_decimal *>(node.field)->precision;
            ok = decode_rows([&](const uchar *data, int128_t *value) {
              return Utils::Decimal::DecodePackedToScaled(data, width, precision, node.scale, value);
            });
          }

          break;
        default:
          return false;
      }

      if (!ok) return false;

      continue;
    }

    const int128_t *left = m_numbers.data() + node.left * rows, *right = m_numbers.data() + node.right * rows;
    const uint8_t *left_null = m_nulls.data() + node.left * rows, *right_null = m_nulls.data() + node.right * rows;
    if (node.op == Op::AND || node.op == Op::OR) {
      const bool is_and = node.op == Op::AND;
      const size_t left_stride = m_nodes[node.left].op == Op::CONSTANT ? 0 : 1;
      const size_t right_stride = m_nodes[node.right].op == Op::CONSTANT ? 0 : 1;
      for (size_t row = 0; row < rows; ++row) {
        const size_t li = row * left_stride, ri = row * right_stride;
        const bool ln = left_null[li] != 0, rn = right_null[ri] != 0;
        const bool lv = left[li] != 0, rv = right[ri] != 0;
        if (is_and) {
          if ((!ln && !lv) || (!rn && !rv)) {
            out[row] = 0;
            out_null[row] = 0;
          } else if (ln || rn) {
            out[row] = 0;
            out_null[row] = 1;
          } else {
            out[row] = 1;
            out_null[row] = 0;
          }
        } else {
          if ((!ln && lv) || (!rn && rv)) {
            out[row] = 1;
            out_null[row] = 0;
          } else if (ln || rn) {
            out[row] = 0;
            out_null[row] = 1;
          } else {
            out[row] = 0;
            out_null[row] = 0;
          }
        }
      }

      continue;
    }

    const unsigned left_scale = m_nodes[node.left].scale, right_scale = m_nodes[node.right].scale;
    const size_t left_stride = m_nodes[node.left].op == Op::CONSTANT ? 0 : 1;
    const size_t right_stride = m_nodes[node.right].op == Op::CONSTANT ? 0 : 1;
    int128_t left_factor{1}, right_factor{1};
    if (node.op != Op::MULTIPLY && node.op != Op::NEGATE) {
      const unsigned scale = std::max(left_scale, right_scale);
      if (!Rescale(1, scale - left_scale, &left_factor) || !Rescale(1, scale - right_scale, &right_factor))
        return false;
    }

    // One tight loop per operator: the opcode is loop-invariant, so dispatching
    // it per row is what the compiler needs to specialize the body. Decimal
    // arithmetic tries 64-bit operands first; the 128-bit path handles wide
    // values and preserves the exact overflow rejection contract.
    const auto run = [&](auto &&apply) -> bool {
      for (size_t row = 0; row < rows; ++row) {
        const size_t li = row * left_stride, ri = row * right_stride;
        if (left_null[li] || right_null[ri]) {
          out[row] = 0;
          out_null[row] = 1;
          continue;
        }

        int128_t a = left[li], b = right[ri], result{0};
        if ((left_factor != 1 && SHANNON_MUL_OVERFLOW(a, left_factor, &a)) ||
            (right_factor != 1 && SHANNON_MUL_OVERFLOW(b, right_factor, &b)))
          return false;

        if (!apply(a, b, &result)) return false;

        if (node.integer &&
            (result < std::numeric_limits<int64_t>::min() || result > std::numeric_limits<int64_t>::max()))
          return false;

        out[row] = result;
        out_null[row] = 0;
      }

      return true;
    };

    const bool factors_fit64 =
        left_factor >= std::numeric_limits<int64_t>::min() && left_factor <= std::numeric_limits<int64_t>::max() &&
        right_factor >= std::numeric_limits<int64_t>::min() && right_factor <= std::numeric_limits<int64_t>::max();
    const int64_t left_factor64 = static_cast<int64_t>(left_factor);
    const int64_t right_factor64 = static_cast<int64_t>(right_factor);
    const auto run_wide = [&](auto &&apply) -> bool {
      for (size_t row = 0; row < rows; ++row) {
        const size_t li = row * left_stride, ri = row * right_stride;
        if (left_null[li] || right_null[ri]) {
          out[row] = 0;
          out_null[row] = 1;
          continue;
        }

        const int128_t av = left[li], bv = right[ri];
        if (factors_fit64 && av >= std::numeric_limits<int64_t>::min() && av <= std::numeric_limits<int64_t>::max() &&
            bv >= std::numeric_limits<int64_t>::min() && bv <= std::numeric_limits<int64_t>::max()) {
          int64_t a64 = static_cast<int64_t>(av), b64 = static_cast<int64_t>(bv);
          bool ok64{true};
          if (left_factor != 1) ok64 = !SHANNON_MUL_OVERFLOW(a64, left_factor64, &a64);
          if (ok64 && right_factor != 1) ok64 = !SHANNON_MUL_OVERFLOW(b64, right_factor64, &b64);
          int64_t result64{0};
          if (ok64 && apply(a64, b64, &result64)) {
            out[row] = result64;
            out_null[row] = 0;
            continue;
          }
        }

        int128_t a = av, b = bv, result{0};
        if ((left_factor != 1 && SHANNON_MUL_OVERFLOW(a, left_factor, &a)) ||
            (right_factor != 1 && SHANNON_MUL_OVERFLOW(b, right_factor, &b)))
          return false;

        if (!apply(a, b, &result)) return false;
        if (node.integer &&
            (result < std::numeric_limits<int64_t>::min() || result > std::numeric_limits<int64_t>::max()))
          return false;

        out[row] = result;
        out_null[row] = 0;
      }

      return true;
    };
    bool ok{false};
    switch (node.op) {
      case Op::ADD:
        ok = run_wide([](auto a, auto b, auto *r) { return !SHANNON_ADD_OVERFLOW(a, b, r); });
        break;
      case Op::SUBTRACT:
        ok = run_wide([](auto a, auto b, auto *r) { return !SHANNON_SUB_OVERFLOW(a, b, r); });
        break;
      case Op::MULTIPLY:
        ok = run_wide([](auto a, auto b, auto *r) { return !SHANNON_MUL_OVERFLOW(a, b, r); });
        break;
      case Op::NEGATE:
        ok = run_wide([](auto a, auto, auto *r) { return !SHANNON_SUB_OVERFLOW(decltype(a){0}, a, r); });
        break;
      case Op::EQ:
        ok = run([](int128_t a, int128_t b, int128_t *r) {
          *r = a == b;
          return true;
        });
        break;
      case Op::NE:
        ok = run([](int128_t a, int128_t b, int128_t *r) {
          *r = a != b;
          return true;
        });
        break;
      case Op::LT:
        ok = run([](int128_t a, int128_t b, int128_t *r) {
          *r = a < b;
          return true;
        });
        break;
      case Op::LE:
        ok = run([](int128_t a, int128_t b, int128_t *r) {
          *r = a <= b;
          return true;
        });
        break;
      case Op::GT:
        ok = run([](int128_t a, int128_t b, int128_t *r) {
          *r = a > b;
          return true;
        });
        break;
      case Op::GE:
        ok = run([](int128_t a, int128_t b, int128_t *r) {
          *r = a >= b;
          return true;
        });
        break;
      default:
        return false;
    }

    if (!ok) return false;
  }

  m_rows = rows;
  return true;
}

bool VectorizedExpression::Store(ColumnChunk *target, size_t rows) const {
  if (m_nodes.empty() || m_rows != rows || !target || !target->source_field() ||
      target->source_field()->type() != MYSQL_TYPE_NEWDECIMAL)
    return false;

  const auto *field = down_cast<Field_new_decimal *>(target->source_field());
  if (field->decimals() != m_nodes.back().scale) return false;

  if (rows == 0) return true;

  const int128_t *values = m_numbers.data() + (m_nodes.size() - 1) * rows;
  const uint8_t *nulls = m_nulls.data() + (m_nodes.size() - 1) * rows;
  const uint8_t native_width = Utils::Decimal::WidthForField(field);
  if (native_width != 0) {
    uchar slot[16];
    for (size_t row = 0; row < rows; ++row) {
      const bool is_null = nulls[row] != 0;
      if (!is_null) Utils::Decimal::Store(values[row], native_width, slot);

      if (!target->add(is_null ? nullptr : slot, is_null ? 0 : native_width, is_null)) return false;
    }

    return true;
  }

  uchar packed[DECIMAL_MAX_FIELD_SIZE];
  for (size_t row = 0; row < rows; ++row) {
    const bool is_null = nulls[row] != 0;
    if (!is_null && !Utils::Decimal::EncodeScaledToPacked(values[row], field->precision, field->decimals(), packed))
      return false;

    if (!target->add(is_null ? nullptr : packed, is_null ? 0 : target->width(), is_null)) return false;
  }

  return true;
}

bool VectorizedExpression::Matches(size_t row) const {
  if (m_nodes.empty() || row >= m_rows) return false;

  const size_t index = (m_nodes.size() - 1) * m_rows + row;
  return m_nulls[index] == 0 && m_numbers[index] != 0;
}

bool VectorizedExpression::CopyProgram(const VectorizedExpression &source) {
  if (!Utils::Reserve(m_case_mask, source.m_case_mask.size()) || !Utils::Reserve(m_nodes, source.m_nodes.size()))
    return false;
  m_case_mask = source.m_case_mask;

  m_nodes.assign(source.m_nodes.begin(), source.m_nodes.end());
  return !m_nodes.empty();
}

bool VectorizedExpression::FieldList(std::vector<Field *> *fields) const {
  if (fields == nullptr) return false;

  for (const Node &node : m_nodes) {
    if ((node.op != Op::FIELD && node.op != Op::DICTIONARY_TEST) || node.field == nullptr) continue;

    if (std::find(fields->begin(), fields->end(), node.field) == fields->end()) fields->push_back(node.field);
  }

  return !fields->empty();
}

bool VectorizedExpression::Result(size_t row, int128_t *value, bool *is_null, unsigned *scale) const {
  if (m_nodes.empty() || row >= m_rows) return false;

  const size_t index = (m_nodes.size() - 1) * m_rows + row;
  *value = m_numbers[index];
  *is_null = m_nulls[index] != 0;
  *scale = m_nodes.back().scale;
  return true;
}

bool VectorizedExpression::GetResultView(const int128_t **values, const uint8_t **nulls, unsigned *scale) const {
  if (m_nodes.empty() || m_rows == 0 || values == nullptr || nulls == nullptr) return false;

  const size_t offset = (m_nodes.size() - 1) * m_rows;
  *values = m_numbers.data() + offset;
  *nulls = m_nulls.data() + offset;
  if (scale != nullptr) *scale = m_nodes.back().scale;
  return true;
}
}  // namespace Executor
}  // namespace ShannonBase
