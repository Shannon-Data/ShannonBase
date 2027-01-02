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
#ifndef __SHANNONBASE_BATCH_EXPRESSION_H__
#define __SHANNONBASE_BATCH_EXPRESSION_H__

#include <cstdint>
#include <memory_resource>
#include <vector>

#include "storage/rapid_engine/include/rapid_const.h"

class Field;
class Item;

namespace ShannonBase {
namespace Compress {
class Dictionary;
}
namespace Executor {
class ColumnChunk;

// Exact numeric expressions compiled once and executed one instruction over a whole
// column. Evaluation is speculative: unsupported values or overflow return false
// without touching Fields, Items or SQL diagnostics, so the caller can fall back to
// the original Item. NOTE: these methods return true on SUCCESS, the opposite of the
// "true == error" convention used elsewhere in the executor.
class VectorizedExpression {
 public:
  explicit VectorizedExpression(std::pmr::memory_resource *memory)
      : m_case_mask(memory), m_nodes(memory), m_numbers(memory), m_nulls(memory) {}

  bool Compile(Item *expression);
  static bool SupportsCase(Item *expression);
  bool CompileDictionaryCase(Item *expression, const Compress::Dictionary &dictionary);
  [[nodiscard]] bool Evaluate(const std::pmr::vector<ColumnChunk> &chunks, size_t rows,
                              const std::pmr::vector<uint32_t> *selection = nullptr);
  // Only reuse results evaluated for the same batch and selection.
  size_t PrefixLength(const VectorizedExpression &prior) const;
  [[nodiscard]] bool EvaluateWithPrefix(const std::pmr::vector<ColumnChunk> &chunks, size_t rows,
                                        const std::pmr::vector<uint32_t> *selection, const VectorizedExpression *prior);
  struct DateRange {
    Field *field;
    uint32_t lower;
    uint32_t span;
  };
  [[nodiscard]] bool GetDateRange(const VectorizedExpression &other, DateRange *range) const;
  [[nodiscard]] bool SelectDateComparison(const std::pmr::vector<ColumnChunk> &chunks, size_t rows,
                                          const std::pmr::vector<uint32_t> &selection,
                                          std::pmr::vector<uint32_t> &kept) const;
  [[nodiscard]] bool SelectDateRange(const VectorizedExpression &other, const std::pmr::vector<ColumnChunk> &chunks,
                                     size_t rows, const std::pmr::vector<uint32_t> &selection,
                                     std::pmr::vector<uint32_t> &kept) const;
  [[nodiscard]] bool Store(ColumnChunk *target, size_t rows) const;
  bool Matches(size_t row) const;
  // Copy only immutable instructions on the coordinator. Evaluation buffers
  // are allocated from the destination worker's own resource.
  [[nodiscard]] bool CopyProgram(const VectorizedExpression &source);
  bool Result(size_t row, int128_t *value, bool *is_null, unsigned *scale) const;
  bool GetResultView(const int128_t **values, const uint8_t **nulls, unsigned *scale) const;

  bool compiled() const { return !m_nodes.empty(); }

  // Appends distinct source fields referenced by the compiled program.
  bool FieldList(std::vector<Field *> *fields) const;

  // Evaluation bytes per row: one value and one null flag per instruction.
  size_t row_bytes() const { return m_nodes.size() * (sizeof(int128_t) + sizeof(uint8_t)); }

 private:
  // Scalar program helpers; kept private so callers only see the operator API.
  static constexpr unsigned kMaxExactPrecision{38};
  static constexpr uint8_t kUnknownCode{2};
  static constexpr size_t kMaxCaseCodes{1u << 16};
  enum class CaseLogic : uint8_t { kUnknown = 0, kAnd, kOr };

  static bool Rescale(int128_t value, unsigned scale, int128_t *result);
  static bool CaseCondition(Item *condition, Field **column, CaseLogic logic = CaseLogic::kUnknown,
                            std::pmr::vector<uint8_t> *mask = nullptr,
                            const Compress::Dictionary *dictionary = nullptr);
  static bool ExactCaseArm(Item *item, unsigned depth = 0);

  enum class Op {
    FIELD,
    CONSTANT,
    ADD,
    SUBTRACT,
    MULTIPLY,
    NEGATE,
    EQ,
    NE,
    LT,
    LE,
    GT,
    GE,
    AND,
    OR,
    CASE_WHEN,
    DICTIONARY_TEST
  };

  struct Value {
    int128_t number{0};
    bool is_null{true};
  };

  struct Node {
    Op op{Op::CONSTANT};
    Field *field{nullptr};
    Value constant;
    size_t left{0}, right{0};
    unsigned scale{0};
    bool integer{false};
  };

  bool CompileNode(Item *expression, size_t *index, unsigned depth);

  std::pmr::vector<uint8_t> m_case_mask;
  std::pmr::vector<Node> m_nodes;
  // Structure of arrays: values and null flags are separate columns, so a node
  // costs 17 bytes per row instead of 32 and the null test touches one byte.
  std::pmr::vector<int128_t> m_numbers;
  std::pmr::vector<uint8_t> m_nulls;
  size_t m_rows{0};
};
}  // namespace Executor
}  // namespace ShannonBase
#endif
