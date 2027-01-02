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
#include <algorithm>
#include <cstring>
#include <limits>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "storage/rapid_engine/imcs/predicate.h"

#include "myisampack.h"
#include "mysql/strings/m_ctype.h"
#include "scope_guard.h"
#include "sql-common/my_decimal.h"  // my_decimal_cmp / str2my_decimal

#include "sql/field.h"
#include "sql/item.h"
#include "sql/item_func.h"
#include "sql/strfunc.h"
#include "sql_string.h"                     // StringBuffer
#include "storage/innobase/include/univ.i"  // ut_a
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/imcs/storage0index.h"
#include "storage/rapid_engine/utils/SIMD.h"  // filter_compare_*_bitmap / filter_range_*_bitmap
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"  //bit_array_xxx

namespace ShannonBase {
namespace Imcs {

Simple_Predicate::Simple_Predicate(uint32 col_id, PredicateOperator op_type, const PredicateValue &val,
                                   enum_field_types type, const CHARSET_INFO *charset, int escape)
    : Predicate(op_type, false),
      column_id(col_id),
      value(val),
      column_type(type),
      m_like_oper(LikeOper{charset, escape, type == MYSQL_TYPE_STRING && charset != &my_charset_bin}),
      m_literal_like(prepare_literal_like()) {}

bool Simple_Predicate::LiteralLikePattern::prepare(const CHARSET_INFO *charset, int escape, std::string_view pat) {
  if (!charset || charset->mbmaxlen != 1 || !(charset->state & (MY_CS_CSSORT | MY_CS_BINSORT)) ||
      (escape > 0 && escape < 256 && pat.find(static_cast<char>(escape)) != std::string_view::npos) ||
      pat.find('_') != std::string_view::npos || pat.find('*') != std::string_view::npos)
    return false;

  pattern = pat;
  count = 0;
  while (!pat.empty()) {
    const auto wildcard = pat.find('%');
    if (wildcard != 0) {
      if (count == std::size(chunks)) return false;
      chunks[count++] = pat.substr(0, wildcard);
    }
    if (wildcard == std::string_view::npos) break;
    pat.remove_prefix(wildcard + 1);
  }
  return true;
}

namespace {
// The first and last byte have already matched. Small literals stay inline
// instead of entering the libc memcmp dispatcher for every candidate.
inline bool LiteralTailMatches(const char *text, const char *needle, size_t n) {
  if (n <= 2) return true;
  if (n <= 16) {
    for (size_t i = 1; i + 1 < n; ++i) {
      if (text[i] != needle[i]) return false;
    }
    return true;
  }
  return std::memcmp(text + 1, needle + 1, n - 2) == 0;
}

// string_view::find() is memchr(first byte) + memcmp per candidate. On short
// English text with a common first byte that is a chain of library calls per
// row. Filter 16 positions at once on the first AND last byte when the text
// is long enough for overlapping SSE loads; shorter texts scan inline instead
// of falling back to memchr.
inline size_t FindLiteral(std::string_view text, std::string_view needle) {
  const size_t n = needle.size();
  if (n == 0) return 0;
  if (text.size() < n) return std::string_view::npos;

#if defined(__SSE2__)
  if (n >= 2 && text.size() >= n + 15) {
    const __m128i first = _mm_set1_epi8(needle.front());
    const __m128i last = _mm_set1_epi8(needle.back());
    const size_t last_block = text.size() - n - 15;  // both loads stay inside text
    for (size_t pos = 0;; pos = std::min(pos + 16, last_block)) {
      const __m128i head = _mm_loadu_si128(reinterpret_cast<const __m128i *>(text.data() + pos));
      const __m128i tail = _mm_loadu_si128(reinterpret_cast<const __m128i *>(text.data() + pos + n - 1));
      unsigned mask = _mm_movemask_epi8(_mm_and_si128(_mm_cmpeq_epi8(head, first), _mm_cmpeq_epi8(tail, last)));
      for (; mask != 0; mask &= mask - 1) {
        const size_t at = pos + __builtin_ctz(mask);
        if (LiteralTailMatches(text.data() + at, needle.data(), n)) return at;
      }
      if (pos == last_block) return std::string_view::npos;
    }
  }
#endif
  const char first = needle.front();
  const char last = needle.back();
  const size_t limit = text.size() - n;
  for (size_t at = 0; at <= limit; ++at) {
    if (text[at] == first &&
        (n == 1 || (text[at + n - 1] == last && LiteralTailMatches(text.data() + at, needle.data(), n))))
      return at;
  }
  return std::string_view::npos;
}
}  // namespace

bool Simple_Predicate::LiteralLikePattern::matches(std::string_view text) const {
  if (pattern.empty()) return text.empty();
  size_t first = 0, last = count;
  if (pattern.front() != '%') {
    if (!text.starts_with(chunks[0])) return false;
    text.remove_prefix(chunks[first++].size());
    if (first == last && pattern.back() != '%') return text.empty();
  }
  if (pattern.back() != '%') {
    if (!text.ends_with(chunks[--last])) return false;
    text.remove_suffix(chunks[last].size());
  }
  for (size_t i = first; i < last; ++i) {
    const size_t found = FindLiteral(text, chunks[i]);
    if (found == std::string_view::npos) return false;
    text.remove_prefix(found + chunks[i].size());
  }
  return true;
}

std::optional<Simple_Predicate::LiteralLikePattern> Simple_Predicate::prepare_literal_like() const {
  LiteralLikePattern literal;
  if (!m_like_oper || value.is_null() || m_like_oper->trim_char_padding ||
      !literal.prepare(m_like_oper->charset, m_like_oper->escape, value.string_value))
    return std::nullopt;
  return literal;
}

bool Simple_Predicate::matches_mysql_like(std::string_view text) const {
  if (m_literal_like) return m_literal_like->matches(text);
  const auto &[charset, escape, trim_char_padding] = *m_like_oper;
  const std::string_view pattern = value.string_value;
  const char *text_begin = text.empty() ? "" : text.data();
  if (trim_char_padding) text = std::string_view(text_begin, charset->cset->lengthsp(charset, text_begin, text.size()));

  const char *pattern_begin = pattern.empty() ? "" : pattern.data();
  return my_wildcmp(charset, text_begin, text_begin + text.size(), pattern_begin, pattern_begin + pattern.size(),
                    escape, escape == '_' ? -1 : '_', escape == '%' ? -1 : '%') == 0;
}

std::shared_ptr<const std::vector<uint8_t>> Simple_Predicate::dictionary_mask(
    const std::shared_ptr<Compress::Dictionary> &dictionary, size_t max_entries) const {
  if (!dictionary || value.is_null()) return {};

  // Keep the kernel's own admission no wider than the production callers'
  // safety checks. String range comparisons remain on the scalar Item path.
  switch (m_oper) {
    case PredicateOperator::EQUAL:
    case PredicateOperator::NOT_EQUAL:
      if (m_like_oper || value.type != PredicateValueType::STRING || !field_meta.load(std::memory_order_acquire))
        return {};

      break;
    case PredicateOperator::LIKE:
    case PredicateOperator::NOT_LIKE:
      if (!m_like_oper) return {};
      break;
    case PredicateOperator::IN: {
      const int prefix = prefix_length();
      if (prefix == 0 || m_like_oper || !field_meta.load(std::memory_order_acquire)) return {};
      for (const auto &candidate : value_list) {
        if (candidate.is_null() || candidate.type != PredicateValueType::STRING ||
            candidate.string_value.size() != static_cast<size_t>(prefix))
          return {};
      }
      break;
    }
    default:
      return {};
  }

  const size_t entries = dictionary->publish_next_id();
  if (entries == 0 || entries > max_entries || entries - 1 > UINT32_MAX) return {};

  auto &cache = *m_dictionary_cache;
  std::lock_guard lock(cache.mutex);
  const uint64_t generation = dictionary->generation();
  if (cache.dictionary == dictionary && cache.mask && cache.mask->size() == entries && cache.generation == generation)
    return cache.mask;

  // Independent statements can reuse a bytewise literal mask. Keep the
  // shared working set bounded to four 1 MiB masks and short patterns.
  // A weak identity must not keep an unloaded table's dictionary alive.
  struct LiteralMask {
    std::weak_ptr<Compress::Dictionary> owner;
    uint64_t generation;
    std::string pattern;
    PredicateOperator op;
    std::shared_ptr<const std::vector<uint8_t>> mask;
  };
  static std::mutex shared_mutex;
  static LiteralMask recent[4]{};
  static size_t next{0};
  const auto literal = literal_like_pattern();
  const bool reusable = literal && literal->pattern.size() <= 256 && entries <= (size_t{1} << 20);
  if (reusable) {
    std::lock_guard shared_lock(shared_mutex);
    for (const auto &entry : recent) {
      if (!entry.mask || entry.generation != generation || entry.mask->size() != entries || entry.op != m_oper ||
          entry.pattern != literal->pattern || entry.owner.lock() != dictionary)
        continue;
      cache.generation = generation;
      cache.dictionary = dictionary;
      cache.mask = entry.mask;
      return cache.mask;
    }
  }

  try {
    auto mask = std::make_shared<std::vector<uint8_t>>(entries, 0);
    const int prefix = prefix_length();
    const bool prefix_in = prefix > 0;
    const Field *field = prefix_in ? field_meta.load(std::memory_order_acquire) : nullptr;
    const CHARSET_INFO *field_charset = field ? field->charset() : nullptr;
    const bool trim_padding =
        field != nullptr && field->type() == MYSQL_TYPE_STRING && field_charset && field_charset != &my_charset_bin;
    const auto prefix_matches = [&](std::string_view text) {
      size_t length = text.size();
      if (trim_padding) length = field_charset->cset->lengthsp(field_charset, text.data(), text.size());
      if (length < static_cast<size_t>(prefix)) return false;
      for (const auto &candidate : value_list) {
        if (candidate.string_value.size() == static_cast<size_t>(prefix) &&
            std::memcmp(text.data(), candidate.string_value.data(), prefix) == 0)
          return true;
      }
      return false;
    };
    // Batch independent slot, entry and payload loads just as the gather
    // kernel does. Compressed entries still need an owned decoded value.
    uint32 ids[32];
    std::string_view views[std::size(ids)];
    for (size_t first = 1; first < entries; first += std::size(ids)) {
      const size_t count = std::min(entries - first, std::size(ids));
      for (size_t i = 0; i < count; ++i) ids[i] = static_cast<uint32>(first + i);
      dictionary->get_views(ids, count, views);
      for (size_t i = 0; i < count; ++i) {
        std::string decoded;
        std::string_view text = views[i];
        if (text.data() == nullptr) {
          decoded = dictionary->get(ids[i]);
          text = decoded;
        }
        if (prefix_in)
          (*mask)[first + i] = prefix_matches(text);
        else
          (*mask)[first + i] =
              literal ? literal->matches(text) != (m_oper == PredicateOperator::NOT_LIKE)
                      : evaluate(reinterpret_cast<const uchar *>(text.data()), text.size()) == TruthValue::TRUE_VALUE;
      }
    }
    // A writer may publish an entry while the mask is built. Never cache a
    // mixed generation; the caller can safely evaluate the batch scalar-wise.
    if (dictionary->generation() != generation) return {};
    if (reusable) {
      LiteralMask entry{dictionary, generation, std::string(literal->pattern), m_oper, mask};
      std::lock_guard shared_lock(shared_mutex);
      recent[next] = std::move(entry);
      next = (next + 1) % std::size(recent);
    }
    cache.generation = generation;
    cache.dictionary = dictionary;
    cache.mask = std::move(mask);
    return cache.mask;
  } catch (const std::bad_alloc &) {
    return {};
  }
}

namespace {

void NormalizeEnumPredicateValue(const Field *field, PredicateValue *predicate_value) {
  if (field == nullptr || predicate_value == nullptr || predicate_value->type != PredicateValueType::STRING) return;

  const auto real_type = field->real_type();
  if (real_type != MYSQL_TYPE_ENUM && real_type != MYSQL_TYPE_SET) return;

  // Field_set is a subclass of Field_enum, so this cast is valid for both types.
  const auto *enum_field = static_cast<const Field_enum *>(field);

  if (real_type == MYSQL_TYPE_SET) {
    // SET is a comma-separated list of members that packs into a bitmask, not
    // a single ordinal, so it needs find_set() rather than find_type2() --
    // the same primitive Field_set::store() itself uses.
    const char *err_pos{nullptr};
    uint err_len{0};
    bool set_warning{false};
    const ulonglong bitmask =
        find_set(enum_field->typelib, predicate_value->string_value.data(), predicate_value->string_value.size(),
                 field->charset(), &err_pos, &err_len, &set_warning);
    // Unlike find_type2()'s "0 == not found", a bitmask of 0 is the valid
    // empty set. Use set_warning (raised only when a member fails to match)
    // to tell a genuinely unmatched label apart from "". On a bad label,
    // leave the value as a string, same as an unmatched ENUM label below --
    // the later type-mismatched STRING-vs-INT64 comparison then naturally
    // evaluates to "no match".
    if (!set_warning) *predicate_value = PredicateValue(static_cast<int64>(bitmask));
    return;
  }

  const uint ordinal = find_type2(enum_field->typelib, predicate_value->string_value.data(),
                                  predicate_value->string_value.size(), field->charset());
  if (ordinal != 0) *predicate_value = PredicateValue(static_cast<int64>(ordinal));
}
}  // namespace

namespace {
// NOTE: in my_decimal, `mask` only selects which error bits are *reported* (raised
// as an error/warning); the conversion still returns the raw E_DEC_* result. So
// these masks do not themselves make a call tolerant or strict -- exactness comes
// from every caller comparing the result against E_DEC_OK. E_DEC_TRUNCATED is not
// part of E_DEC_FATAL_ERROR, which is why kAcceptRounding and kAcceptNothing are
// numerically identical. Comparing two decimals may round; encoding a bound may
// not, because a rounded bound changes which rows match -- hence the E_DEC_OK
// checks at the call sites, not these constants.
constexpr uint kAcceptRounding = E_DEC_FATAL_ERROR & ~(E_DEC_OVERFLOW | E_DEC_BAD_NUM);
constexpr uint kAcceptNothing = E_DEC_FATAL_ERROR & ~(E_DEC_OVERFLOW | E_DEC_BAD_NUM | E_DEC_TRUNCATED);
constexpr uint kAcceptRoundingAndBadNum = E_DEC_FATAL_ERROR & ~E_DEC_OVERFLOW;
}  // namespace

int PredicateValue::compare_decimal_strings(const std::string &lhs, const std::string &rhs, bool *ok) {
  if (ok) *ok = false;
  if (lhs.empty() || rhs.empty()) return 0;

  my_decimal lhs_dec;
  my_decimal rhs_dec;
  const int lhs_rc = str2my_decimal(kAcceptRounding, lhs.data(), lhs.size(), &my_charset_numeric, &lhs_dec);
  if (lhs_rc != E_DEC_OK) return 0;

  const int rhs_rc = str2my_decimal(kAcceptRounding, rhs.data(), rhs.size(), &my_charset_numeric, &rhs_dec);
  if (rhs_rc != E_DEC_OK) return 0;

  if (ok) *ok = true;
  return my_decimal_cmp(&lhs_dec, &rhs_dec);
}

PredicateValue PredicateValue::from_decimal(const my_decimal *dec) {
  if (dec == nullptr) return null_value();

  StringBuffer<DECIMAL_MAX_STR_LENGTH + 1> str_buf;
  if (my_decimal2string(E_DEC_FATAL_ERROR, dec, &str_buf) != E_DEC_OK) return null_value();

  return PredicateValue(std::string(str_buf.ptr(), str_buf.length()), PredicateValueType::DECIMAL);
}

/** Build a PredicateValue from a constant Item. */
namespace {
/** A DECIMAL constant as a PredicateValue, keeping the item's own exact digits
  rather than the column's. */
PredicateValue DecimalItemValue(Item *item) {
  my_decimal dec_buf;
  return PredicateValue::from_decimal(item->val_decimal(&dec_buf));
}
}  // namespace

PredicateValue PredicateValue::build_from_item(const THD *thd, const Item *item, enum_field_types target_type,
                                               const Field *target_field) {
  (void)thd;
  // Test SQL NULL before Field conversion: val_str(NULL) writes nothing and
  // otherwise leaves the previous row's bytes looking like a valid bound.
  if (!item || target_type == MYSQL_TYPE_NULL || !item->const_item() || const_cast<Item *>(item)->is_null())
    return PredicateValue::null_value();

  if (target_type != MYSQL_TYPE_NULL && target_field) {
    Field *mutable_target_field = const_cast<Field *>(target_field);
    Item_result item_result_type = item->result_type();
    Item_result target_result_type;

    if (target_field->real_type() == MYSQL_TYPE_ENUM || target_field->real_type() == MYSQL_TYPE_SET) {
      target_result_type = INT_RESULT;
    } else {
      switch (target_type) {
        case MYSQL_TYPE_FLOAT:
        case MYSQL_TYPE_DOUBLE:
        case MYSQL_TYPE_DECIMAL:
        case MYSQL_TYPE_NEWDECIMAL:
          // Decides only whether the constant needs converting; a DECIMAL target
          // still returns exact digits below.
          target_result_type = REAL_RESULT;
          break;
        case MYSQL_TYPE_VARCHAR:
        case MYSQL_TYPE_STRING:
        case MYSQL_TYPE_VAR_STRING:
          target_result_type = STRING_RESULT;
          break;
        default:
          target_result_type = INT_RESULT;
      }
    }

    if (item_result_type !=
        target_result_type) {  // convert item_type to target_field type. such as datetime op '2022-12-12'
      type_conversion_status store_result{TYPE_OK};
      Item *mutable_item = const_cast<Item *>(item);
      ShannonBase::Utils::ColumnMapGuard write_guard(mutable_target_field->table,
                                                     ShannonBase::Utils::ColumnMapGuard::TYPE::WRITE);
      // store() leaves the NULL bit as it found it, so a bit left by the previous
      // statement's row would make the !is_null() guard below reject a good value.
      const bool had_null_bit = mutable_target_field->is_nullable() && mutable_target_field->is_null();
      mutable_target_field->set_notnull();
      auto restore_null_bit = create_scope_guard([mutable_target_field, had_null_bit]() {
        if (had_null_bit) mutable_target_field->set_null();
      });

      switch (item_result_type) {
        case INT_RESULT:
          store_result = mutable_target_field->store(mutable_item->val_int(), item->unsigned_flag);
          break;
        case REAL_RESULT:
          store_result = mutable_target_field->store(mutable_item->val_real());
          break;
        case STRING_RESULT: {
          String str_buf;
          if (String *str = mutable_item->val_str(&str_buf))
            store_result = mutable_target_field->store(str->ptr(), str->length(), str->charset());
        } break;
        case DECIMAL_RESULT: {
          my_decimal decimal_buf;
          if (my_decimal *dec = mutable_item->val_decimal(&decimal_buf))
            store_result = mutable_target_field->store_decimal(dec);
        } break;
        default:
          // ROW_RESULT / INVALID_RESULT have no scalar Field representation.
          // Decline the conversion rather than aborting the server.
          return PredicateValue::null_value();
      }

      if (store_result == TYPE_OK && !mutable_target_field->is_null()) {
        if (target_result_type == INT_RESULT) {
          int64 int_value = mutable_target_field->val_int();
          return PredicateValue(int_value);
        }
        // A DECIMAL target keeps its exact digits whatever the mapping above
        // chose, so the predicate need not decode each cell to compare.
        if (target_result_type == DECIMAL_RESULT || target_type == MYSQL_TYPE_NEWDECIMAL ||
            target_type == MYSQL_TYPE_DECIMAL) {
          my_decimal dec_buf;
          return PredicateValue::from_decimal(mutable_target_field->val_decimal(&dec_buf));
        }
        if (target_result_type == REAL_RESULT) {
          double real_value = mutable_target_field->val_real();
          return PredicateValue(real_value);
        }

        if (target_result_type == STRING_RESULT) {
          String str_buf;
          String *str = mutable_target_field->val_str(&str_buf);
          std::string string_value = str ? std::string(str->ptr(), str->length()) : "";
          return PredicateValue(string_value);
        }
      }
    }
  }

  switch (item->type()) {
    case Item::INT_ITEM: {
      auto *int_item = const_cast<Item_int *>(static_cast<const Item_int *>(item));
      return PredicateValue(static_cast<int64>(int_item->val_int()));
    } break;
    case Item::REAL_ITEM: {
      auto *float_item = const_cast<Item_float *>(static_cast<const Item_float *>(item));
      return PredicateValue(float_item->val_real());
    } break;
    case Item::DECIMAL_ITEM:
      return DecimalItemValue(const_cast<Item *>(item));
    case Item::STRING_ITEM: {
      auto *string_item = const_cast<Item_string *>(static_cast<const Item_string *>(item));
      String *str = string_item->val_str(nullptr);
      return str ? PredicateValue(std::string(str->ptr(), str->length())) : PredicateValue::null_value();
    } break;
    case Item::NULL_ITEM:
      return PredicateValue::null_value();

      break;
    case Item::FUNC_ITEM: {
      // Try to evaluate the function
      auto *func = const_cast<Item_func *>(static_cast<const Item_func *>(item));
      if (func->result_type() == INT_RESULT) {
        return PredicateValue(static_cast<int64>(func->val_int()));
      } else if (func->result_type() == DECIMAL_RESULT) {
        return DecimalItemValue(func);
      } else if (func->result_type() == REAL_RESULT) {
        return PredicateValue(func->val_real());
      } else if (func->result_type() == STRING_RESULT) {
        String str_buf;
        String *str = func->val_str(&str_buf);
        if (str) {
          return PredicateValue(std::string(str->ptr(), str->length()));
        }
      }

      return PredicateValue::null_value();
    } break;
    default:
      // For other types, try generic evaluation
      if (item->result_type() == INT_RESULT) {
        return PredicateValue(static_cast<int64>(const_cast<Item *>(item)->val_int()));
      } else if (item->result_type() == DECIMAL_RESULT) {
        // Reached by a constant that arrives wrapped -- an Item_cache built for
        // BETWEEN, say -- which does not match DECIMAL_ITEM above.
        return DecimalItemValue(const_cast<Item *>(item));
      } else if (item->result_type() == REAL_RESULT) {
        return PredicateValue(const_cast<Item *>(item)->val_real());
      } else if (item->result_type() == STRING_RESULT) {
        String str_buf;
        String *str = const_cast<Item *>(item)->val_str(&str_buf);
        if (str) {
          return PredicateValue(std::string(str->ptr(), str->length()));
        }
      }

      return PredicateValue::null_value();
  }
}

void Simple_Predicate::set_column_name_from_field(const Field *field) {
  if (field != nullptr) {
    field_meta.store(const_cast<Field *>(field), std::memory_order_release);
    column_type.store(field->type(), std::memory_order_release);

    // Rapid stores ENUM values as their MySQL ordinal and SET values as their
    // member bitmask. Normalize valid ENUM/SET labels once when the predicate
    // is bound so scalar/vector evaluation sees the same representation on
    // both sides of the comparison.
    NormalizeEnumPredicateValue(field, &value);
    NormalizeEnumPredicateValue(field, &value2);
    for (auto &entry : value_list) NormalizeEnumPredicateValue(field, &entry);
  }

  if (field != nullptr && field->table != nullptr) {
    column_name = std::string(field->table->alias) + "." + field->field_name;
  }
}

void Simple_Predicate::init_regex_if_needed() const {
  if (m_oper == PredicateOperator::REGEXP || m_oper == PredicateOperator::NOT_REGEXP) {
    get_regex();  // Force compilation
  } else if (m_oper == PredicateOperator::LIKE || m_oper == PredicateOperator::NOT_LIKE) {
    get_like_regex();                    // Force compilation
    analyze_pattern(value.as_string());  // Analyze for fast path
  }
}

const std::regex &Simple_Predicate::get_regex() const {
  std::call_once(m_regex_flag, [this]() {
    const std::string &pattern = value.as_string();
    // Use global cache for better sharing across predicates
    m_regex = std::make_unique<std::regex>(RegexCache::instance().get(pattern));
  });
  return *m_regex;
}

const std::regex &Simple_Predicate::get_like_regex() const {
  std::call_once(m_like_flag, [this]() {
    const std::string &pattern = value.as_string();
    std::string regex_pattern = pattern_to_regex(pattern);
    m_like_regex = std::make_unique<std::regex>(RegexCache::instance().get(regex_pattern, std::regex::icase));
  });
  return *m_like_regex;
}

PatternType Simple_Predicate::analyze_pattern(const std::string &pattern) const {
  std::call_once(m_pattern_flag, [this, &pattern]() {
    const std::string &pat = pattern;
    // Check for exact match (no wildcards)
    if (pat.find('%') == std::string::npos && pat.find('_') == std::string::npos) {
      m_pattern_type = PatternType::EXACT;
      return;
    }

    if (pat.back() == '%') {  // Check for prefix pattern (starts with X, ends with %)
      size_t first_wildcard = pat.find('%');
      if (first_wildcard == pat.size() - 1) {
        size_t underscore = pat.find('_');
        if (underscore == std::string::npos) {
          m_pattern_type = PatternType::PREFIX;
          return;
        }
      }
    }

    if (pat.front() == '%') {  // Check for suffix pattern (starts with %, ends with X)
      size_t last_wildcard = pat.rfind('%');
      if (last_wildcard == 0) {
        size_t underscore = pat.find('_');
        if (underscore == std::string::npos && pat.size() > 1) {
          m_pattern_type = PatternType::SUFFIX;
          return;
        }
      }
    }

    if (pat.front() == '%' && pat.back() == '%') {  // Check for contains pattern (%X%)
      size_t first_wildcard = pat.find('%', 1);
      if (first_wildcard == pat.size() - 1) {
        size_t underscore = pat.find('_');
        if (underscore == std::string::npos && pat.size() > 2) {
          m_pattern_type = PatternType::CONTAINS;
          return;
        }
      }
    }

    m_pattern_type = PatternType::COMPLEX;
  });

  return m_pattern_type;
}

std::string Simple_Predicate::pattern_to_regex(const std::string &pattern) const {
  std::string escaped;
  escaped.reserve(pattern.size() * 2);

  for (char c : pattern) {
    switch (c) {
      case '%':
        escaped += ".*";
        break;
      case '_':
        escaped += ".";
        break;
      case '.':
      case '*':
      case '+':
      case '?':
      case '|':
      case '(':
      case ')':
      case '[':
      case ']':
      case '{':
      case '}':
      case '^':
      case '$':
      case '\\':
        escaped += '\\';
        escaped += c;
        break;
      default:
        escaped += c;
    }
  }

  return escaped;
}

bool Simple_Predicate::evaluate_like_fast(const std::string &str, const std::string &pattern, PatternType type) const {
  switch (type) {
    case PatternType::EXACT:
      return str == pattern;
    case PatternType::PREFIX: {
      // pattern ends with '%'
      std::string prefix = pattern.substr(0, pattern.size() - 1);
      return str.compare(0, prefix.size(), prefix) == 0;
    }
    case PatternType::SUFFIX: {
      // pattern starts with '%'
      std::string suffix = pattern.substr(1);
      if (str.size() < suffix.size()) return false;

      return str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
    }
    case PatternType::CONTAINS: {
      // pattern is '%X%'
      std::string substr = pattern.substr(1, pattern.size() - 2);
      return str.find(substr) != std::string::npos;
    }
    default:
      return false;  // Should not reach here
  }
}

bool Simple_Predicate::evaluate_like(const std::string &str, const std::string &pattern) const {
  if (m_like_oper) return matches_mysql_like(str);
  // The byte-wise fast path cannot fold case, and the precompiled LIKE regex
  // always folds it (it is compiled before the column is known).  Use whichever
  // matches the column's collation: a case-sensitive collation gets the fast
  // path, a case-folding one gets the regex.  Previously the choice depended
  // only on the shape of the pattern, so `name LIKE 'A%'` missed 'abc' on a
  // case-insensitive collation while a complex pattern matched case-folded on a
  // binary one.
  const Field *fm = field_meta.load(std::memory_order_acquire);
  const CHARSET_INFO *cs = fm != nullptr ? fm->charset() : nullptr;
  const bool folds_case = cs != nullptr && (cs->state & MY_CS_CSSORT) == 0;

  // Fast path for simple patterns
  PatternType type = analyze_pattern(pattern);
  if (type != PatternType::COMPLEX && !folds_case) return evaluate_like_fast(str, pattern, type);

  // Complex pattern, or a case-folding collation - use cached regex
  const std::regex &re = get_like_regex();
  return std::regex_match(str, re);
}

bool Simple_Predicate::evaluate_regexp(const std::string &str, const std::string &pattern) const {
  // Use cached regex
  const std::regex &re = get_regex();
  return std::regex_search(str, re);
}

template <class Read, class Pack>
bool Simple_Predicate::EvaluateOrderedBatch(const std::vector<const uchar *> &cells, size_t rows, bit_array_t &result,
                                            Read read, Pack pack) const {
  int64_t lower{0}, upper{0};
  if (m_oper != PredicateOperator::IS_NULL && m_oper != PredicateOperator::IS_NOT_NULL && !pack(value, lower))
    return false;
  if ((m_oper == PredicateOperator::BETWEEN || m_oper == PredicateOperator::NOT_BETWEEN) && !pack(value2, upper))
    return false;
  return EvaluateOrderedBatch(cells, rows, result, read, lower, upper);
}

template <class Read>
bool Simple_Predicate::EvaluateOrderedBatch(const std::vector<const uchar *> &cells, size_t rows, bit_array_t &result,
                                            Read read, int64_t lower, int64_t upper) const {
  if (rows > cells.size() || rows > result.rows || !result.data || result.size < rows / 8 + (rows % 8 != 0))
    return false;

  // Specialize the comparison outside the row loop. Write one mask byte at a
  // time, preserving bits outside the caller's requested prefix.
  const auto evaluate = [&](auto matches) {
    for (size_t first = 0; first < rows; first += 8) {
      const size_t count = std::min<size_t>(8, rows - first);
      uint8_t mask{0};
      for (size_t lane = 0; lane < count; ++lane) {
        if (matches(cells[first + lane])) mask |= static_cast<uint8_t>(1u << lane);
      }

      const auto valid = static_cast<uint8_t>((1u << count) - 1);
      auto &byte = result.data[first / 8];
      byte = static_cast<uint8_t>((byte & ~valid) | mask);
    }
  };

  if (m_oper == PredicateOperator::IS_NULL) {
    evaluate([](const uchar *cell) { return cell == nullptr; });
    return true;
  }

  if (m_oper == PredicateOperator::IS_NOT_NULL) {
    evaluate([](const uchar *cell) { return cell != nullptr; });
    return true;
  }

  switch (m_oper) {
    case PredicateOperator::EQUAL:
      evaluate([=](const uchar *cell) { return cell && read(cell) == lower; });
      break;
    case PredicateOperator::NOT_EQUAL:
      evaluate([=](const uchar *cell) { return cell && read(cell) != lower; });
      break;
    case PredicateOperator::LESS_THAN:
      evaluate([=](const uchar *cell) { return cell && read(cell) < lower; });
      break;
    case PredicateOperator::LESS_EQUAL:
      evaluate([=](const uchar *cell) { return cell && read(cell) <= lower; });
      break;
    case PredicateOperator::GREATER_THAN:
      evaluate([=](const uchar *cell) { return cell && read(cell) > lower; });
      break;
    case PredicateOperator::GREATER_EQUAL:
      evaluate([=](const uchar *cell) { return cell && read(cell) >= lower; });
      break;
    case PredicateOperator::BETWEEN:
      evaluate([=](const uchar *cell) {
        if (!cell) return false;

        const auto date = read(cell);
        return date >= lower && date <= upper;
      });
      break;
    case PredicateOperator::NOT_BETWEEN:
      evaluate([=](const uchar *cell) {
        if (!cell) return false;

        const auto date = read(cell);
        return date < lower || date > upper;
      });
      break;
    default:
      return false;
  }

  return true;
}

bool Simple_Predicate::IntegerBound(const PredicateValue &value, int64_t &bound) {
  if (value.type != PredicateValueType::INT64 || value.unsigned_int64) return false;

  bound = value.int_value;
  return true;
}

bool Simple_Predicate::PackDateBound(const PredicateValue &value, int64_t &packed) {
  if (value.type != PredicateValueType::INT64 || value.unsigned_int64 || value.int_value < 0 ||
      value.int_value > 99991231)
    return false;

  const auto date = static_cast<uint32_t>(value.int_value);
  const uint32_t day = date % 100;
  const uint32_t month = (date / 100) % 100;
  const uint32_t year = date / 10000;
  // A numeric bound in a gap (e.g. 19950899) cannot be packed losslessly.
  // Keep the generic comparator for it rather than rounding the boundary.
  if (month > 12 || day > 31) return false;

  packed = (year << 9) | (month << 5) | day;
  return true;
}

bool Simple_Predicate::PackYearBound(const PredicateValue &value, int64_t &packed) {
  if (!IntegerBound(value, packed)) return false;

  if (packed == 0) return true;

  if (packed < 1901 || packed > 2155) return false;

  packed -= 1900;
  return true;
}

int64_t Simple_Predicate::ReadDatetime0(const uchar *cell) {
  // DATETIME2 is order-preserving big-endian, unlike the little-endian DATE.
  return (static_cast<int64_t>(cell[0]) << 32) | (static_cast<int64_t>(cell[1]) << 24) |
         (static_cast<int64_t>(cell[2]) << 16) | (static_cast<int64_t>(cell[3]) << 8) | cell[4];
}

bool Simple_Predicate::PackDatetime0Bound(const PredicateValue &value, int64_t &packed) {
  int64_t number{0};
  if (!IntegerBound(value, number) || number < 0 || number > 99991231235959LL) return false;

  const auto date = number / 1000000;
  const auto clock = number % 1000000;

  MYSQL_TIME time{};
  time.year = static_cast<uint>(date / 10000);
  time.month = static_cast<uint>((date / 100) % 100);
  time.day = static_cast<uint>(date % 100);
  time.hour = static_cast<uint>(clock / 10000);
  time.minute = static_cast<uint>((clock / 100) % 100);
  time.second = static_cast<uint>(clock % 100);
  time.time_type = MYSQL_TIMESTAMP_DATETIME;

  if (time.month > 12 || time.day > 31 || time.hour > 23 || time.minute > 59 || time.second > 59) return false;

  uchar bytes[5] = {0};
  my_datetime_packed_to_binary(TIME_to_longlong_datetime_packed(time), bytes, 0);
  packed = ReadDatetime0(bytes);
  return true;
}

template <bool Unsigned, bool LowByteFirst>
int64_t Simple_Predicate::ReadShort(const uchar *cell) {
  if constexpr (Unsigned)
    return LowByteFirst ? uint2korr(cell) : static_cast<uint16_t>(shortget(cell));
  else
    return LowByteFirst ? sint2korr(cell) : shortget(cell);
}

bool Simple_Predicate::EvaluateStorageBatch(enum_field_types type, const std::vector<const uchar *> &cells, size_t rows,
                                            bit_array_t &result) const {
  // Existing INT/BIGINT/float/DECIMAL kernels and all other layouts are left to
  // their current dispatch. In particular, dictionary IDs are not sort keys.
  if (!Utils::Util::is_datetime(type) && !Utils::Util::is_integer(type)) return false;

  const Field *field = field_meta.load(std::memory_order_acquire);
  if (!field) return false;

  const size_t width = field->pack_length();
  const bool unsigned_column = field->is_flag_set(UNSIGNED_FLAG);
  const auto evaluate_integer = [&](auto read) {
    return EvaluateOrderedBatch(cells, rows, result, read, IntegerBound);
  };

  switch (type) {
    case MYSQL_TYPE_DATE:
    case MYSQL_TYPE_NEWDATE:
      return field->real_type() == MYSQL_TYPE_NEWDATE && width == 3 &&
             EvaluateOrderedBatch(
                 cells, rows, result, [](const uchar *cell) -> int64_t { return uint3korr(cell); }, PackDateBound);
    case MYSQL_TYPE_DATETIME:
      // The scalar representation truncates fractional seconds. Comparing the
      // full fractional binary image would change its semantics, so admit fsp=0 only.
      return field->real_type() == MYSQL_TYPE_DATETIME2 && width == 5 && field->decimals() == 0 &&
             EvaluateOrderedBatch(
                 cells, rows, result, [](const uchar *cell) { return ReadDatetime0(cell); }, PackDatetime0Bound);
    case MYSQL_TYPE_YEAR:
      return width == 1 &&
             EvaluateOrderedBatch(
                 cells, rows, result, [](const uchar *cell) -> int64_t { return cell[0]; }, PackYearBound);
    case MYSQL_TYPE_TINY:
      if (width != 1) return false;

      if (unsigned_column) return evaluate_integer([](const uchar *cell) -> int64_t { return cell[0]; });
      return evaluate_integer(
          [](const uchar *cell) -> int64_t { return reinterpret_cast<const signed char *>(cell)[0]; });
    case MYSQL_TYPE_SHORT:
      if (width != 2) return false;

      if (low_order.load(std::memory_order_acquire)) {
        if (unsigned_column) return evaluate_integer([](const uchar *cell) { return ReadShort<true, true>(cell); });
        return evaluate_integer([](const uchar *cell) { return ReadShort<false, true>(cell); });
      }

      if (unsigned_column) return evaluate_integer([](const uchar *cell) { return ReadShort<true, false>(cell); });
      return evaluate_integer([](const uchar *cell) { return ReadShort<false, false>(cell); });
    case MYSQL_TYPE_INT24:
      if (width != 3) return false;

      if (unsigned_column) return evaluate_integer([](const uchar *cell) -> int64_t { return uint3korr(cell); });
      return evaluate_integer([](const uchar *cell) -> int64_t { return sint3korr(cell); });
    default:
      return false;
  }
}

namespace {
// The const vector overload's last argument is an unroll factor, not a row
// limit. SIMD fallback must evaluate only the requested prefix, including zero.
void EvaluateScalarPrefix(const Simple_Predicate &predicate, const std::vector<const uchar *> &cells, size_t rows,
                          bit_array_t &result) {
  for (size_t row = 0; row < rows; ++row) {
    const uchar *cell = cells[row];
    if (predicate.evaluate(cell) == TruthValue::TRUE_VALUE)
      Utils::Util::bit_array_set(&result, row);
    else
      Utils::Util::bit_array_reset(&result, row);
  }
}
}  // namespace

void Simple_Predicate::evaluate(const std::vector<const uchar *> &col_data, size_t num_rows, bit_array_t &result) {
  num_rows = std::min({num_rows, col_data.size(), result.rows});
  if (num_rows == 0 || !result.data) return;

  if ((m_oper == PredicateOperator::BETWEEN || m_oper == PredicateOperator::NOT_BETWEEN) && value2.is_null()) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }

