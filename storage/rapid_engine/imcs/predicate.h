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

   Copyright (c) 2023, 2024, 2025 Shannon Data AI and/or its affiliates.

   The fundmental code for imcs.
*/
/**
 * Predicate
 *
 * Purpose:
 * 1. Represent WHERE clause filtering conditions
 * 2. Support predicate pushdown to IMCU level
 * 3. Support vectorized evaluation
 * 4. Support Storage Index filtering
 *
 * Supported predicate types:
 * - Comparison predicates: =, !=, <, <=, >, >=
 * - Range predicates: BETWEEN, IN, NOT IN
 * - NULL predicates: IS NULL, IS NOT NULL
 * - String predicates: LIKE, NOT LIKE
 * - Logical predicates: AND, OR, NOT
 */

#ifndef __SHANNONBASE_IMCS_PREDICATE_H__
#define __SHANNONBASE_IMCS_PREDICATE_H__

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "include/field_types.h"  // enum_field_types
#include "my_inttypes.h"
#include "mysql/strings/m_ctype.h"  // CHARSET_INFO

#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_types.h"

// Only the pointer and reference parameters below need the type.
class my_decimal;
class Field;
class Item;
class THD;

namespace ShannonBase {
namespace Compress {
class Dictionary;
}

namespace Imcs {
/**
 * Predicate operator enumeration
 */
enum class PredicateOperator {
  // Comparison operators
  EQUAL = 0,      // =
  NOT_EQUAL,      // !=, <>
  LESS_THAN,      //
  LESS_EQUAL,     // <=
  GREATER_THAN,   // >
  GREATER_EQUAL,  // >=

  // Range operators
  BETWEEN,      // BETWEEN min AND max
  NOT_BETWEEN,  // NOT BETWEEN
  IN,           // IN (value1, value2, ...)
  NOT_IN,       // NOT IN

  // NULL operators
  IS_NULL,      // IS NULL
  IS_NOT_NULL,  // IS NOT NULL

  // String operators
  LIKE,        // LIKE 'pattern'
  NOT_LIKE,    // NOT LIKE
  REGEXP,      // REGEXP 'pattern'
  NOT_REGEXP,  // NOT REGEXP

  // Logical operators
  AND,  // AND
  OR,   // OR
  NOT   // NOT
};

enum class PredicateValueType { NULL_VALUE = 0, INT64, DOUBLE, DECIMAL, STRING, BLOB, DATETIME };

/**
 * SQL three-valued logic result.
 *
 * Predicate evaluation must distinguish UNKNOWN from FALSE so that logical
 * combinators (NOT / AND / OR) and operators such as NOT IN / NOT BETWEEN
 * follow SQL semantics.  At the WHERE bitmap boundary, only TRUE_VALUE rows
 * match; both FALSE_VALUE and UNKNOWN are filtered out.
 */
enum class TruthValue : uint8_t { FALSE_VALUE = 0, TRUE_VALUE = 1, UNKNOWN = 2 };

class Predicate;
class Simple_Predicate;
class Compound_Predicate;
class StorageIndex;

class RegexCache {
 public:
  static RegexCache &instance() {
    static RegexCache cache;
    return cache;
  }

  const std::regex &get(const std::string &pattern, std::regex::flag_type flags = std::regex::ECMAScript) {
    std::lock_guard<std::mutex> lock(m_mutex);
    // The compiled regex depends on flags, so the pattern alone is not a key:
    // sharing one entry between a case-insensitive LIKE and a case-sensitive
    // REGEXP would hand back whichever was compiled first.
    const std::string key = std::to_string(static_cast<int>(flags)) + '\x1f' + pattern;
    auto it = m_cache.find(key);
    if (it != m_cache.end()) {
      return it->second;
    }

    auto [new_it, inserted] = m_cache.emplace(key, std::regex(pattern, flags));
    return new_it->second;
  }

  void clear() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cache.clear();
  }

