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

   The fundmental code for imcs.

   Copyright (c) 2023, 2024, 2025 Shannon Data AI and/or its affiliates.
*/
#include "storage/rapid_engine/imcs/storage0index.h"
#include "storage/rapid_engine/imcs/imcu.h"
#include "storage/rapid_engine/utils/utils.h"

#include <limits.h>

namespace ShannonBase {
namespace Imcs {
void StorageIndex::update(uint32 col_idx, double value) {
  if (col_idx >= m_num_columns) return;

  auto &stats = m_column_stats[col_idx];
  stats.sum.fetch_add(value, std::memory_order_relaxed);

  double current_min = stats.min_value.load(std::memory_order_relaxed);
  while (value < current_min) {
    if (stats.min_value.compare_exchange_weak(current_min, value, std::memory_order_relaxed)) {
      m_dirty.store(true, std::memory_order_relaxed);
      break;
    }
  }

  double current_max = stats.max_value.load(std::memory_order_relaxed);
  while (value > current_max) {
    if (stats.max_value.compare_exchange_weak(current_max, value, std::memory_order_relaxed)) {
      m_dirty.store(true, std::memory_order_relaxed);
      break;
    }
  }
}

void StorageIndex::update_null(uint32 col_idx) {
  if (col_idx >= m_num_columns) return;

  auto &stats = m_column_stats[col_idx];
  stats.null_count.fetch_add(1, std::memory_order_relaxed);
  stats.has_null.store(true, std::memory_order_relaxed);
  m_dirty.store(true, std::memory_order_relaxed);
}

void StorageIndex::reset_stats() {
  for (auto &stats : m_column_stats) {
    stats.min_value.store(std::numeric_limits<double>::max(), std::memory_order_relaxed);
    stats.max_value.store(std::numeric_limits<double>::lowest(), std::memory_order_relaxed);
    stats.sum.store(0.0, std::memory_order_relaxed);
    stats.avg.store(0.0, std::memory_order_relaxed);
    stats.null_count.store(0, std::memory_order_relaxed);
    stats.has_null.store(false, std::memory_order_relaxed);
    stats.distinct_count.store(0, std::memory_order_relaxed);

    std::lock_guard slock(stats.m_string_mutex);
    stats.min_string.clear();
    stats.max_string.clear();
    stats.has_string_seen = false;
  }
}

void StorageIndex::rebuild(Imcu *imcu) {
  Imcu *target = imcu ? imcu : m_owner;
  if (!target) return;

  target->update_storage_index();
}

std::optional<StorageIndex::ColumnStats> StorageIndex::get_column_stats_snapshot(uint32 col_idx) const {
  if (col_idx >= m_num_columns) return std::nullopt;

  std::shared_lock lock(m_mutex);
  // Return a value snapshot: atomic members are loaded, and the
  // string/histogram members are copied under ColumnStats' own mutex.
  return m_column_stats[col_idx];
}

bool StorageIndex::can_skip_imcu(const std::vector<std::unique_ptr<Predicate>> &predicates) const {
  if (predicates.empty()) return false;  // No predicates, cannot skip

  std::shared_lock<std::shared_mutex> mutation_lock;
  if (m_owner) mutation_lock = std::shared_lock<std::shared_mutex>(m_owner->mutation_mutex());

  return can_skip_imcu_locked(predicates);
}

bool StorageIndex::can_skip_imcu_locked(const std::vector<std::unique_ptr<Predicate>> &predicates) const {
  if (predicates.empty()) return false;  // No predicates, cannot skip

  if (m_pruning_invalid.load(std::memory_order_acquire)) {
    DBUG_PRINT("storage_index", ("Storage Index pruning state is invalid; pruning disabled for correctness"));
    return false;
  }

  for (const auto &pred_ptr : predicates) {
    if (!pred_ptr) continue;

    if (can_skip_predicate(pred_ptr.get())) {
      DBUG_PRINT("storage_index", ("IMCU can be skipped due to predicate: %s", pred_ptr->to_string().c_str()));
      return true;
    }
  }

  return false;
}

bool StorageIndex::can_skip_predicate(const Predicate *pred) const {
  if (!pred) return false;

  return (pred->is_compound()) ? can_skip_compound_predicate(static_cast<const Compound_Predicate *>(pred))
                               : can_skip_simple_predicate(static_cast<const Simple_Predicate *>(pred));
}

bool StorageIndex::can_skip_simple_predicate(const Simple_Predicate *pred) const {
  if (!pred) return false;

  uint32 col_idx = pred->column_id;
  // Validate column index
  if (col_idx >= m_num_columns) return false;

  // IS NULL / IS NOT NULL are decided purely from the per-column NULL counters,
  // which are exact for every column type: update_storage_index() rebuilds them
  // after reset_stats(), and every path that writes a null mask calls
  // invalidate_pruning() first. They carry no comparison value, so the
  // ordering-precision and collation limits gated below do not apply to them.
  // Deciding them here is also what makes this pruning reachable at all:
  // PredicateValue::null_value() is typed NULL_VALUE, which matches neither the
  // numeric nor the string dispatch arm further down.
  if (pred->m_oper == PredicateOperator::IS_NULL)
    return !get_has_null(col_idx);  // No NULL was ever recorded, so no row can satisfy `col IS NULL`.

  if (pred->m_oper == PredicateOperator::IS_NOT_NULL) {
    // Every live row is NULL, so no row can satisfy `col IS NOT NULL`.
    // Owner-less is a valid state for this class (see the m_owner guard at the
    // top of can_skip_imcu); 0 rows keeps the decision conservative.
    const size_t total_rows = m_owner ? m_owner->get_row_count() : 0;
    return total_rows > 0 && get_null_count(col_idx) >= total_rows;
  }

  // Pruning may be conservative, but it must never reject a matching IMCU.
  // Current string stats use binary byte order instead of MySQL collation;
  // DECIMAL and BIGINT zone maps pass through double and may lose ordering
  // precision. Keep those predicates as row filters until exact stats exist.
  // Prefix membership compares a prefix, which the numeric and string
  // min/max zone maps cannot decide; leave it to batch evaluation.
  if (pred->prefix_length() > 0) return false;

  const auto col_type = pred->column_type.load(std::memory_order_acquire);
  const Field *field = pred->field_meta.load(std::memory_order_acquire);
  if (field != nullptr && field->is_unsigned()) return false;

  if (pred->value.type == PredicateValueType::STRING || pred->value.type == PredicateValueType::DECIMAL ||
      col_type == MYSQL_TYPE_DECIMAL || col_type == MYSQL_TYPE_NEWDECIMAL || col_type == MYSQL_TYPE_LONGLONG ||
      col_type == MYSQL_TYPE_FLOAT || col_type == MYSQL_TYPE_DOUBLE)
    return false;

  if (pred->value.type == PredicateValueType::INT64 || pred->value.type == PredicateValueType::DOUBLE ||
      pred->value.type == PredicateValueType::DECIMAL) {
    const double min_val = get_min_value(col_idx);
    const double max_val = get_max_value(col_idx);
    const size_t null_cnt = get_null_count(col_idx);
    // Evaluate based on operator
    switch (pred->m_oper) {
      case PredicateOperator::EQUAL: {
        // pattern: col = value: Can skip if value is outside [min, max] range
        double target = pred->value.as_double();
        if (target < min_val || target > max_val) return true;
      } break;
      case PredicateOperator::NOT_EQUAL: {
        // col != value.  Only skip when there are no NULLs and every non-NULL
        // value equals the target; otherwise min/max (which cover only
        // non-NULL values) cannot prove the IMCU is empty.
        double target = pred->value.as_double();
        if (null_cnt == 0 && Utils::are_equal(min_val, max_val) && Utils::are_equal(min_val, target)) return true;
      } break;
      case PredicateOperator::GREATER_THAN: {
        // col > value: Can skip if max_val <= value (all values too small)
        double target = pred->value.as_double();
        if (max_val <= target) return true;
      } break;
      case PredicateOperator::GREATER_EQUAL: {
        // col >= value: Can skip if max_val < value
        double target = pred->value.as_double();
        if (max_val < target) return true;
      } break;
      case PredicateOperator::LESS_THAN: {
        // col < value: Can skip if min_val >= value (all values too large)
        double target = pred->value.as_double();
        if (min_val >= target) return true;
      } break;
      case PredicateOperator::LESS_EQUAL: {
        // col <= value: Can skip if min_val > value
        double target = pred->value.as_double();
        if (min_val > target) return true;
      } break;
      case PredicateOperator::BETWEEN: {
        // col BETWEEN min_value AND max_value Can skip if ranges don't overlap
        double lower = pred->value.as_double();
        double upper = pred->value2.as_double();
        if (max_val < lower || min_val > upper) return true;
      } break;
      case PredicateOperator::NOT_BETWEEN: {
        // col NOT BETWEEN min_value AND max_value: Can skip if entire IMCU range is within the BETWEEN range
        double lower = pred->value.as_double();
        double upper = pred->value2.as_double();
        if (min_val >= lower && max_val <= upper) return true;
      } break;
      case PredicateOperator::IN: {
        // col IN (val1, val2, val3, ...) : Can skip if all values in the IN list are outside [min, max]
        bool all_outside{true};
        for (const auto &val : pred->value_list) {
          double target = val.as_double();
          if (target >= min_val && target <= max_val) {
            all_outside = false;
            break;
          }
        }

        if (all_outside) return true;
      } break;
      case PredicateOperator::NOT_IN: {
        // col NOT IN (val1, val2, val3, ...) Can skip only if IMCU contains exactly the excluded values
        // This is rare, so we conservatively return false (Too complex to determine precisely with min/max only)
      } break;
      case PredicateOperator::LIKE:
      case PredicateOperator::NOT_LIKE:
      case PredicateOperator::REGEXP:
      case PredicateOperator::NOT_REGEXP: {
        DBUG_PRINT("storage_index", ("String pattern predicate, cannot use Storage Index"));
        break;
      }
      default:
        DBUG_PRINT("storage_index", ("Unknown operator %d, cannot use Storage Index", static_cast<int>(pred->m_oper)));
        break;
    }
  } else if (pred->value.type == PredicateValueType::STRING) {
    // String-type predicate: use min_string / max_string for lexicographic pruning.
    if (!has_string_stats(col_idx)) return false;

    const std::string min_str = get_min_string(col_idx);
    const std::string max_str = get_max_string(col_idx);

    switch (pred->m_oper) {
      case PredicateOperator::EQUAL: {
        const std::string &target = pred->value.as_string();
        if (target < min_str || target > max_str) return true;
      } break;
      case PredicateOperator::NOT_EQUAL: {
        const std::string &target = pred->value.as_string();
        if (min_str == max_str && min_str == target) return true;
      } break;
      case PredicateOperator::GREATER_THAN: {
        const std::string &target = pred->value.as_string();
        if (max_str <= target) return true;
      } break;
      case PredicateOperator::GREATER_EQUAL: {
        const std::string &target = pred->value.as_string();
        if (max_str < target) return true;
      } break;
      case PredicateOperator::LESS_THAN: {
        const std::string &target = pred->value.as_string();
        if (min_str >= target) return true;
      } break;
      case PredicateOperator::LESS_EQUAL: {
        const std::string &target = pred->value.as_string();
        if (min_str > target) return true;
      } break;
      case PredicateOperator::BETWEEN: {
        const std::string &lower = pred->value.as_string();
        const std::string &upper = pred->value2.as_string();
        if (max_str < lower || min_str > upper) return true;
      } break;
      case PredicateOperator::NOT_BETWEEN: {
        const std::string &lower = pred->value.as_string();
        const std::string &upper = pred->value2.as_string();
        if (min_str >= lower && max_str <= upper) return true;
      } break;
      case PredicateOperator::IN: {
        bool all_outside{true};
        for (const auto &val : pred->value_list) {
          const std::string &target = val.as_string();
          if (target >= min_str && target <= max_str) {
            all_outside = false;
            break;
          }
        }

        if (all_outside) return true;
      } break;
      case PredicateOperator::LIKE: {
        // Prefix pattern "abc%" — extract prefix and prune with range.
        const std::string &pattern = pred->value.as_string();
        if (!pattern.empty() && pattern.back() == '%') {
          // Check if pattern has exactly one '%' at the end (simple prefix).
          if (pattern.find('%') == pattern.size() - 1) {
            std::string prefix = pattern.substr(0, pattern.size() - 1);
            // If max_str < prefix, no string can match (all strings are
            // lexicographically before the prefix).
            if (!prefix.empty() && max_str < prefix) return true;
            // If min_str does not start with prefix and min_str > prefix,
            // then all strings are after any possible match.
            // More precisely: the set of strings matching "prefix%" is
            // [prefix, prefix+\xFF\xFF...).  If max_str < prefix, no match.
            // (The upper-bound check is not tight without the successor.)
          }
        }
      } break;
      default:
        break;
    }
  } else {
    return false;  // Cannot skip
  }

  return false;  // Cannot skip
}

bool StorageIndex::can_skip_compound_predicate(const Compound_Predicate *pred) const {
  if (!pred || pred->children.empty()) return false;

  switch (pred->m_oper) {
    case PredicateOperator::AND: {
      for (const auto &child : pred->children) {
        if (can_skip_predicate(child.get())) {
          DBUG_PRINT("storage_index", ("AND: child predicate allows skip: %s", child->to_string().c_str()));
          return true;  // One false conjunct → entire AND is false
        }
      }

      DBUG_PRINT("storage_index", ("AND: no child predicate allows skip, cannot skip"));
      return false;
    } break;
    case PredicateOperator::OR: {
      // Logical OR: (pred1 OR pred2 OR pred3)
      for (const auto &child : pred->children) {
        if (!can_skip_predicate(child.get())) {
          DBUG_PRINT("storage_index", ("OR: child predicate prevents skip: %s", child->to_string().c_str()));
          return false;
        }
      }

      DBUG_PRINT("storage_index", ("OR: all child predicates allow skip, SKIP"));
      return true;
    } break;
    case PredicateOperator::NOT: {
      // Logical NOT: NOT(pred) Can skip if child predicate would NOT allow skipping
      // (Inverses the logic)
      if (pred->children.size() != 1) {
        DBUG_PRINT("storage_index", ("NOT: expected 1 child, got %zu, cannot evaluate", pred->children.size()));
        return false;
      }

      bool child_allows_skip [[maybe_unused]] = can_skip_predicate(pred->children[0].get());
      DBUG_PRINT("storage_index", ("NOT: child_allows_skip=%d, conservative: cannot skip", child_allows_skip));
      return false;
    } break;
    default:
      DBUG_PRINT("storage_index", ("Unknown compound operator %d", static_cast<int>(pred->m_oper)));
      return false;
  }
}

double StorageIndex::estimate_selectivity(const std::vector<Predicate> &predicates) const {
  if (predicates.empty()) return 1.0;

  double selectivity{1.0};

  for (const auto &pred : predicates) {
    double pred_selectivity = pred.estimate_selectivity(this);
    selectivity *= pred_selectivity;
  }

  return std::max(0.0001, std::min(1.0, selectivity));
}

void StorageIndex::update_string_stats(uint32 col_idx, std::string_view value) {
  if (col_idx >= m_num_columns) return;

  auto &stats = m_column_stats[col_idx];
  std::lock_guard lock(stats.m_string_mutex);
  if (!stats.has_string_seen || value < std::string_view(stats.min_string)) {
    if (value.empty())
      stats.min_string.clear();
    else
      stats.min_string.assign(value.data(), value.size());
    m_dirty.store(true, std::memory_order_relaxed);
  }

  if (!stats.has_string_seen || value > std::string_view(stats.max_string)) {
    if (value.empty())
      stats.max_string.clear();
    else
      stats.max_string.assign(value.data(), value.size());
    m_dirty.store(true, std::memory_order_relaxed);
  }

  stats.has_string_seen = true;
}

bool StorageIndex::serialize(std::ostream &out) const {
  std::shared_lock lock(m_mutex);

  // Write number of columns
  out.write(reinterpret_cast<const char *>(&m_num_columns), sizeof(m_num_columns));

  // Write statistics for each column (load atomic values)
  for (const auto &stats : m_column_stats) {
    double min_val = stats.min_value.load(std::memory_order_acquire);
    double max_val = stats.max_value.load(std::memory_order_acquire);
    double sum_val = stats.sum.load(std::memory_order_acquire);
    double avg_val = stats.avg.load(std::memory_order_acquire);
    size_t null_cnt = stats.null_count.load(std::memory_order_acquire);
    bool has_nulls = stats.has_null.load(std::memory_order_acquire);
    size_t distinct_cnt = stats.distinct_count.load(std::memory_order_acquire);

    out.write(reinterpret_cast<const char *>(&min_val), sizeof(min_val));
    out.write(reinterpret_cast<const char *>(&max_val), sizeof(max_val));
    out.write(reinterpret_cast<const char *>(&sum_val), sizeof(sum_val));
    out.write(reinterpret_cast<const char *>(&avg_val), sizeof(avg_val));
    out.write(reinterpret_cast<const char *>(&null_cnt), sizeof(null_cnt));
    out.write(reinterpret_cast<const char *>(&has_nulls), sizeof(has_nulls));
    out.write(reinterpret_cast<const char *>(&distinct_cnt), sizeof(distinct_cnt));

    // Serialize string data with protection
    std::lock_guard string_lock(stats.m_string_mutex);
    size_t min_str_len = stats.min_string.size();
    size_t max_str_len = stats.max_string.size();
    out.write(reinterpret_cast<const char *>(&min_str_len), sizeof(min_str_len));
    if (min_str_len > 0) {
      out.write(stats.min_string.c_str(), min_str_len);
    }

    out.write(reinterpret_cast<const char *>(&max_str_len), sizeof(max_str_len));
    if (max_str_len > 0) {
      out.write(stats.max_string.c_str(), max_str_len);
    }
  }

  return out.good();
}

bool StorageIndex::deserialize(std::istream &in) {
  // Unused today: the snapshot path rebuilds the zone map instead of restoring
  // it. Validate before allocating anyway, so the first caller does not inherit
  // a resize() sized straight from a truncated file.
  constexpr size_t kMaxColumns{4096};  // MAX_FIELDS
  constexpr size_t kMaxStringStat = 64 * 1024;

  std::unique_lock lock(m_mutex);

  // Read number of columns
  size_t num_columns{0};
  in.read(reinterpret_cast<char *>(&num_columns), sizeof(num_columns));
  if (!in.good() || num_columns > kMaxColumns) return false;

  m_num_columns = num_columns;
  m_column_stats.clear();
  m_column_stats.resize(m_num_columns);
  // Read statistics for each column (store to atomic values)
  for (auto &stats : m_column_stats) {
    double min_val, max_val, sum_val, avg_val;
    size_t null_cnt, distinct_cnt;
    bool has_nulls;

    in.read(reinterpret_cast<char *>(&min_val), sizeof(min_val));
    in.read(reinterpret_cast<char *>(&max_val), sizeof(max_val));
    in.read(reinterpret_cast<char *>(&sum_val), sizeof(sum_val));
    in.read(reinterpret_cast<char *>(&avg_val), sizeof(avg_val));
    in.read(reinterpret_cast<char *>(&null_cnt), sizeof(null_cnt));
    in.read(reinterpret_cast<char *>(&has_nulls), sizeof(has_nulls));
    in.read(reinterpret_cast<char *>(&distinct_cnt), sizeof(distinct_cnt));
    if (!in.good()) return false;

    stats.min_value.store(min_val);
    stats.max_value.store(max_val);
    stats.sum.store(sum_val);
    stats.avg.store(avg_val);
    stats.null_count.store(null_cnt);
    stats.has_null.store(has_nulls);
    stats.distinct_count.store(distinct_cnt);

    // Deserialize string data with protection
    std::lock_guard string_lock(stats.m_string_mutex);
    size_t min_str_len{0}, max_str_len{0};
    in.read(reinterpret_cast<char *>(&min_str_len), sizeof(min_str_len));
    if (!in.good() || min_str_len > kMaxStringStat) return false;

    if (min_str_len > 0) {
      stats.min_string.resize(min_str_len);
      in.read(&stats.min_string[0], min_str_len);
      if (!in.good()) return false;
    }

    in.read(reinterpret_cast<char *>(&max_str_len), sizeof(max_str_len));
    if (!in.good() || max_str_len > kMaxStringStat) return false;

    if (max_str_len > 0) {
      stats.max_string.resize(max_str_len);
      in.read(&stats.max_string[0], max_str_len);
      if (!in.good()) return false;
    }
    // Without this the first update_string_stats() after a restore sees "no
    // string seen" and overwrites both bounds with that one value.
    // Can't distinguish an all-empty-string column; that needs the flag
    // serialized, i.e. a format change.
    stats.has_string_seen = (min_str_len > 0 || max_str_len > 0);
  }

  return in.good();
}
}  // namespace Imcs
}  // namespace ShannonBase