  const auto type = column_type.load(std::memory_order_acquire);
  if (EvaluateStorageBatch(type, col_data, num_rows, result)) return;

  auto simd_eligible [[maybe_unused]] = [](PredicateOperator oper) -> bool {
    switch (oper) {
      case PredicateOperator::EQUAL:
      case PredicateOperator::NOT_EQUAL:
      case PredicateOperator::LESS_THAN:
      case PredicateOperator::LESS_EQUAL:
      case PredicateOperator::GREATER_THAN:
      case PredicateOperator::GREATER_EQUAL:
      case PredicateOperator::BETWEEN:
      case PredicateOperator::NOT_BETWEEN:
      case PredicateOperator::IS_NULL:
      case PredicateOperator::IS_NOT_NULL:
        return true;
      default:
        return false;
    }
  };
#if defined(SHANNON_VECTORIZE_SUPPORT)
  if (simd_eligible(m_oper)) {
    // A NULL bound must never reach the vectorized kernels: they take the
    // comparison constant through as_int()/as_double(), where NULL reads as 0 and
    // would match the rows where the column is zero. IS NULL / IS NOT NULL carry
    // no bound, so they are the only operators that may proceed. The optimizer
    // also declines to push these, and both guards are wanted: this one holds for
    // any caller, that one saves the work entirely.
    if (value.is_null() && m_oper != PredicateOperator::IS_NULL && m_oper != PredicateOperator::IS_NOT_NULL) {
      EvaluateScalarPrefix(*this, col_data, num_rows, result);
      return;
    }

    switch (type) {
      case MYSQL_TYPE_LONG:
        evaluate_int32_vectorized(col_data, num_rows, result);
        return;
      case MYSQL_TYPE_LONGLONG:
        evaluate_int64_vectorized(col_data, num_rows, result);
        return;
      case MYSQL_TYPE_DOUBLE:
      case MYSQL_TYPE_FLOAT:
        evaluate_double_vectorized(col_data, num_rows, result);
        return;
      case MYSQL_TYPE_NEWDECIMAL:
      case MYSQL_TYPE_DECIMAL:
        evaluate_decimal_vectorized(col_data, num_rows, result);
        return;
      default:
        // Unsupported type, fall back to scalar
        break;
    }
  }
#endif  // Scalar fallback: IN / NOT_IN / LIKE / REGEXP / unsupported types
  EvaluateScalarPrefix(*this, col_data, num_rows, result);
}

namespace {
// Predicate operators that map onto the SIMD comparison lattice. IN / NOT IN,
// LIKE and REGEXP have no SIMD counterpart and stay on the scalar paths.
bool ToCompareOp(PredicateOperator oper, Utils::SIMD::CompareOp *cmp_op) {
  switch (oper) {
    case PredicateOperator::EQUAL:
      *cmp_op = Utils::SIMD::CompareOp::EQ;
      return true;
    case PredicateOperator::NOT_EQUAL:
      *cmp_op = Utils::SIMD::CompareOp::NE;
      return true;
    case PredicateOperator::LESS_THAN:
      *cmp_op = Utils::SIMD::CompareOp::LT;
      return true;
    case PredicateOperator::LESS_EQUAL:
      *cmp_op = Utils::SIMD::CompareOp::LE;
      return true;
    case PredicateOperator::GREATER_THAN:
      *cmp_op = Utils::SIMD::CompareOp::GT;
      return true;
    case PredicateOperator::GREATER_EQUAL:
      *cmp_op = Utils::SIMD::CompareOp::GE;
      return true;
    default:
      return false;
  }
}

// A SIMD lane cannot stand in for a wider/fractional bound. Likewise, an
// unsigned column compared with a negative signed bound needs mixed-domain SQL
// comparison, not just a sign-bit bias of both bit patterns.
bool IntegerSimdBoundFits(const PredicateValue &bound, bool unsigned_column, size_t bytes) {
  if (bound.type != PredicateValueType::INT64) return false;

  if (bound.unsigned_int64 && bound.int_value < 0) return unsigned_column && bytes == 8;

  if (unsigned_column)
    return bound.int_value >= 0 &&
           (bytes == 8 || static_cast<uint64_t>(bound.int_value) <= std::numeric_limits<uint32_t>::max());

  return bytes == 8 || (bound.int_value >= std::numeric_limits<int32_t>::min() &&
                        bound.int_value <= std::numeric_limits<int32_t>::max());
}
}  // namespace

void Simple_Predicate::evaluate_int32_vectorized(const std::vector<const uchar *> &col_data, size_t num_rows,
                                                 bit_array_t &result) {
  // INT UNSIGNED keeps its ordering under the signed compares the instruction
  // sets offer because the SIMD layer flips the sign bit of both sides.
  const Field *cmp_field = field_meta.load(std::memory_order_acquire);
  const bool col_unsigned = cmp_field != nullptr && cmp_field->is_unsigned();
  const size_t rows = std::min({num_rows, result.rows, col_data.size()});
  const auto *cells = col_data.data();
  if (m_oper != PredicateOperator::IS_NULL && m_oper != PredicateOperator::IS_NOT_NULL &&
      (!IntegerSimdBoundFits(value, col_unsigned, 4) ||
       ((m_oper == PredicateOperator::BETWEEN || m_oper == PredicateOperator::NOT_BETWEEN) &&
        !IntegerSimdBoundFits(value2, col_unsigned, 4)))) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }
  switch (m_oper) {
    case PredicateOperator::IS_NULL:
      Utils::SIMD::filter_null_bitmap(cells, rows, false, result.data);
      return;
    case PredicateOperator::IS_NOT_NULL:
      Utils::SIMD::filter_null_bitmap(cells, rows, true, result.data);
      return;
    case PredicateOperator::BETWEEN:
    case PredicateOperator::NOT_BETWEEN:
      Utils::SIMD::filter_range_int32_bitmap(cells, rows, static_cast<int32_t>(value.as_int()),
                                             static_cast<int32_t>(value2.as_int()), col_unsigned,
                                             m_oper == PredicateOperator::NOT_BETWEEN, result.data);
      return;
    default:
      break;
  }