 private:
  std::unordered_map<std::string, std::regex> m_cache;
  std::mutex m_mutex;
};

// Pattern type for fast-path optimization
enum class PatternType {
  EXACT = 0,  // No wildcards: "abc"
  PREFIX,     // Starts with: "abc%"
  SUFFIX,     // Ends with: "%abc"
  CONTAINS,   // Contains: "%abc%"
  COMPLEX     // Contains '_' or multiple '%' or escaped chars
};

class PredicateValue {
 public:
  PredicateValueType type{PredicateValueType::NULL_VALUE};

  union {
    int64 int_value;
    double double_value;
    void *ptr_value{nullptr};
  };

  std::string string_value;  // Used for strings and BLOBs

  // Set only on STRING values extracted from a bound column (see
  // Simple_Predicate::extract_value); left null everywhere else. When
  // present, operator==/operator< use it for a collation-aware comparison
  // instead of a raw byte-wise std::string compare.
  const CHARSET_INFO *collation{nullptr};

  // Set on INT64 values extracted from a BIGINT UNSIGNED column (see
  // Simple_Predicate::extract_value); false everywhere else. A value at or
  // above 2^63 does not fit in int64 and is carried here with its bit pattern
  // intact, so ordering comparisons must reinterpret both operands as uint64 --
  // the scalar counterpart of the sign flip that evaluate_int64_vectorized()
  // applies inside its SIMD block. Without it the scalar tail of that loop
  // (rows past the last full SIMD lane) reads 18446744073709551615 as -1 and
  // silently drops the row. Narrower unsigned types are deliberately not
  // tagged: they widen into int64 losslessly and already compare correctly,
  // and tagging them would make a negative bound sort above them.
  bool unsigned_int64{false};

  PredicateValue() : type(PredicateValueType::NULL_VALUE), ptr_value(nullptr) {}

  explicit PredicateValue(int64 val) : type(PredicateValueType::INT64), int_value(val) {}

  explicit PredicateValue(double val) : type(PredicateValueType::DOUBLE), double_value(val) {}

  explicit PredicateValue(const std::string &val) : type(PredicateValueType::STRING), string_value(val) {}

  explicit PredicateValue(const std::string &val, PredicateValueType value_type)
      : type(value_type), string_value(val) {}

  explicit PredicateValue(const char *val) : type(PredicateValueType::STRING), string_value(val) {}

  static PredicateValue null_value() {
    PredicateValue val;
    val.type = PredicateValueType::NULL_VALUE;
    return val;
  }

  /** The exact digits of a DECIMAL, or null when they cannot be read. */
  static PredicateValue from_decimal(const my_decimal *dec);

  /** Build a PredicateValue from a constant Item, coercing through target_field
      when the item's result category differs from the target column type. */
  static PredicateValue build_from_item(const THD *thd, const Item *item,
                                        enum_field_types target_type = MYSQL_TYPE_NULL,
                                        const Field *target_field = nullptr);

  inline bool is_null() const { return type == PredicateValueType::NULL_VALUE; }

  /** Numeric coercion accepts a numeric prefix and reports range errors. */
  static bool parse_numeric(const std::string &s, double &out) {
    char *end{nullptr};
    const int saved_errno = errno;
    errno = 0;
    const double value = std::strtod(s.c_str(), &end);
    const bool ok = end != s.c_str() && errno != ERANGE;
    errno = saved_errno;
    if (ok) out = value;
    return ok;
  }

  static double stod_or_zero(const std::string &s) {
    double value{0.0};
    parse_numeric(s, value);
    return value;
  }

  inline int64 as_int() const {
    switch (type) {
      case PredicateValueType::INT64:
        return int_value;
      case PredicateValueType::DOUBLE:
        return static_cast<int64>(double_value);
      case PredicateValueType::DECIMAL:
      case PredicateValueType::STRING:
        return static_cast<int64>(stod_or_zero(string_value));
      default:
        return 0;
    }
  }

