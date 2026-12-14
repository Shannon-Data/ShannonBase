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

   Copyright (c) 2023, 2026 Shannon Data AI and/or its affiliates.

   The fundmental code for imcs optimizer.
*/
#ifndef __SHANNONBASE_OPTIMIZER_H__
#define __SHANNONBASE_OPTIMIZER_H__

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "include/field_types.h"  //enum_field_types

#include "storage/rapid_engine/cost/cost.h"
#include "storage/rapid_engine/imcs/predicate.h"
#include "storage/rapid_engine/include/rapid_types.h"

namespace ShannonBase {
enum class AggregateStrategy : uint8_t { STREAMING = 0, HASH };
}

#include "storage/rapid_engine/optimizer/query_plan.h"
#include "storage/rapid_engine/optimizer/rules/rule.h"
#include "storage/rapid_engine/optimizer/utils.h"

class THD;
class Query_expression;
class JOIN;
class AccessPath;
class Item_func;
class Item_cond;
class Item_func_between;
class Item_func_in;
class Item_func_like;
struct Index_lookup;
class SEL_ARG;
class QUICK_RANGE;
class RelationalExpression;

namespace ShannonBase {
namespace Optimizer {
/**
 * @brief Per-statement context threaded through optimization and iterator
 *        construction.
 *
 * It used to carry a Statistics* from StatisticsFactory, which never had
 * anything assigned to it and which nothing ever read. The real statistics
 * live in IMCS (ColumnStatistics, StorageIndex, SelectivityEstimator) and are
 * reached from there. The struct stays because it is what the PathGenerator
 * entry points take; it has nothing to carry yet.
 */
typedef struct OptimizeContext {
} OptimizeContext;

class Rule;
class CostEstimator;
class CardinalityEstimator;

struct TranslateState {
  // Demand on the output edge, propagated by batch-capable consumers only.
  bool batch_requested{false};
  // The enclosing NLJ has already priced batching across all lookup probes.
  bool costed_batch_lookup{false};
  // Set of tables covered by the current AccessPath node
  table_map state_map{0};

  // Filter information
  struct {
    Item *condition{nullptr};
    table_map zero_row_state_map{0};
  } filter;

  std::unique_ptr<PlanNode> plan_node;

  // Join semantic flags
  bool has_from_inner{false};
  bool has_from_outer{false};
  bool is_outer_join{false};
  bool is_semi_join{false};

  inline bool covers_table(table_map tmap) const { return (state_map & tmap) == tmap; }
};

/**
 * @brief Main optimizer class for query optimization
 *
 * The Optimizer class handles query optimization using cost-based optimization
 * techniques and rule-based transformations.
 */
class Optimizer : public MemoryObject {
 public:
  Optimizer() = default;

  explicit Optimizer(std::shared_ptr<Query_expression> &, const std::shared_ptr<CostEstimator> &) {}

  template <typename T, typename... Args>
  T *add_rule(Args &&...args) {
    static_assert(std::is_base_of<Rule, T>::value, "T must derive from Rule");
    auto rule = std::make_unique<T>(std::forward<Args>(args)...);
    T *ptr = rule.get();
    m_optimize_rules.emplace_back(std::move(rule));
    return ptr;
  }

  void AddDefaultRules();

  Plan Optimize(const OptimizeContext *context, const THD *thd, const JOIN *join);

  /**
   * Convert MySQL Item to Rapid Predicate
   *
   * This function translates MySQL's Item expression tree into our custom
   * Predicate representation for optimized execution in IMCS.
   *
   * @param thd Thread handler
   * @param item MySQL Item to convert
   * @return Converted Predicate, or nullptr if not convertible
   */
  static std::unique_ptr<Imcs::Predicate> convert_item_to_predicate(const THD *thd, const Item *item);

  /**
   * Convert Index_lookup to Predicate
   *
   * Index_lookup contains range conditions for index scans.
   * This function extracts the range conditions and converts them to predicates.
   *
   * The items[] array may contain:
   * 1. Constants lookup(for simple WHERE conditions like "id = 5")
   * 2. Dynamic lookup Field references from other tables (for JOIN conditions like "t1.id = t2.id")
   *
   * For case 2, we CANNOT convert to a simple predicate with a constant value.
   * Instead, we need to recognize this as a JOIN condition that will be evaluated dynamically during execution.
   *
   * @param thd Thread handler
   * @param lookup Index lookup information
   * @param table source table object.
   * @return Converted Predicate representing the index range conditions
   */
  static std::unique_ptr<Imcs::Predicate> convert_item_to_predicate(const THD *thd, const Index_lookup *lookup,
                                                                    const TABLE *table = nullptr);

  // Rapid cost calculator, HGO AccessPath estimation.
  static inline bool RapidEstimateJoinCostHGO(THD *thd, const JOIN &join, double *secondary_engine_cost) {
    // using Rapid Engine cost estimation algorithm.
    auto *cost_model =
        ShannonBase::Optimizer::CostModelServer::Instance(ShannonBase::Optimizer::CostEstimator::Type::RPD_ENG);
    if (cost_model) *secondary_engine_cost = cost_model->cost(&join);

    return false;
  }

 private:
  Plan get_query_plan(OptimizeContext *context, THD *thd, const JOIN *join);
  bool translate_access_path(TranslateState *state, THD *thd, AccessPath *path, const JOIN *join);

  /**
   * Helper functions for Item to Predicate conversion
   */
  static std::unique_ptr<Imcs::Predicate> convert_func_item_to_predicate(const THD *thd, const Item_func *func);
  static std::unique_ptr<Imcs::Predicate> convert_cond_item_to_predicate(const THD *thd, const Item_cond *cond);