  Utils::SIMD::CompareOp cmp_op;
  if (!ToCompareOp(m_oper, &cmp_op)) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }

  Utils::SIMD::filter_compare_int32_bitmap(cells, rows, static_cast<int32_t>(value.as_int()), cmp_op, col_unsigned,
                                           result.data);
}

void Simple_Predicate::evaluate_int64_vectorized(const std::vector<const uchar *> &col_data, size_t num_rows,
                                                 bit_array_t &result) {
  // BIGINT UNSIGNED takes the same sign-flip route: XOR-ing the top bit is a
  // monotonic bijection onto the signed domain.
  const Field *cmp_field = field_meta.load(std::memory_order_acquire);
  const bool col_unsigned = cmp_field != nullptr && cmp_field->is_unsigned();
  const size_t rows = std::min({num_rows, result.rows, col_data.size()});
  const auto *cells = col_data.data();
  if (m_oper != PredicateOperator::IS_NULL && m_oper != PredicateOperator::IS_NOT_NULL &&
      (!IntegerSimdBoundFits(value, col_unsigned, 8) ||
       ((m_oper == PredicateOperator::BETWEEN || m_oper == PredicateOperator::NOT_BETWEEN) &&
        !IntegerSimdBoundFits(value2, col_unsigned, 8)))) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }
  switch (m_oper) {
    case PredicateOperator::IS_NULL:
      Utils::SIMD::filter_null_bitmap(cells, rows, false, result.data);
      return;
    case PredicateOperator::IS_NOT_NULL:
      Utils::SIMD::filter_null_bitmap(cells, rows, true, result.data);
      return;
    case PredicateOperator::BETWEEN:
    case PredicateOperator::NOT_BETWEEN:
      Utils::SIMD::filter_range_int64_bitmap(cells, rows, value.as_int(), value2.as_int(), col_unsigned,
                                             m_oper == PredicateOperator::NOT_BETWEEN, result.data);
      return;
    default:
      break;
  }

  Utils::SIMD::CompareOp cmp_op;
  if (!ToCompareOp(m_oper, &cmp_op)) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }

  Utils::SIMD::filter_compare_int64_bitmap(cells, rows, value.as_int(), cmp_op, col_unsigned, result.data);
}