  inline double as_double() const {
    switch (type) {
      case PredicateValueType::INT64:
        return unsigned_int64 ? static_cast<double>(static_cast<uint64_t>(int_value)) : static_cast<double>(int_value);
      case PredicateValueType::DOUBLE:
        return double_value;
      case PredicateValueType::DECIMAL:
      case PredicateValueType::STRING:
        return stod_or_zero(string_value);
      default:
        return 0.0;
    }
  }

  inline std::string as_string() const {
    switch (type) {
      case PredicateValueType::INT64:
        return unsigned_int64 ? std::to_string(static_cast<uint64_t>(int_value)) : std::to_string(int_value);
      case PredicateValueType::DOUBLE:
        return std::to_string(double_value);
      case PredicateValueType::DECIMAL:
      case PredicateValueType::STRING:
        return string_value;
      default:
        return "";
    }
  }

  /**
    Exact three-way compare of two decimal strings, via my_decimal.

    DECIMAL values are carried here as the exact text my_decimal2string()
    produced, but every comparison used to go through std::stod: two DECIMALs
    differing beyond double's 15 significant digits then read as equal, and
    since this is the row filter rather than a cost estimate, `= <wide value>`
    returned its neighbour as well. Defined out of line so my_decimal.h does
    not have to be included here.

    @param ok  set false when either side does not parse as a decimal; the
               caller then falls back to its previous behaviour.
    @return <0, 0, >0 like memcmp.
  */
  static int compare_decimal_strings(const std::string &lhs, const std::string &rhs, bool *ok);

  /** True when this pair can be compared exactly in the decimal domain. */
  inline bool decimal_exact_pair(const PredicateValue &other) const {
    const bool lhs_dec = type == PredicateValueType::DECIMAL;
    const bool rhs_dec = other.type == PredicateValueType::DECIMAL;
    if (!lhs_dec && !rhs_dec) return false;
    // A DOUBLE operand is already approximate, so routing it through decimal
    // would only move the rounding, not remove it. INT64 converts exactly.
    auto exact_side = [](PredicateValueType t) {
      return t == PredicateValueType::DECIMAL || t == PredicateValueType::INT64;
    };
    return exact_side(type) && exact_side(other.type);
  }

  inline bool try_as_numeric(double &out) const {
    switch (type) {
      case PredicateValueType::INT64:
        out = unsigned_int64 ? static_cast<double>(static_cast<uint64_t>(int_value)) : static_cast<double>(int_value);
        return true;
      case PredicateValueType::DOUBLE:
        out = double_value;
        return true;
      case PredicateValueType::DECIMAL:
      case PredicateValueType::STRING:
        return parse_numeric(string_value, out);
      default:
        return false;
    }
  }

  inline bool operator==(const PredicateValue &other) const {
    if (type == PredicateValueType::NULL_VALUE || other.type == PredicateValueType::NULL_VALUE) return false;

    if (decimal_exact_pair(other)) {
      bool ok{false};
      const int cmp = compare_decimal_strings(as_string(), other.as_string(), &ok);
      if (ok) return cmp == 0;
    }

    if (type == other.type) {
      switch (type) {
        case PredicateValueType::NULL_VALUE:
          return true;
        case PredicateValueType::INT64:
          return int_value == other.int_value;
        case PredicateValueType::DOUBLE:
          return double_value == other.double_value;
        case PredicateValueType::DECIMAL: {
          double lhs{0.0};
          double rhs{0.0};
          if (try_as_numeric(lhs) && other.try_as_numeric(rhs)) {
            return lhs == rhs;
          }
          return string_value == other.string_value;
        }
        case PredicateValueType::STRING: {
          const CHARSET_INFO *cs = collation != nullptr ? collation : other.collation;
          if (cs != nullptr && cs->coll != nullptr && cs->coll->strnncollsp != nullptr) {
            const auto *lhs_ptr = reinterpret_cast<const uchar *>(string_value.data());
            const auto *rhs_ptr = reinterpret_cast<const uchar *>(other.string_value.data());
            return cs->coll->strnncollsp(cs, lhs_ptr, string_value.size(), rhs_ptr, other.string_value.size()) == 0;
          }
          return string_value == other.string_value;
        }
        default:
          return false;
      }
    }

    double lhs{0.0};
    double rhs{0.0};
    if (try_as_numeric(lhs) && other.try_as_numeric(rhs)) {
      return lhs == rhs;
    }
    // Fallback: compare as strings when types differ and numeric coercion fails.
    return as_string() == other.as_string();
  }