  static std::unique_ptr<Imcs::Predicate> convert_comparison_to_predicate(const THD *thd, const Item_func *func,
                                                                          Imcs::PredicateOperator op);
  static std::unique_ptr<Imcs::Predicate> convert_between_to_predicate(const THD *thd,
                                                                       const Item_func_between *between);
  static std::unique_ptr<Imcs::Predicate> convert_in_to_predicate(const THD *thd, const Item_func_in *in_func);
  static std::unique_ptr<Imcs::Predicate> convert_isnull_to_predicate(const THD *thd, const Item_func *func);
  static std::unique_ptr<Imcs::Predicate> convert_isnotnull_to_predicate(const THD *thd, const Item_func *func);
  static std::unique_ptr<Imcs::Predicate> convert_like_to_predicate(const THD *thd, const Item_func_like *like_func,
                                                                    bool is_negated);
  static std::unique_ptr<Imcs::Predicate> convert_range_to_predicate(const QUICK_RANGE *qr, const TABLE *table,
                                                                     int index_no);
  static bool decode_key_value(const uchar *key_ptr, const Field *field, Imcs::PredicateValue &out_value);
  /**
   * Decode one SEL_ARG bound (min_value / max_value). Both are handler key
   * images prefixed by a NULL-flag byte for nullable fields, exactly like
   * QUICK_RANGE::min_key, so they share decode_key_value().
   */
  static Imcs::PredicateValue extract_sel_arg_bound(const SEL_ARG *sel_arg, const uchar *bound);

  void extract_join_conditions(const RelationalExpression *expr, std::vector<Item *> &out_conditions);
  void extract_post_join_filters(const JoinPredicate *pred, table_map covered_tables, std::vector<Item *> &out_filters);
  void walk_relational_expression(const RelationalExpression *expr,
                                  std::function<bool(const RelationalExpression *)> func);

  bool handle_outerjoin_zerorows(TranslateState *parent_state, THD *thd, AccessPath *path, const JOIN *join,
                                 TranslateState &inner_state);

  inline void make_native_plan(TranslateState *parent_state, AccessPath *path) {
    auto native = std::make_unique<MySQLNative>();
    native->original_path = path;
    parent_state->plan_node = std::move(native);
    parent_state->state_map = ShannonBase::Optimizer::Utils::get_tablescovered(path);
  }

  /**
   * Convert QUICK_RANGE to Predicate
   *
   * QUICK_RANGE represents a range scan on an index.
   * It contains min/max values and flags for each key part.
   *
   * @param thd Thread handler
   * @param range Quick range information
   * @param key_part Key part information
   * @return Converted Predicate representing the range
   */
  static std::unique_ptr<Imcs::Predicate> convert_quick_range_to_predicate(const THD *thd, const QUICK_RANGE *range,
                                                                           const KEY_PART_INFO *key_part);
  /**
   * Convert SEL_ARG tree to Predicate
   *
   * SEL_ARG represents the range tree for index optimization.
   * It's a red-black tree structure containing range intervals.
   *
   * @param thd Thread handler
   * @param sel_arg Range tree root
   * @param key_part Key part information
   * @return Converted Predicate
   */
  static std::unique_ptr<Imcs::Predicate> convert_sel_arg_to_predicate(const THD *thd, const SEL_ARG *sel_arg,
                                                                       const KEY_PART_INFO *key_part);
  static Imcs::PredicateValue extract_value_from_key_part(const THD *thd, const uchar *key_ptr,
                                                          const KEY_PART_INFO *key_part, enum_field_types field_type);
  static Imcs::PredicateValue extract_value_from_sel_arg(const THD *thd, const SEL_ARG *sel_arg,
                                                         enum_field_types field_type);
  static Imcs::PredicateValue extract_value_from_sel_arg_min(const THD *thd, const SEL_ARG *sel_arg,
                                                             enum_field_types field_type);
  static Imcs::PredicateValue extract_value_from_sel_arg_max(const THD *thd, const SEL_ARG *sel_arg,
                                                             enum_field_types field_type);
  static Imcs::PredicateValue extract_value_from_item(const THD *thd, const Item *item,
                                                      enum_field_types target_type = MYSQL_TYPE_NULL,
                                                      const Field *target_field = nullptr);

  /** A constant bound, and whether the extractor lost a non-NULL constant on the
    way. A NULL bound is read as 0 by the vectorized comparison, so a predicate
    built on a lost one must not be pushed; a literal NULL is a value rather than
    a loss, and the comparison call sites decline to push that too. */
  struct ExtractedBound {
    Imcs::PredicateValue value;
    bool lost{false};
  };

  static ExtractedBound extract_bound(const THD *thd, const Item *item, enum_field_types target_type,
                                      const Field *target_field);
  static Imcs::PredicateOperator swap_operator(Imcs::PredicateOperator op);

  std::atomic<bool> m_registered{false};
  std::vector<std::unique_ptr<Rule>> m_optimize_rules;
};

/**
 * @brief Metrics collector for optimization rules
 *
 * Tracks performance metrics for individual optimization rules,
 * including rule name and execution duration.
 */
class RuleMetrics {
 public:
  explicit RuleMetrics(const std::string &rule_name, const std::chrono::nanoseconds duration)
      : m_rule_name{rule_name}, m_duration{duration} {}

 private:
  std::string m_rule_name;
  std::chrono::nanoseconds m_duration;
};

/**
 * @brief High-resolution timer for performance measurement
 *
 * Utility class for measuring execution times during optimization.
 * Uses steady_clock for monotonic timing measurements.
 */
class Timer final {
 public:
  Timer();
  std::chrono::nanoseconds lap();
  std::string lap_formatted();

 private:
  std::chrono::steady_clock::time_point m_begin;
};
}  // namespace Optimizer
}  // namespace ShannonBase
#endif  //__SHANNONBASE_OPTIMIZER_H__