void Simple_Predicate::evaluate_double_vectorized(const std::vector<const uchar *> &col_data, size_t num_rows,
                                                  bit_array_t &result) {
  const bool float_column = column_type.load(std::memory_order_acquire) == MYSQL_TYPE_FLOAT;
  const size_t rows = std::min({num_rows, result.rows, col_data.size()});
  const auto *cells = col_data.data();
  const auto decode = [float_column](const uchar *cell) -> double {
    if (float_column) {
      float narrow;
      memcpy(&narrow, cell, sizeof(narrow));
      return static_cast<double>(narrow);
    }

    double wide;
    memcpy(&wide, cell, sizeof(wide));
    return wide;
  };

  if (m_oper == PredicateOperator::IS_NULL || m_oper == PredicateOperator::IS_NOT_NULL) {
    Utils::SIMD::filter_null_bitmap(cells, rows, m_oper == PredicateOperator::IS_NOT_NULL, result.data);
    return;
  }

  if (m_oper == PredicateOperator::BETWEEN || m_oper == PredicateOperator::NOT_BETWEEN) {
    Utils::SIMD::filter_range_double_bitmap(cells, rows, value.as_double(), value2.as_double(),
                                            m_oper == PredicateOperator::NOT_BETWEEN, decode, result.data);
    return;
  }

  Utils::SIMD::CompareOp cmp_op;
  if (!ToCompareOp(m_oper, &cmp_op)) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }

  Utils::SIMD::filter_compare_double_bitmap(cells, rows, value.as_double(), cmp_op, decode, result.data);
}