  inline bool operator<(const PredicateValue &other) const {
    if (type == PredicateValueType::NULL_VALUE || other.type == PredicateValueType::NULL_VALUE) return false;

    if (decimal_exact_pair(other)) {
      bool ok{false};
      const int cmp = compare_decimal_strings(as_string(), other.as_string(), &ok);
      if (ok) return cmp < 0;
    }

    if (type == other.type) {
      switch (type) {
        case PredicateValueType::INT64:
          // Either side tagged unsigned means the pair came from a BIGINT
          // UNSIGNED column; compare in the unsigned domain so that values at
          // or above 2^63 order above the small positives instead of below.
          if (unsigned_int64 || other.unsigned_int64)
            return static_cast<uint64_t>(int_value) < static_cast<uint64_t>(other.int_value);
          return int_value < other.int_value;
        case PredicateValueType::DOUBLE:
          return double_value < other.double_value;
        case PredicateValueType::DECIMAL: {
          double lhs{0.0};
          double rhs{0.0};
          if (try_as_numeric(lhs) && other.try_as_numeric(rhs)) {
            return lhs < rhs;
          }
          return string_value < other.string_value;
        }
        case PredicateValueType::STRING: {
          const CHARSET_INFO *cs = collation != nullptr ? collation : other.collation;
          if (cs != nullptr && cs->coll != nullptr && cs->coll->strnncollsp != nullptr) {
            const auto *lhs_ptr = reinterpret_cast<const uchar *>(string_value.data());
            const auto *rhs_ptr = reinterpret_cast<const uchar *>(other.string_value.data());
            return cs->coll->strnncollsp(cs, lhs_ptr, string_value.size(), rhs_ptr, other.string_value.size()) < 0;
          }
          return string_value < other.string_value;
        }
        default:
          return false;
      }
    }

    double lhs{0.0};
    double rhs{0.0};
    if (try_as_numeric(lhs) && other.try_as_numeric(rhs)) {
      return lhs < rhs;
    }
    // Fallback: compare as strings when types differ and numeric coercion fails.
    return as_string() < other.as_string();
  }

  inline bool operator<=(const PredicateValue &other) const { return *this < other || *this == other; }

  // > and >= must not be spelled as the negation of <= / <.  operator< and
  // operator== return false when either side is NULL, so `!(*this <= other)`
  // reported a NULL operand as greater than every value and turned
  // `col > x` / `col >= x` into "matches every row" for a column the value
  // extractor cannot decode (BIT, JSON, GEOMETRY).  A NULL comparison is
  // UNKNOWN, which the WHERE boundary treats as no match, so both spell FALSE.
  inline bool operator>(const PredicateValue &other) const {
    if (type == PredicateValueType::NULL_VALUE || other.type == PredicateValueType::NULL_VALUE) return false;
    return other < *this;
  }

  inline bool operator>=(const PredicateValue &other) const {
    if (type == PredicateValueType::NULL_VALUE || other.type == PredicateValueType::NULL_VALUE) return false;
    return !(*this < other);
  }

  inline bool operator!=(const PredicateValue &other) const { return !(*this == other); }
};

class Predicate {
 public:
  struct SHANNON_ALIGNAS ColumnBatch {
    std::vector<const uchar *> column_ptrs;  // Starting addr for each column
    std::vector<size_t> column_strides;      // Stride (in bytes) for each column
    std::vector<bool> column_nulls;          // Whether each column contains NULLs
    size_t num_rows;                         // Batch size
  };

  Predicate(PredicateOperator oper, bool compound = false) : m_oper(oper), m_compound_pred(compound) {}