namespace {
// double holds integers exactly up to 2^53, i.e. 15 full decimal digits
// (10^15 < 2^53 < 10^16). A DECIMAL(p,s) carries at most p significant digits,
// so p <= 15 round-trips through double without changing the comparison result.
// A null/non-decimal Field is treated as unsafe: without the declared precision
// there is nothing to prove exactness against.
constexpr uint kMaxExactDecimalDigitsInDouble{15};

bool DecimalFitsDoubleExactly(const Field *field) {
  if (field == nullptr) return false;

  if (field->type() != MYSQL_TYPE_NEWDECIMAL) return false;

  return down_cast<const Field_new_decimal *>(field)->precision <= kMaxExactDecimalDigitsInDouble;
}
}  // namespace

/**
 * DECIMAL is stored in MySQL's compact binary format (decimal_t / my_decimal).
 * No SIMD instruction can compare this format natively, so we decode each value
 * to double first via get_field_numeric<double>(), then reuse the AVX2 / NEON
 * double comparison path.
 *
 * Precision note: double has a 53-bit mantissa, so it represents integers
 * exactly only up to 2^53 -- about 15 significant decimal digits. MySQL DECIMAL
 * supports up to 65. Above that width two distinct DECIMAL values can round to
 * the same double, which does not merely blur a cost estimate: this is the row
 * filter itself, so `= 1234567890123456.78` would match a neighbouring value
 * and a range boundary would fall on the wrong side. Anything wider than double
 * can hold exactly therefore takes the exact scalar path below; only DECIMALs
 * that round-trip through double losslessly use the SIMD comparison.
 *
 * (The IMCU zone map does not need the same guard -- can_skip_simple_predicate()
 * already refuses to prune any DECIMAL column for this very reason.)
 */
namespace {
/** Encode one bound into a column's (precision, scale), or false when it does
  not fit exactly. */
bool PackDecimalBound(const PredicateValue &bound, int precision, int scale, uchar *out) {
  my_decimal dec;
  switch (bound.type) {
    case PredicateValueType::DECIMAL:
    case PredicateValueType::STRING:
      if (bound.string_value.empty()) return false;

      if (str2my_decimal(kAcceptNothing, bound.string_value.data(), bound.string_value.size(), &my_charset_numeric,
                         &dec) != E_DEC_OK)
        return false;

      break;
    case PredicateValueType::INT64:
      if (int2my_decimal(kAcceptNothing, bound.int_value, bound.unsigned_int64, &dec) != E_DEC_OK) return false;

      break;
    default:
      // A DOUBLE bound is already approximate; comparing it exactly would move
      // the rounding rather than remove it.
      return false;
  }

  return my_decimal2binary(kAcceptNothing, &dec, out, precision, scale) == E_DEC_OK;
}

/** Whether an ordering result satisfies one of the single-comparison operators. Every backend reduces its comparison to
 * an ordering, so the mapping is written once here. */
inline bool OrderingMatches(PredicateOperator op, int order) {
  switch (op) {
    case PredicateOperator::EQUAL:
      return order == 0;
    case PredicateOperator::NOT_EQUAL:
      return order != 0;
    case PredicateOperator::LESS_THAN:
      return order < 0;
    case PredicateOperator::LESS_EQUAL:
      return order <= 0;
    case PredicateOperator::GREATER_THAN:
      return order > 0;
    case PredicateOperator::GREATER_EQUAL:
      return order >= 0;
    default:
      return false;
  }
}

/** NOT BETWEEN is the negation of BETWEEN, so one test answers both. */
bool InsideBounds(PredicateOperator op, int lower_order, int upper_order) {
  const bool inside = (lower_order >= 0 && upper_order <= 0);
  return op == PredicateOperator::BETWEEN ? inside : !inside;
}

/** Encode one bound into the exact scaled integer of a native DECIMAL column. */
bool ScaledDecimalBound(const PredicateValue &bound, int precision, int scale, int128_t *out) {
  my_decimal dec;
  switch (bound.type) {
    case PredicateValueType::DECIMAL:
    case PredicateValueType::STRING:
      if (bound.string_value.empty()) return false;
      if (str2my_decimal(kAcceptNothing, bound.string_value.data(), bound.string_value.size(), &my_charset_numeric,
                         &dec) != E_DEC_OK)
        return false;
      break;
    case PredicateValueType::INT64:
      if (int2my_decimal(kAcceptNothing, bound.int_value, bound.unsigned_int64, &dec) != E_DEC_OK) return false;
      break;
    default:
      return false;
  }

  uchar packed[DECIMAL_MAX_FIELD_SIZE] = {0};
  if (my_decimal2binary(kAcceptNothing, &dec, packed, precision, scale) != E_DEC_OK) return false;
  return Utils::Decimal::DecodePackedToScaled(packed, decimal_bin_size(precision, scale), precision, scale, out);
}

/** Write one mask byte per eight rows, matching EvaluateOrderedBatch's layout. */
template <class Matches>
void WriteOrderedMask(const uchar *const *cells, size_t rows, bit_array_t &result, Matches matches) {
  for (size_t first = 0; first < rows; first += 8) {
    const size_t count = std::min<size_t>(8, rows - first);
    uint8_t mask{0};
    for (size_t lane = 0; lane < count; ++lane) {
      const uchar *cell = cells[first + lane];
      if (cell != nullptr && matches(cell)) mask = static_cast<uint8_t>(mask | (1u << lane));
    }

    const auto valid = static_cast<uint8_t>((1u << count) - 1u);
    uint8_t &byte = result.data[first >> 3];
    byte = static_cast<uint8_t>((byte & ~valid) | mask);
  }
}
}  // namespace

size_t Simple_Predicate::packed_decimal_bounds(const Field *field) const {
  std::call_once(m_packed_flag, [&]() {
    if (field == nullptr || field->type() != MYSQL_TYPE_NEWDECIMAL) return;

    const auto *dec_field = down_cast<const Field_new_decimal *>(field);
    const int precision = dec_field->precision;
    const int scale = dec_field->decimals();
    const int bin_size = my_decimal_get_binary_size(static_cast<uint>(precision), static_cast<uint>(scale));
    if (bin_size <= 0 || static_cast<size_t>(bin_size) > kMaxDecimalBinarySize) return;

    if (!PackDecimalBound(value, precision, scale, m_packed_lower_bound)) return;

    const bool two_bounds = (m_oper == PredicateOperator::BETWEEN || m_oper == PredicateOperator::NOT_BETWEEN);
    if (two_bounds && !PackDecimalBound(value2, precision, scale, m_packed_upper_bound)) return;

    m_packed_bin_size = static_cast<size_t>(bin_size);
  });
  return m_packed_bin_size;
}

void Simple_Predicate::evaluate_decimal_native(const std::vector<const uchar *> &col_data, size_t num_rows,
                                               bit_array_t &result, const Field *field) {
  const uint8_t width = Utils::Decimal::WidthForField(field);
  if (width == 0) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }

  const auto *decimal = down_cast<const Field_new_decimal *>(field);
  const int precision = static_cast<int>(decimal->precision);
  const int scale = static_cast<int>(decimal->decimals());
  int128_t lower{0}, upper{0};
  if (!ScaledDecimalBound(value, precision, scale, &lower)) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }

  const bool two_bounds = (m_oper == PredicateOperator::BETWEEN || m_oper == PredicateOperator::NOT_BETWEEN);
  if (two_bounds && !ScaledDecimalBound(value2, precision, scale, &upper)) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }

  const size_t rows = std::min({num_rows, result.rows, col_data.size()});
  const auto *cells = col_data.data();

  if (width == 2) {
    const auto read = [](const uchar *cell) -> int64_t {
      uint16_t raw{0};
      std::memcpy(&raw, cell, sizeof(raw));
      return static_cast<int64_t>(static_cast<int16_t>(raw));
    };
    if (!EvaluateOrderedBatch(col_data, rows, result, read, static_cast<int64_t>(lower), static_cast<int64_t>(upper))) {
      EvaluateScalarPrefix(*this, col_data, num_rows, result);
    }
    return;
  }

  if (width == 4 || width == 8) {
    if (two_bounds) {
      const bool negate = m_oper == PredicateOperator::NOT_BETWEEN;
      if (width == 4)
        Utils::SIMD::filter_range_int32_bitmap(cells, rows, static_cast<int32_t>(lower), static_cast<int32_t>(upper),
                                               false, negate, result.data);
      else
        Utils::SIMD::filter_range_int64_bitmap(cells, rows, static_cast<int64_t>(lower), static_cast<int64_t>(upper),
                                               false, negate, result.data);
      return;
    }

    Utils::SIMD::CompareOp cmp_op;
    if (!ToCompareOp(m_oper, &cmp_op)) {
      EvaluateScalarPrefix(*this, col_data, num_rows, result);
      return;
    }

    if (width == 4)
      Utils::SIMD::filter_compare_int32_bitmap(cells, rows, static_cast<int32_t>(lower), cmp_op, false, result.data);
    else
      Utils::SIMD::filter_compare_int64_bitmap(cells, rows, static_cast<int64_t>(lower), cmp_op, false, result.data);
    return;
  }

  if (width == 16) {
    const auto read = [](const uchar *cell) {
      int128_t value{0};
      Utils::Decimal::Load(cell, 16, &value);
      return value;
    };
    switch (m_oper) {
      case PredicateOperator::EQUAL:
        WriteOrderedMask(cells, rows, result, [&](const uchar *cell) { return read(cell) == lower; });
        return;
      case PredicateOperator::NOT_EQUAL:
        WriteOrderedMask(cells, rows, result, [&](const uchar *cell) { return read(cell) != lower; });
        return;
      case PredicateOperator::LESS_THAN:
        WriteOrderedMask(cells, rows, result, [&](const uchar *cell) { return read(cell) < lower; });
        return;
      case PredicateOperator::LESS_EQUAL:
        WriteOrderedMask(cells, rows, result, [&](const uchar *cell) { return read(cell) <= lower; });
        return;
      case PredicateOperator::GREATER_THAN:
        WriteOrderedMask(cells, rows, result, [&](const uchar *cell) { return read(cell) > lower; });
        return;
      case PredicateOperator::GREATER_EQUAL:
        WriteOrderedMask(cells, rows, result, [&](const uchar *cell) { return read(cell) >= lower; });
        return;
      case PredicateOperator::BETWEEN:
        WriteOrderedMask(cells, rows, result, [&](const uchar *cell) {
          const int128_t value = read(cell);
          return value >= lower && value <= upper;
        });
        return;
      case PredicateOperator::NOT_BETWEEN:
        WriteOrderedMask(cells, rows, result, [&](const uchar *cell) {
          const int128_t value = read(cell);
          return value < lower || value > upper;
        });
        return;
      default:
        break;
    }
  }

  EvaluateScalarPrefix(*this, col_data, num_rows, result);
}

void Simple_Predicate::evaluate_decimal_packed(const std::vector<const uchar *> &col_data, size_t num_rows,
                                               bit_array_t &result) {
  const size_t bin_size = m_packed_bin_size;
  // Seven-byte packed decimals fit in a positive int64_t. Reading them
  // big-endian preserves binary ordering, including across zero, without
  // decoding the decimal or comparing the same cell twice for BETWEEN.
  if (bin_size == 7) {
    const auto read = [](const uchar *cell) { return static_cast<int64_t>(mi_uint7korr(cell)); };
    if (EvaluateOrderedBatch(col_data, num_rows, result, read, read(m_packed_lower_bound), read(m_packed_upper_bound)))
      return;
  }

  const bool has_bounds = (m_oper == PredicateOperator::BETWEEN || m_oper == PredicateOperator::NOT_BETWEEN);
  for (size_t i = 0; i < num_rows; ++i) {
    const uchar *cell = col_data[i];
    bool row_matches{false};
    if (cell == nullptr) {
      row_matches = (m_oper == PredicateOperator::IS_NULL);
    } else if (has_bounds) {
      const int lower_order = memcmp(cell, m_packed_lower_bound, bin_size);
      const int upper_order = memcmp(cell, m_packed_upper_bound, bin_size);
      row_matches = InsideBounds(m_oper, lower_order, upper_order);
    } else if (m_oper == PredicateOperator::IS_NOT_NULL) {
      row_matches = true;
    } else {
      row_matches = OrderingMatches(m_oper, memcmp(cell, m_packed_lower_bound, bin_size));
    }

    if (row_matches) {
      Utils::Util::bit_array_set(&result, i);
    } else {
      Utils::Util::bit_array_reset(&result, i);
    }
  }
}

void Simple_Predicate::evaluate_decimal_vectorized(const std::vector<const uchar *> &col_data, size_t num_rows,
                                                   bit_array_t &result) {
  auto is_simd_comparable = [](PredicateOperator oper) -> bool {
    switch (oper) {
      case PredicateOperator::EQUAL:
      case PredicateOperator::NOT_EQUAL:
      case PredicateOperator::LESS_THAN:
      case PredicateOperator::LESS_EQUAL:
      case PredicateOperator::GREATER_THAN:
      case PredicateOperator::GREATER_EQUAL:
      case PredicateOperator::BETWEEN:
      case PredicateOperator::NOT_BETWEEN:
        return true;
      default:
        return false;
    }
  };

  if (!is_simd_comparable(m_oper)) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }

  Field *fm = field_meta.load(std::memory_order_acquire);
  if (Utils::Decimal::WidthForField(fm) != 0) {
    if (value.is_null()) {
      EvaluateScalarPrefix(*this, col_data, num_rows, result);
      return;
    }

    evaluate_decimal_native(col_data, num_rows, result, fm);
    return;
  }

  // MySQL's binary DECIMAL is byte-comparable at a fixed (precision, scale), so
  // a packed bound answers the comparison without decoding every cell.
  if (packed_decimal_bounds(fm) != 0) {
    evaluate_decimal_packed(col_data, num_rows, result);
    return;
  }

  if (!DecimalFitsDoubleExactly(fm)) {  // wider than double can hold -- compare exactly
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }

  const size_t rows = std::min({num_rows, result.rows, col_data.size()});
  const auto *cells = col_data.data();
  const bool lo = low_order.load(std::memory_order_acquire);
  const auto decode = [fm, lo](const uchar *cell) -> double {
    return Utils::Util::get_field_numeric<double>(fm, cell, nullptr, lo);
  };

  if (m_oper == PredicateOperator::BETWEEN || m_oper == PredicateOperator::NOT_BETWEEN) {
    Utils::SIMD::filter_range_double_bitmap(cells, rows, value.as_double(), value2.as_double(),
                                            m_oper == PredicateOperator::NOT_BETWEEN, decode, result.data);
    return;
  }

  Utils::SIMD::CompareOp cmp_op;
  if (!ToCompareOp(m_oper, &cmp_op)) {
    EvaluateScalarPrefix(*this, col_data, num_rows, result);
    return;
  }

  Utils::SIMD::filter_compare_double_bitmap(cells, rows, value.as_double(), cmp_op, decode, result.data);
}

void Simple_Predicate::evaluate(const std::vector<const uchar *> &input_values, bit_array_t &result,
                                size_t batch_num) const {
  size_t i{0};
  auto values_sz = input_values.size();
  // Process with loop unrolling
  for (; i + batch_num <= values_sz; i += batch_num) {
    for (size_t j = 0; j < batch_num; j++) {
      auto input_value = input_values[i + j];
      bool match = (evaluate(input_value) == TruthValue::TRUE_VALUE);
      (match) ? Utils::Util::bit_array_set(&result, i + j) : Utils::Util::bit_array_reset(&result, i + j);
    }
  }

  // Process remainder
  for (; i < values_sz; i++) {
    auto input_value = input_values[i];
    bool match = (evaluate(input_value) == TruthValue::TRUE_VALUE);
    (match) ? Utils::Util::bit_array_set(&result, i) : Utils::Util::bit_array_reset(&result, i);
  }
}

TruthValue Simple_Predicate::evaluate(const uchar *&input_value) const { return evaluate_impl(input_value, 0, false); }

TruthValue Simple_Predicate::evaluate(const uchar *input_value, size_t input_length) const {
  return evaluate_impl(input_value, input_length, true);
}

TruthValue Simple_Predicate::evaluate_impl(const uchar *input_value, size_t input_length, bool has_input_length) const {
  // Handle NULL
  if (!input_value) {
    switch (m_oper) {
      case PredicateOperator::IS_NULL:
        return TruthValue::TRUE_VALUE;
      case PredicateOperator::IS_NOT_NULL:
        return TruthValue::FALSE_VALUE;
      default:
        return TruthValue::UNKNOWN;  // NULL compared with any value is UNKNOWN
    }
  }

  if (value.is_null()) {
    switch (m_oper) {
      case PredicateOperator::IS_NULL:
      case PredicateOperator::IS_NOT_NULL:
        break;  // these are handled normally below
      default:
        return TruthValue::UNKNOWN;  // col = NULL, col != NULL, col < NULL, etc. → UNKNOWN
    }
  }

  if (m_like_oper && has_input_length) {
    const std::string_view text(reinterpret_cast<const char *>(input_value), input_length);
    const bool matched = matches_mysql_like(text);
    return matched != (m_oper == PredicateOperator::NOT_LIKE) ? TruthValue::TRUE_VALUE : TruthValue::FALSE_VALUE;
  }

  // Extract column value
  PredicateValue col_value =
      extract_value(input_value, low_order.load(std::memory_order_acquire), input_length, has_input_length);
  // Evaluate based on operator. String comparisons must use the same MySQL
  // collation as the ART key codec and the primary engine comparator.
  switch (m_oper) {
    case PredicateOperator::EQUAL:
      return col_value == value ? TruthValue::TRUE_VALUE : TruthValue::FALSE_VALUE;
    case PredicateOperator::NOT_EQUAL:
      // `!=` is the pure negation of `==`, and `==` is false for a NULL
      // operand; without this guard an undecodable column value (BIT, JSON,
      // GEOMETRY) would make NOT_EQUAL match every row instead of UNKNOWN.
      if (col_value.is_null() || value.is_null()) return TruthValue::UNKNOWN;

      return col_value != value ? TruthValue::TRUE_VALUE : TruthValue::FALSE_VALUE;
    case PredicateOperator::LESS_THAN:
      return col_value < value ? TruthValue::TRUE_VALUE : TruthValue::FALSE_VALUE;
    case PredicateOperator::LESS_EQUAL:
      return col_value <= value ? TruthValue::TRUE_VALUE : TruthValue::FALSE_VALUE;
    case PredicateOperator::GREATER_THAN:
      return col_value > value ? TruthValue::TRUE_VALUE : TruthValue::FALSE_VALUE;
    case PredicateOperator::GREATER_EQUAL:
      return col_value >= value ? TruthValue::TRUE_VALUE : TruthValue::FALSE_VALUE;
    case PredicateOperator::BETWEEN:
      if (value2.is_null()) return TruthValue::UNKNOWN;

      return (col_value >= value && col_value <= value2) ? TruthValue::TRUE_VALUE : TruthValue::FALSE_VALUE;
    case PredicateOperator::NOT_BETWEEN:
      if (value2.is_null()) return TruthValue::UNKNOWN;

      return (col_value < value || col_value > value2) ? TruthValue::TRUE_VALUE : TruthValue::FALSE_VALUE;
    case PredicateOperator::IN: {
      const int prefix = prefix_length();
      const bool matched = std::any_of(value_list.begin(), value_list.end(), [&](const PredicateValue &candidate) {
        if (candidate.is_null()) return false;
        if (prefix == 0) return col_value == candidate;
        return col_value.type == PredicateValueType::STRING && candidate.type == PredicateValueType::STRING &&
               col_value.string_value.size() >= static_cast<size_t>(prefix) &&
               candidate.string_value.size() == static_cast<size_t>(prefix) &&
               std::memcmp(col_value.string_value.data(), candidate.string_value.data(), prefix) == 0;
      });
      if (matched) return TruthValue::TRUE_VALUE;

      const bool list_has_null =
          std::any_of(value_list.begin(), value_list.end(), [](const PredicateValue &v) { return v.is_null(); });
      return list_has_null ? TruthValue::UNKNOWN : TruthValue::FALSE_VALUE;
    }
    case PredicateOperator::NOT_IN: {
      const int prefix = prefix_length();
      const bool matched = std::any_of(value_list.begin(), value_list.end(), [&](const PredicateValue &candidate) {
        if (candidate.is_null()) return false;
        if (prefix == 0) return col_value == candidate;
        return col_value.type == PredicateValueType::STRING && candidate.type == PredicateValueType::STRING &&
               col_value.string_value.size() >= static_cast<size_t>(prefix) &&
               candidate.string_value.size() == static_cast<size_t>(prefix) &&
               std::memcmp(col_value.string_value.data(), candidate.string_value.data(), prefix) == 0;
      });
      if (matched) return TruthValue::FALSE_VALUE;

      const bool list_has_null =
          std::any_of(value_list.begin(), value_list.end(), [](const PredicateValue &v) { return v.is_null(); });
      return list_has_null ? TruthValue::UNKNOWN : TruthValue::TRUE_VALUE;
    }
    case PredicateOperator::IS_NULL:
      return TruthValue::FALSE_VALUE;  // NULL already handled
    case PredicateOperator::IS_NOT_NULL:
      return TruthValue::TRUE_VALUE;
    case PredicateOperator::LIKE:
      return evaluate_like(col_value.as_string(), value.as_string()) ? TruthValue::TRUE_VALUE : TruthValue::FALSE_VALUE;
    case PredicateOperator::NOT_LIKE:
      return evaluate_like(col_value.as_string(), value.as_string()) ? TruthValue::FALSE_VALUE : TruthValue::TRUE_VALUE;
    case PredicateOperator::REGEXP:
      return evaluate_regexp(col_value.as_string(), value.as_string()) ? TruthValue::TRUE_VALUE
                                                                       : TruthValue::FALSE_VALUE;
    case PredicateOperator::NOT_REGEXP:
      return evaluate_regexp(col_value.as_string(), value.as_string()) ? TruthValue::FALSE_VALUE
                                                                       : TruthValue::TRUE_VALUE;
    default:
      return TruthValue::FALSE_VALUE;
  }
}

namespace {
/**
 * Structural sameness of two predicate operands. PredicateValue::operator==
 * implements SQL comparison, where NULL is never equal to anything -- for
 * identity we want two absent/NULL operands to match.
 */
bool same_operand(const PredicateValue &lhs, const PredicateValue &rhs) {
  if (lhs.type != rhs.type) return false;

  if (lhs.type == PredicateValueType::NULL_VALUE) return true;

  return lhs == rhs;
}
}  // namespace

bool Simple_Predicate::equals(const Predicate &other) const {
  if (other.is_compound() || other.m_oper != m_oper) return false;

  const auto &rhs = static_cast<const Simple_Predicate &>(other);
  if (column_id != rhs.column_id) return false;

  if (m_like_oper.has_value() != rhs.m_like_oper.has_value()) return false;

  if (m_like_oper &&
      (m_like_oper->charset != rhs.m_like_oper->charset || m_like_oper->escape != rhs.m_like_oper->escape ||
       m_like_oper->trim_char_padding != rhs.m_like_oper->trim_char_padding ||
       value.string_value != rhs.value.string_value))
    return false;

  if (!same_operand(value, rhs.value) || !same_operand(value2, rhs.value2)) return false;

  if (value_list.size() != rhs.value_list.size()) return false;

  for (size_t i = 0; i < value_list.size(); i++) {
    if (!same_operand(value_list[i], rhs.value_list[i])) return false;
  }

  return true;
}

std::string Simple_Predicate::to_string() const {
  std::ostringstream oss;
  if (!column_name.empty()) {
    oss << column_name << " ";
  } else {
    oss << "col_" << column_id << " ";
  }

  switch (m_oper) {
    case PredicateOperator::EQUAL:
      oss << "= ";
      break;
    case PredicateOperator::NOT_EQUAL:
      oss << "!= ";
      break;
    case PredicateOperator::LESS_THAN:
      oss << "< ";
      break;
    case PredicateOperator::LESS_EQUAL:
      oss << "<= ";
      break;
    case PredicateOperator::GREATER_THAN:
      oss << "> ";
      break;
    case PredicateOperator::GREATER_EQUAL:
      oss << ">= ";
      break;
    case PredicateOperator::BETWEEN:
      oss << "BETWEEN " << value.as_string() << " AND " << value2.as_string();
      return oss.str();
    case PredicateOperator::IN:
      oss << "IN (...)";
      return oss.str();
    case PredicateOperator::IS_NULL:
      oss << "IS NULL";
      return oss.str();
    case PredicateOperator::IS_NOT_NULL:
      oss << "IS NOT NULL";
      return oss.str();
    case PredicateOperator::LIKE:
      oss << "LIKE ";
      break;
    case PredicateOperator::NOT_LIKE:
      oss << "NOT LIKE ";
      break;
    default:
      oss << "? ";
      break;
  }

  oss << value.as_string();
  return oss.str();
}