  virtual ~Predicate() = default;

  /** Three-valued evaluation (SQL semantics): TRUE_VALUE / FALSE_VALUE / UNKNOWN. */
  virtual TruthValue evaluate(const uchar *&input_value) const = 0;

  virtual void evaluate(const std::vector<const uchar *> &input_values, bit_array_t &result,
                        size_t batch_num = 8) const = 0;

  virtual std::vector<uint32> get_columns() const = 0;

  virtual std::unique_ptr<Predicate> clone() const = 0;

  virtual std::string to_string() const = 0;

  /**
   * Structural identity, used to recognise a condition that is already
   * represented in a predicate tree (e.g. the same WHERE item reaching a scan
   * both as an index range and as a pushed-down filter). This is not SQL
   * equality: two IS NULL predicates on the same column are the same predicate.
   */
  virtual bool equals(const Predicate &other) const = 0;

  virtual bool is_compound() const { return m_compound_pred; }

  virtual double estimate_selectivity(const StorageIndex *storage_index = nullptr) const = 0;

  PredicateOperator m_oper;  // AND, OR, NOT
  bool m_compound_pred{false};
};

/**
 * Simple predicate: single column comparison
 * Examples: age > 25, name = 'Alice'
 */
class Simple_Predicate : public Predicate {
 public:
  // MySQL LIKE semantics are prepared by the optimizer. Dictionary bindings
  // belong to execution and are refreshed separately as dictionaries grow.
  Simple_Predicate(uint32 col_id, PredicateOperator op_type, const PredicateValue &val, enum_field_types type,
                   const CHARSET_INFO *charset, int escape);

  Simple_Predicate(uint32 col_id, PredicateOperator op_type, const PredicateValue &val,
                   enum_field_types type = MYSQL_TYPE_NULL)
      : Predicate(op_type, false), column_id(col_id), value(val), column_type(type) {
    init_regex_if_needed();
  }

  // BETWEEN constructor
  Simple_Predicate(uint32 col_id, const PredicateValue &min_val, const PredicateValue &max_val,
                   enum_field_types type = MYSQL_TYPE_NULL)
      : Predicate(PredicateOperator::BETWEEN, false),
        column_id(col_id),
        value(min_val),
        value2(max_val),
        column_type(type) {}

  // IN constructor
  Simple_Predicate(uint32 col_id, const std::vector<PredicateValue> &values, bool is_not_in = false,
                   enum_field_types type = MYSQL_TYPE_NULL)
      : Predicate(is_not_in ? PredicateOperator::NOT_IN : PredicateOperator::IN, false),
        column_id(col_id),
        value_list(values),
        column_type(type) {}

  Simple_Predicate(const Simple_Predicate &other)
      : Predicate(other.m_oper, false),
        column_id(other.column_id),
        column_name(other.column_name),
        value(other.value),
        value2(other.value2),
        value_list(other.value_list),
        field_meta(other.field_meta.load(std::memory_order_acquire)),
        low_order(other.low_order.load(std::memory_order_acquire)),
        column_type(other.column_type.load(std::memory_order_acquire)),
        m_like_oper(other.m_like_oper),
        m_literal_like(prepare_literal_like()),
        m_dictionary_cache(other.m_dictionary_cache) {
    // Regex will be lazily initialized if needed
  }

  // Evaluation implementation
  TruthValue evaluate(const uchar *&input_value) const override;
  /** Length-aware scalar evaluation for varlen payloads that are not NUL-terminated. */
  TruthValue evaluate(const uchar *input_value, size_t input_length) const;
  void evaluate(const std::vector<const uchar *> &input_values, bit_array_t &result,
                size_t batch_num = 8) const override;
  void evaluate(const std::vector<const uchar *> &col_data, size_t num_rows, bit_array_t &result);

  // Helper methods
  std::vector<uint32> get_columns() const override { return {column_id}; }

  std::unique_ptr<Predicate> clone() const override { return std::make_unique<Simple_Predicate>(*this); }

  std::string to_string() const override;
  bool equals(const Predicate &other) const override;
  double estimate_selectivity(const StorageIndex *storage_index = nullptr) const override;

  /**
   * The inclusive integer range [low, high] this comparison selects inside
   * [domain_min, domain_max], or nullopt when it is not a single range
   * (NOT_EQUAL, IN, LIKE, a non-integer bound) and the caller has to evaluate
   * row by row. An impossible range comes back as low > high, which matches
   * nothing.
   */
  std::optional<std::pair<int64_t, int64_t>> integer_range(int64_t domain_min, int64_t domain_max) const;

 public:
  uint32 column_id{UINT32_MAX};            // Column index
  std::string column_name;                 // "table.column" for EXPLAIN display
  PredicateValue value;                    // Comparison value
  PredicateValue value2;                   // Second value (for BETWEEN)
  std::vector<PredicateValue> value_list;  // Value list (for IN)

  // Lazy evaluation cache, set once during Imcu::evaluate_simple_predicate_vectorized.
  // The values are invariant for a given column, so they are stored as atomics
  // to avoid a data race when the same predicate tree is evaluated in parallel.
  mutable std::atomic<Field *> field_meta{nullptr};                    // using the field meta.
  mutable std::atomic<bool> low_order{false};                          // low order.
  mutable std::atomic<enum_field_types> column_type{MYSQL_TYPE_NULL};  // Column type

  /** Bind MySQL field metadata and set column_name, e.g. "t1.grp_low". */
  void set_column_name_from_field(const Field *field);

  // Views borrow value.string_value. Copies must bind them to their own storage.
  struct LiteralLikePattern {
    std::string_view pattern;
    std::string_view chunks[8];
    size_t count{0};

    bool prepare(const CHARSET_INFO *charset, int escape, std::string_view pat);
    bool matches(std::string_view text) const;
  };
  std::optional<LiteralLikePattern> literal_like_pattern() const { return m_literal_like; }

  bool has_mysql_like() const { return m_like_oper.has_value(); }

  // Prefix membership carries its width in the otherwise unused scalar operand.
  int prefix_length() const {
    if (m_oper != PredicateOperator::IN || value.type != PredicateValueType::INT64 || value.int_value <= 0 ||
        value.int_value > 255)
      return 0;
    return static_cast<int>(value.int_value);
  }

  std::shared_ptr<const std::vector<uint8_t>> dictionary_mask(const std::shared_ptr<Compress::Dictionary> &dictionary,
                                                              size_t max_entries = size_t{1} << 22) const;

 private:
  TruthValue evaluate_impl(const uchar *input_value, size_t input_length, bool has_input_length) const;
  PredicateValue extract_value(const uchar *data, bool low_order = false, size_t data_length = 0,
                               bool has_data_length = false) const;
  bool evaluate_like(const std::string &str, const std::string &pattern) const;
  bool evaluate_regexp(const std::string &str, const std::string &pattern) const;

  // Fast-path LIKE evaluation without regex
  bool evaluate_like_fast(const std::string &str, const std::string &pattern, PatternType type) const;
  PatternType analyze_pattern(const std::string &pattern) const;
  std::string pattern_to_regex(const std::string &pattern) const;

  // Regex compilation (lazy initialization)
  void init_regex_if_needed() const;
  const std::regex &get_regex() const;
  const std::regex &get_like_regex() const;

  void evaluate_int32_vectorized(const std::vector<const uchar *> &col_data, size_t num_rows, bit_array_t &result);
  void evaluate_int64_vectorized(const std::vector<const uchar *> &col_data, size_t num_rows, bit_array_t &result);
  void evaluate_double_vectorized(const std::vector<const uchar *> &col_data, size_t num_rows, bit_array_t &result);
  void evaluate_decimal_vectorized(const std::vector<const uchar *> &col_data, size_t num_rows, bit_array_t &result);
  void evaluate_decimal_native(const std::vector<const uchar *> &col_data, size_t num_rows, bit_array_t &result,
                               const Field *field);