std::optional<std::pair<int64_t, int64_t>> Simple_Predicate::integer_range(int64_t domain_min,
                                                                           int64_t domain_max) const {
  if (domain_max < domain_min) return std::nullopt;

  const auto as_int = [](const PredicateValue &v, int64_t &out) {
    if (v.type != PredicateValueType::INT64) return false;

    out = v.int_value;
    return true;
  };

  int64_t low{0}, high{0}, bound{0};
  switch (m_oper) {
    case PredicateOperator::EQUAL:
      if (!as_int(value, bound)) return std::nullopt;

      low = high = bound;
      break;
    case PredicateOperator::LESS_THAN:
      if (!as_int(value, bound)) return std::nullopt;
      // Nothing is below the smallest int64.
      if (bound == std::numeric_limits<int64_t>::lowest()) return std::make_pair(int64_t{1}, int64_t{0});
      low = domain_min;
      high = bound - 1;
      break;
    case PredicateOperator::LESS_EQUAL:
      if (!as_int(value, bound)) return std::nullopt;

      low = domain_min;
      high = bound;
      break;
    case PredicateOperator::GREATER_THAN:
      if (!as_int(value, bound)) return std::nullopt;

      if (bound == std::numeric_limits<int64_t>::max()) return std::make_pair(int64_t{1}, int64_t{0});
      low = bound + 1;
      high = domain_max;
      break;
    case PredicateOperator::GREATER_EQUAL:
      if (!as_int(value, bound)) return std::nullopt;

      low = bound;
      high = domain_max;
      break;
    case PredicateOperator::BETWEEN: {
      int64_t upper{0};
      if (!as_int(value, bound) || !as_int(value2, upper)) return std::nullopt;

      low = bound;
      high = upper;  // an inverted BETWEEN is empty by construction
      break;
    }
    default:
      return std::nullopt;
  }

  // Bounds outside the domain select no extra row; clamping only narrows.
  if (low < domain_min) low = domain_min;
  if (high > domain_max) high = domain_max;
  return std::make_pair(low, high);
}

double Simple_Predicate::estimate_selectivity(const StorageIndex *storage_index) const {
  if (!storage_index) {
    // No statistics, use empirical defaults
    switch (m_oper) {
      case PredicateOperator::EQUAL:
        return 0.1;  // 10%
      case PredicateOperator::NOT_EQUAL:
        return 0.9;  // 90%
      case PredicateOperator::LESS_THAN:
      case PredicateOperator::LESS_EQUAL:
      case PredicateOperator::GREATER_THAN:
      case PredicateOperator::GREATER_EQUAL:
        return 0.33;  // 33%
      case PredicateOperator::BETWEEN:
        return 0.25;  // 25%
      case PredicateOperator::IN:
        return std::min(0.5, 0.1 * value_list.size());
      case PredicateOperator::NOT_IN:
        return std::max(0.5, 1.0 - 0.1 * value_list.size());
      case PredicateOperator::IS_NULL:
        return 0.05;  // 5%
      case PredicateOperator::IS_NOT_NULL:
        return 0.95;  // 95%
      case PredicateOperator::LIKE:
      case PredicateOperator::REGEXP:
        return 0.2;  // 20%
      default:
        return 0.5;  // 50%
    }
  }

  // Use storage index statistics
  const double min_val = storage_index->get_min_value(column_id);
  const double max_val = storage_index->get_max_value(column_id);
  const size_t null_count = storage_index->get_null_count(column_id);
  const bool has_null = storage_index->get_has_null(column_id);

  // Get column stats for distinct count
  const auto stats = storage_index->get_column_stats_snapshot(column_id);
  const size_t distinct_count = stats ? stats->distinct_count.load(std::memory_order_acquire) : 0;

  // Estimate total rows (this should ideally be passed in or stored)
  const size_t estimated_total_rows = std::max(distinct_count * 10, size_t(1000));
  const double non_null_rows =
      estimated_total_rows > null_count ? estimated_total_rows - null_count : estimated_total_rows;

  double pred_value{0.0};
  double range = max_val - min_val;

  switch (m_oper) {
    case PredicateOperator::EQUAL: {
      pred_value = value.as_double();

      // Value out of range
      if (pred_value < min_val || pred_value > max_val) return 0.0;
      // Use distinct count if available
      return (distinct_count > 0) ? 1.0 / distinct_count : 0.1;  // Default
    } break;
    case PredicateOperator::NOT_EQUAL: {
      pred_value = value.as_double();

      // Value out of range - all rows match
      if (pred_value < min_val || pred_value > max_val) return 1.0;

      return (distinct_count > 0) ? (distinct_count - 1.0) / distinct_count : 0.9;
    } break;
    case PredicateOperator::LESS_THAN: {
      pred_value = value.as_double();

      if (pred_value <= min_val) return 0.0;

      if (pred_value >= max_val) return 1.0;

      return (range > 0) ? (pred_value - min_val) / range : 0.5;
    } break;
    case PredicateOperator::LESS_EQUAL: {
      pred_value = value.as_double();

      if (pred_value < min_val) return 0.0;

      if (pred_value >= max_val) return 1.0;

      if (range > 0) {
        double sel = (pred_value - min_val) / range;
        // Add small adjustment for equality
        if (distinct_count > 0) {
          sel += 0.5 / distinct_count;
        }

        return std::min(1.0, sel);
      }

      return 1.0;  // Single value
    } break;
    case PredicateOperator::GREATER_THAN: {
      pred_value = value.as_double();

      if (pred_value >= max_val) return 0.0;

      if (pred_value <= min_val) return 1.0;

      return (range > 0) ? (max_val - pred_value) / range : 0.5;
    } break;
    case PredicateOperator::GREATER_EQUAL: {
      pred_value = value.as_double();
      if (pred_value > max_val) return 0.0;

      if (pred_value <= min_val) return 1.0;

      if (range > 0) {
        double sel = (max_val - pred_value) / range;
        if (distinct_count > 0) {
          sel += 0.5 / distinct_count;
        }

        return std::min(1.0, sel);
      }

      return 1.0;
    } break;
    case PredicateOperator::BETWEEN: {
      double low = value.as_double();
      double high = value2.as_double();

      // No overlap
      if (high < min_val || low > max_val) return 0.0;
      // Full coverage
      if (low <= min_val && high >= max_val) return 1.0;

      // Partial overlap
      if (range > 0) {
        double overlap_min = std::max(low, min_val);
        double overlap_max = std::min(high, max_val);
        double overlap_range = overlap_max - overlap_min;
        return overlap_range / range;
      }

      return 0.5;
    } break;
    case PredicateOperator::NOT_BETWEEN: {
      // Complement of BETWEEN
      double between_sel{0.0};

      double low = value.as_double();
      double high = value2.as_double();

      if (high < min_val || low > max_val) {
        between_sel = 0.0;
      } else if (low <= min_val && high >= max_val) {
        between_sel = 1.0;
      } else if (range > 0) {
        double overlap_min = std::max(low, min_val);
        double overlap_max = std::min(high, max_val);
        double overlap_range = overlap_max - overlap_min;
        between_sel = overlap_range / range;
      } else {
        between_sel = 0.5;
      }

      return 1.0 - between_sel;
    } break;
    case PredicateOperator::IN: {
      if (value_list.empty()) return 0.0;

      return (distinct_count > 0)
                 ? std::min(1.0, static_cast<double>(value_list.size()) /
                                     distinct_count)        // Estimate: min(1.0, num_values / distinct_count)
                 : std::min(1.0, 0.1 * value_list.size());  // Heuristic: 10% per value, capped at 1.0;
    } break;
    case PredicateOperator::NOT_IN: {
      if (value_list.empty()) return 1.0;

      if (distinct_count > 0) {
        double in_sel = std::min(1.0, static_cast<double>(value_list.size()) / distinct_count);
        return 1.0 - in_sel;
      }

      return std::max(0.0, 1.0 - 0.1 * value_list.size());
    } break;
    case PredicateOperator::IS_NULL: {
      if (!has_null) return 0.0;

      return (estimated_total_rows > 0) ? static_cast<double>(null_count) / estimated_total_rows : 0.05;
    }
    case PredicateOperator::IS_NOT_NULL: {
      if (!has_null) return 1.0;

      return (estimated_total_rows > 0) ? non_null_rows / estimated_total_rows : 0.95;
    } break;
    case PredicateOperator::LIKE:
    case PredicateOperator::NOT_LIKE: {
      // Pattern analysis could be done here
      // For now, use rough estimate
      double like_sel{0.2};  // 20% for LIKE
      return (m_oper == PredicateOperator::LIKE) ? like_sel : (1.0 - like_sel);
    } break;
    case PredicateOperator::REGEXP:
    case PredicateOperator::NOT_REGEXP: {
      double regexp_sel{0.15};  // 15% for REGEXP
      return (m_oper == PredicateOperator::REGEXP) ? regexp_sel : (1.0 - regexp_sel);
    } break;
    default:
      return 0.5;
  }
}