  /**
   * Batch evaluator for the fixed-width storage layouts (DATE, DATETIME, YEAR
   * and the small integers). `pack` converts this predicate's bound(s) into the
   * column's on-disk integer image once per batch and `read` decodes a cell the
   * same way, so the per-row loop has neither a Field call nor a PredicateValue
   * dispatch.
   *
   * Both are defined in predicate.cpp: only that translation unit instantiates
   * them.
   */
  template <class Read, class Pack>
  bool EvaluateOrderedBatch(const std::vector<const uchar *> &cells, size_t rows, bit_array_t &result, Read read,
                            Pack pack) const;
  template <class Read>
  bool EvaluateOrderedBatch(const std::vector<const uchar *> &cells, size_t rows, bit_array_t &result, Read read,
                            int64_t lower, int64_t upper) const;

  /**
   * Evaluates a batch of values for a specific storage type.
   * @param type The field type.
   * @param cells The vector of cell pointers.
   * @param rows The number of rows.
   * @param result The result bit array.
   * @return true if the evaluation was successful, false otherwise.
   */
  bool EvaluateStorageBatch(enum_field_types type, const std::vector<const uchar *> &cells, size_t rows,
                            bit_array_t &result) const;

  // Bound packers. Each returns false when the bound cannot be represented
  // exactly in the target image, in which case the generic comparator runs.

  /* Fixed integer shapes decode with a type selected once per batch. Unlike the
   * generic scalar path, these loops have no Field calls or PredicateValue cells.
   */
  static bool IntegerBound(const PredicateValue &value, int64_t &bound);

  /** NEWDATE stores (year << 9) | (month << 5) | day, in three little-endian
   bytes. Its integer order agrees with YYYYMMDD, including zero components
   and dates accepted under ALLOW_INVALID_DATES. Convert exact bounds once;
   do not construct a PredicateValue or dispatch through Field for each row.
   */
  static bool PackDateBound(const PredicateValue &value, int64_t &packed);

  /**
   * Packs a year value into the column's on-disk integer image.
   * @param value The predicate value to pack.
   * @param packed The packed integer image.
   * @return true if the bound can be represented exactly, false otherwise.
   */
  static bool PackYearBound(const PredicateValue &value, int64_t &packed);

  /**
   * Packs a DATETIME0 value into the column's on-disk integer image.
   * @param value The predicate value to pack.
   * @param packed The packed integer image.
   * @return true if the bound can be represented exactly, false otherwise.
   */
  static bool PackDatetime0Bound(const PredicateValue &value, int64_t &packed);

  // Cell readers for the same layouts.
  static int64_t ReadDatetime0(const uchar *cell);

  template <bool Unsigned, bool LowByteFirst>
  static int64_t ReadShort(const uchar *cell);

  /**
    The bound(s) in the column's own (precision, scale), so a DECIMAL cell
    compares with memcmp the way Field_new_decimal::cmp() does.

    One column for a predicate's lifetime, so the first call decides and later
    calls ignore `field`. Resolved once, like field_meta.

    @return the packed size in bytes, or 0 when the bounds do not encode exactly
            and the decoding path has to run instead.
  */
  size_t packed_decimal_bounds(const Field *field) const;

  /** Compare packed DECIMAL cells against the packed bound(s), no decode. */
  void evaluate_decimal_packed(const std::vector<const uchar *> &col_data, size_t num_rows, bit_array_t &result);

  /// Widest my_decimal binary form: DECIMAL(65,30) packs into 30 bytes.
  static constexpr size_t kMaxDecimalBinarySize{32};
  mutable uchar m_packed_lower_bound[kMaxDecimalBinarySize]{};
  mutable uchar m_packed_upper_bound[kMaxDecimalBinarySize]{};
  /// Written once, under m_packed_flag: the size of the bound(s), or 0 when they
  /// do not encode exactly -- which is also the value before that write.
  mutable size_t m_packed_bin_size{0};
  mutable std::once_flag m_packed_flag;

  // Cached regex objects
  mutable std::unique_ptr<std::regex> m_regex;
  mutable std::unique_ptr<std::regex> m_like_regex;
  mutable std::once_flag m_regex_flag;
  mutable std::once_flag m_like_flag;
  mutable PatternType m_pattern_type{PatternType::EXACT};
  mutable std::once_flag m_pattern_flag;

  struct LikeOper {
    const CHARSET_INFO *charset;
    int escape;
    bool trim_char_padding;
  };

  std::optional<LiteralLikePattern> prepare_literal_like() const;
  bool matches_mysql_like(std::string_view text) const;
  std::optional<LikeOper> m_like_oper;
  std::optional<LiteralLikePattern> m_literal_like;

  // Clones share this cache: parallel lookup workers evaluate the same
  // predicate over one column dictionary, so only one of them builds the mask.
  struct DictionaryMaskCache {
    std::mutex mutex;
    uint64_t generation{0};
    std::shared_ptr<Compress::Dictionary> dictionary;
    std::shared_ptr<const std::vector<uint8_t>> mask;
  };
  mutable std::shared_ptr<DictionaryMaskCache> m_dictionary_cache{std::make_shared<DictionaryMaskCache>()};
};

/**
 * Compound predicate: logical combinations
 * Examples: (age > 25 AND city = 'Beijing') OR (salary > 10000)
 */
class Compound_Predicate : public Predicate {
 public:
  Compound_Predicate(PredicateOperator op_type) : Predicate(op_type, true) {}

  /**
   * Add child predicate
   */
  inline void add_child(std::unique_ptr<Predicate> child) { children.push_back(std::move(child)); }

  // Evaluation implementation
  TruthValue evaluate(const uchar *&input_value) const override;
  void evaluate(const std::vector<const uchar *> &input_values, bit_array_t &result,
                size_t batch_num = 8) const override;
  // Helper methods
  std::vector<uint32> get_columns() const override;
  std::unique_ptr<Predicate> clone() const override;
  std::string to_string() const override;
  bool equals(const Predicate &other) const override;
  double estimate_selectivity(const StorageIndex *storage_index = nullptr) const override;

  std::vector<std::unique_ptr<Predicate>> children;
};

/**
 * Predicate Builder (Builder pattern)
 */
class Predicate_Builder {
 public:
  static std::unique_ptr<Simple_Predicate> create_simple(uint32 col_id, PredicateOperator op,
                                                         const PredicateValue &value,
                                                         enum_field_types type = MYSQL_TYPE_NULL,
                                                         const Field *field = nullptr);

  static std::unique_ptr<Simple_Predicate> create_between(uint32 col_id, const PredicateValue &min_val,
                                                          const PredicateValue &max_val,
                                                          enum_field_types type = MYSQL_TYPE_NULL,
                                                          const Field *field = nullptr);

  static std::unique_ptr<Simple_Predicate> create_in(uint32 col_id, const std::vector<PredicateValue> &values,
                                                     bool is_not_in = false, enum_field_types type = MYSQL_TYPE_NULL,
                                                     const Field *field = nullptr);

  static std::unique_ptr<Compound_Predicate> create_and(std::vector<std::unique_ptr<Predicate>> predicates);

  static std::unique_ptr<Compound_Predicate> create_or(std::vector<std::unique_ptr<Predicate>> predicates);

  static std::unique_ptr<Compound_Predicate> create_not(std::unique_ptr<Predicate> predicate);
};

// Helper: create a Simple_Predicate and set column_name from a Field pointer.
template <typename... Args>
std::unique_ptr<Simple_Predicate> make_predicate(const Field *field, Args &&...args) {
  auto p = std::make_unique<Simple_Predicate>(std::forward<Args>(args)...);
  p->set_column_name_from_field(field);
  return p;
}
}  // namespace Imcs
}  // namespace ShannonBase
#endif  //__SHANNONBASE_IMCS_PREDICATE_H__