PredicateValue Simple_Predicate::extract_value(const uchar *data, bool low_order, size_t data_length,
                                               bool has_data_length) const {
  Field *fm = field_meta.load(std::memory_order_acquire);
  const enum_field_types ctype = column_type.load(std::memory_order_acquire);
  ut_a(fm && fm->field_index() == column_id && fm->type() == ctype);
  switch (ctype) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG: {
      // Only BIGINT UNSIGNED can overflow int64; the narrower unsigned types
      // widen losslessly, so they keep plain signed extraction and comparison.
      // Asking get_field_numeric() for int64_t here would saturate every value
      // at or above 2^63 to INT64_MAX -- 18446744073709551615 would arrive as
      // 9223372036854775807 and compare equal to it -- so read the unsigned
      // domain and carry the bit pattern, which is what the SIMD block's sign
      // flip compares against.
      if (ctype == MYSQL_TYPE_LONGLONG && fm->is_unsigned()) {
        auto uval = Utils::Util::get_field_numeric<uint64_t>(fm, data, nullptr, low_order);
        PredicateValue pv(static_cast<int64>(uval));
        pv.unsigned_int64 = true;
        return pv;
      }

      auto val = Utils::Util::get_field_numeric<int64_t>(fm, data, nullptr, low_order);
      return PredicateValue(val);
    } break;
    case MYSQL_TYPE_FLOAT:
    case MYSQL_TYPE_DOUBLE: {
      auto val = Utils::Util::get_field_numeric<double>(fm, data, nullptr, low_order);
      return PredicateValue(val);
    } break;
    case MYSQL_TYPE_NEWDECIMAL:
    case MYSQL_TYPE_DECIMAL: {
      // Decode to the exact decimal text, not to double. The constant side is
      // already carried that way (PredicateValue::from_decimal), so this is
      // what makes the two comparable without rounding. Going through double
      // here is what let `= <17-digit value>` also match its neighbour: both
      // collapsed to the same double before anything compared them, and
      // DecimalFitsDoubleExactly() only ever gated the SIMD path, never this
      // one.
      if (fm != nullptr && fm->type() == MYSQL_TYPE_NEWDECIMAL) {
        const auto *dec_fld = down_cast<const Field_new_decimal *>(fm);
        const uint8_t native_width = Utils::Decimal::WidthForField(fm);
        if (native_width != 0) {
          int128_t scaled{0};
          my_decimal dv;
          if (Utils::Decimal::Load(data, native_width, &scaled) &&
              Utils::Decimal::ScaledToMyDecimal(scaled, dec_fld->decimals(), &dv)) {
            PredicateValue cell_value = PredicateValue::from_decimal(&dv);
            if (!cell_value.is_null()) return cell_value;
          }
        } else {
          my_decimal dv;
          if (binary2my_decimal(kAcceptRoundingAndBadNum, data, &dv, dec_fld->precision, dec_fld->decimals(), true) ==
              E_DEC_OK) {
            PredicateValue cell_value = PredicateValue::from_decimal(&dv);
            if (!cell_value.is_null()) return cell_value;
          }
        }
      }

      auto val = Utils::Util::get_field_numeric<double>(fm, data, nullptr, low_order);
      return PredicateValue(val);
    } break;
    case MYSQL_TYPE_STRING: {
      if (fm->real_type() == MYSQL_TYPE_ENUM || fm->real_type() == MYSQL_TYPE_SET) {
        auto val = Utils::Util::get_field_numeric<int64_t>(fm, data, nullptr, low_order);
        return PredicateValue(val);
      }
      // Take the whole stored value, exactly as VARCHAR below does; trimming it
      // to the constant's length instead -- the previous behaviour -- made a
      // stored 'abc' compare equal to the constant 'ab', and read past the end
      // of a dictionary-decoded value shorter than the constant.
      std::string val = has_data_length ? std::string(reinterpret_cast<const char *>(data), data_length)
                                        : std::string(reinterpret_cast<const char *>(data), fm->pack_length());
      // CHAR is stored space-padded to the column width and MySQL strips that
      // padding on retrieval, so it must not reach the comparator: the 0900
      // collations compare NO PAD, where 'ab' and 'ab        ' differ. BINARY
      // pads with 0x00 and keeps every byte significant, so leave it alone.
      if (fm->charset() != &my_charset_bin) {
        // Charset-aware: the pad character is a multi-byte sequence in
        // utf16/utf32/ucs2, so a byte-wise find_last_not_of(' ') is wrong there.
        const CHARSET_INFO *cs = fm->charset();
        val.resize(cs->cset->lengthsp(cs, val.data(), val.size()));
      }

      PredicateValue pv(val);
      pv.collation = fm->charset();
      return pv;
    } break;
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_VAR_STRING: {
      // CU varlen payloads contain exactly the logical bytes; they are not
      // NUL-terminated and may themselves contain embedded NULs.
      std::string val = has_data_length ? std::string(reinterpret_cast<const char *>(data), data_length)
                                        : std::string(reinterpret_cast<const char *>(data));
      PredicateValue pv(val);
      pv.collation = fm->charset();
      return pv;
    } break;
    case MYSQL_TYPE_DATE:
    case MYSQL_TYPE_DATETIME:
    case MYSQL_TYPE_NEWDATE:
    case MYSQL_TYPE_TIME:
    case MYSQL_TYPE_YEAR:
    case MYSQL_TYPE_TIMESTAMP:
    case MYSQL_TYPE_TIMESTAMP2: {
      auto val = Utils::Util::get_field_numeric<int64_t>(fm, data, nullptr, low_order);
      return PredicateValue(val);
    } break;
    case MYSQL_TYPE_BLOB:
    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_LONG_BLOB: {
      // TEXT is MYSQL_TYPE_BLOB with a non-binary charset, so this covers
      // both. `data`/`data_length` are already the resolved logical bytes
      // (dictionary/varlen-pool decoding happens before this is reached),
      // same as VARCHAR/VAR_STRING above. Tag it STRING, not BLOB, so it
      // matches the RHS literal's type (the optimizer always tags literals
      // STRING) and takes the collation-aware branch in operator==/operator<.
      std::string val = has_data_length ? std::string(reinterpret_cast<const char *>(data), data_length)
                                        : std::string(reinterpret_cast<const char *>(data));
      PredicateValue pv(val);
      pv.collation = fm->charset();
      return pv;
    }
    default:
      return PredicateValue::null_value();
  }

  return PredicateValue::null_value();
}

TruthValue Compound_Predicate::evaluate(const uchar *&input_value) const {
  switch (m_oper) {
    case PredicateOperator::AND: {
      TruthValue result{TruthValue::TRUE_VALUE};
      for (const auto &child : children) {
        const TruthValue c = child->evaluate(input_value);
        if (c == TruthValue::FALSE_VALUE) return TruthValue::FALSE_VALUE;  // Short-circuit

        if (c == TruthValue::UNKNOWN) result = TruthValue::UNKNOWN;
      }

      return result;
    }
    case PredicateOperator::OR: {
      TruthValue result{TruthValue::FALSE_VALUE};
      for (const auto &child : children) {
        const TruthValue c = child->evaluate(input_value);
        if (c == TruthValue::TRUE_VALUE) return TruthValue::TRUE_VALUE;  // Short-circuit

        if (c == TruthValue::UNKNOWN) result = TruthValue::UNKNOWN;
      }

      return result;
    }
    case PredicateOperator::NOT: {
      if (children.empty()) return TruthValue::FALSE_VALUE;

      const TruthValue c = children[0]->evaluate(input_value);
      switch (c) {
        case TruthValue::TRUE_VALUE:
          return TruthValue::FALSE_VALUE;
        case TruthValue::FALSE_VALUE:
          return TruthValue::TRUE_VALUE;
        case TruthValue::UNKNOWN:
        default:
          return TruthValue::UNKNOWN;
      }
    }
    default:
      return TruthValue::FALSE_VALUE;
  }
}

void Compound_Predicate::evaluate(const std::vector<const uchar *> &input_values, bit_array_t &result,
                                  size_t batch_num) const {
  if (children.empty()) return;

  auto input_sz = input_values.size();
  switch (m_oper) {
    case PredicateOperator::AND: {
      // Initialize to all 1s
      for (size_t i = 0; i < input_sz; i++) Utils::Util::bit_array_set(&result, i);

      // Evaluate each child predicate and AND with result
      bit_array_t child_result(input_sz);
      for (const auto &child : children) {
        // Reset child result before each child evaluation.
        for (size_t i = 0; i < input_sz; i++) Utils::Util::bit_array_reset(&child_result, i);

        child->evaluate(input_values, child_result, batch_num);
        // result = result AND child_result
        for (size_t i = 0; i < input_sz; i++) {
          if (!Utils::Util::bit_array_get(&child_result, i)) {
            Utils::Util::bit_array_reset(&result, i);
          }
        }
      }
    } break;
    case PredicateOperator::OR: {
      // Initialize to all 0s
      for (size_t i = 0; i < input_sz; i++) Utils::Util::bit_array_reset(&result, i);

      // Evaluate each child predicate and OR with result
      bit_array_t child_result(input_sz);
      for (const auto &child : children) {
        // Reset child result before each child evaluation.
        for (size_t i = 0; i < input_sz; i++) Utils::Util::bit_array_reset(&child_result, i);

        child->evaluate(input_values, child_result, batch_num);
        // result = result OR child_result
        for (size_t i = 0; i < input_sz; i++) {
          if (Utils::Util::bit_array_get(&child_result, i)) {
            Utils::Util::bit_array_set(&result, i);
          }
        }
      }
    } break;
    case PredicateOperator::NOT: {
      if (children.empty()) return;
      // SQL three-valued logic: NOT UNKNOWN == UNKNOWN.  A plain bit
      // inversion cannot distinguish UNKNOWN from FALSE, so evaluate the
      // child per row with the tri-state evaluator and keep only TRUE rows.
      for (size_t i = 0; i < input_sz; i++) {
        const uchar *v = input_values[i];
        const bool match = (evaluate(v) == TruthValue::TRUE_VALUE);
        match ? Utils::Util::bit_array_set(&result, i) : Utils::Util::bit_array_reset(&result, i);
      }
    } break;
    default:
      break;
  }
}

std::vector<uint32> Compound_Predicate::get_columns() const {
  std::vector<uint32> columns;
  for (const auto &child : children) {
    auto child_cols = child->get_columns();
    columns.insert(columns.end(), child_cols.begin(), child_cols.end());
  }

  // Remove duplicates
  std::sort(columns.begin(), columns.end());
  columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
  return columns;
}

std::unique_ptr<Predicate> Compound_Predicate::clone() const {
  auto cloned = std::make_unique<Compound_Predicate>(m_oper);
  for (const auto &child : children) {
    cloned->add_child(child->clone());
  }

  return cloned;
}

bool Compound_Predicate::equals(const Predicate &other) const {
  if (!other.is_compound() || other.m_oper != m_oper) return false;

  const auto &rhs = static_cast<const Compound_Predicate &>(other);
  if (children.size() != rhs.children.size()) return false;

  for (size_t i = 0; i < children.size(); i++) {
    if (!children[i] || !rhs.children[i] || !children[i]->equals(*rhs.children[i])) return false;
  }

  return true;
}

std::string Compound_Predicate::to_string() const {
  if (children.empty()) return "()";

  std::ostringstream oss;
  switch (m_oper) {
    case PredicateOperator::AND:
      oss << "(";
      for (size_t i = 0; i < children.size(); i++) {
        if (i > 0) oss << " AND ";
        oss << children[i]->to_string();
      }

      oss << ")";
      break;
    case PredicateOperator::OR:
      oss << "(";
      for (size_t i = 0; i < children.size(); i++) {
        if (i > 0) oss << " OR ";
        oss << children[i]->to_string();
      }

      oss << ")";
      break;
    case PredicateOperator::NOT:
      oss << "NOT (" << children[0]->to_string() << ")";
      break;
    default:
      oss << "(?)";
      break;
  }

  return oss.str();
}

double Compound_Predicate::estimate_selectivity(const StorageIndex *storage_index) const {
  if (children.empty()) return 1.0;

  switch (m_oper) {
    case PredicateOperator::AND: {
      // AND: Multiply selectivities
      double selectivity{1.0};
      for (const auto &child : children) {
        selectivity *= child->estimate_selectivity(storage_index);
      }

      return selectivity;
    } break;
    case PredicateOperator::OR: {
      // OR: 1 - (1-s1) * (1-s2) * ...
      double prob_none{1.0};
      for (const auto &child : children) {
        double s = child->estimate_selectivity(storage_index);
        prob_none *= (1.0 - s);
      }

      return 1.0 - prob_none;
    } break;
    case PredicateOperator::NOT: {
      double s = children[0]->estimate_selectivity(storage_index);
      return 1.0 - s;
    } break;
    default:
      return 0.5;
  }
}

std::unique_ptr<Simple_Predicate> Predicate_Builder::create_simple(uint32 col_id, PredicateOperator op,
                                                                   const PredicateValue &value, enum_field_types type,
                                                                   const Field *field) {
  auto pred = std::make_unique<Simple_Predicate>(col_id, op, value, type);
  pred->set_column_name_from_field(field);
  return pred;
}

std::unique_ptr<Simple_Predicate> Predicate_Builder::create_between(uint32 col_id, const PredicateValue &min_val,
                                                                    const PredicateValue &max_val,
                                                                    enum_field_types type, const Field *field) {
  auto pred = std::make_unique<Simple_Predicate>(col_id, min_val, max_val, type);
  pred->set_column_name_from_field(field);
  return pred;
}

std::unique_ptr<Simple_Predicate> Predicate_Builder::create_in(uint32 col_id, const std::vector<PredicateValue> &values,
                                                               bool is_not_in, enum_field_types type,
                                                               const Field *field) {
  auto pred = std::make_unique<Simple_Predicate>(col_id, values, is_not_in, type);
  pred->set_column_name_from_field(field);
  return pred;
}

std::unique_ptr<Compound_Predicate> Predicate_Builder::create_and(std::vector<std::unique_ptr<Predicate>> predicates) {
  auto compound = std::make_unique<Compound_Predicate>(PredicateOperator::AND);
  for (auto &pred : predicates) compound->add_child(std::move(pred));

  return compound;
}

std::unique_ptr<Compound_Predicate> Predicate_Builder::create_or(std::vector<std::unique_ptr<Predicate>> predicates) {
  auto compound = std::make_unique<Compound_Predicate>(PredicateOperator::OR);
  for (auto &pred : predicates) compound->add_child(std::move(pred));

  return compound;
}

std::unique_ptr<Compound_Predicate> Predicate_Builder::create_not(std::unique_ptr<Predicate> predicate) {
  auto compound = std::make_unique<Compound_Predicate>(PredicateOperator::NOT);
  compound->add_child(std::move(predicate));
  return compound;
}
}  // namespace Imcs
}  // namespace ShannonBase