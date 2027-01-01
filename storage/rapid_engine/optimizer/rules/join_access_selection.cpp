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

*/
#include "storage/rapid_engine/optimizer/rules/join_access_selection.h"

#include <algorithm>
#include <cmath>

#include "sql/item_sum.h"
#include "sql/opt_hints.h"
#include "sql/opt_trace.h"
#include "sql/sql_class.h"
#include "sql/sql_opt_exec_shared.h"
#include "sql/sql_optimizer.h"
#include "storage/rapid_engine/cost/cost.h"
#include "storage/rapid_engine/executor/iterators/record_iterator.h"
#include "storage/rapid_engine/optimizer/optimizer.h"
#include "storage/rapid_engine/optimizer/utils.h"

namespace ShannonBase {
namespace Optimizer {
JoinAccessSelection::Strategy JoinAccessSelection::Choose(double baseline, double serial, double parallel,
                                                          double hash) {
  const auto valid = [](double cost) { return std::isfinite(cost) && cost > 0; };
  // Zero denotes an unavailable alternative. An invalid price is not
  // evidence that the other candidate is cheaper.
  if (!valid(baseline) || !valid(serial) || (parallel != 0 && !valid(parallel)) || (hash != 0 && !valid(hash)))
    return Strategy::Keep;

  const bool workers = valid(parallel) && parallel < serial;
  const double lookup = workers ? parallel : serial;

  if (valid(hash) && hash < std::min(baseline, lookup)) return Strategy::Hash;
  if (serial > baseline || lookup >= baseline) return Strategy::Keep;

  return workers ? Strategy::ParallelLookup : Strategy::SerialLookup;
}

// Widen only when the original join predicate itself supplies exactly the
// lookup equality. Other REF shapes require the translator's key reconstruction.
bool JoinAccessSelection::MatchesLookup(const JoinPredicate *predicate, Field *outer, Field *inner) {
  const auto *expr = predicate ? predicate->expr : nullptr;
  if (!expr || expr->type != RelationalExpression::INNER_JOIN || !expr->join_conditions.empty() ||
      expr->equijoin_conditions.size() != 1)
    return false;

  auto *eq = expr->equijoin_conditions[0];
  if (!eq || !Utils::is_simple_equijoin(eq)) return false;

  auto *a = eq->get_arg(0)->real_item();
  auto *b = eq->get_arg(1)->real_item();
  if (a->type() != Item::FIELD_ITEM || b->type() != Item::FIELD_ITEM) return false;

  Field *left = down_cast<Item_field *>(a)->field;
  Field *right = down_cast<Item_field *>(b)->field;
  return (left == outer && right == inner) || (left == inner && right == outer);
}

namespace {
// Only use field equalities in the same comparison domain as the unique
// index. Coercion (e.g. VARCHAR = INT) can match several distinct keys.
struct GroupDependencies {
  std::vector<TABLE *> tables;
  std::vector<std::pair<Field *, Field *>> equalities;

  bool Collect(const PlanNode *node) {
    using Type = PlanNode::Type;
    if (!node) return false;
    if (node->type() == Type::FILTER) return node->children.size() == 1 && Collect(node->children.front().get());
    if (node->type() == Type::SCAN) {
      TABLE *table = static_cast<const ScanTable *>(node)->source_table;
      if (!table || !table->s || table->is_nullable() || !table->pos_in_table_list) return false;
      tables.push_back(table);
      return true;
    }
    if (node->type() != Type::HASH_JOIN || node->children.size() != 2) return false;
    const auto &join = *static_cast<const HashJoin *>(node);
    if (join.join_type != JoinType::INNER || !Collect(join.children[0].get()) || !Collect(join.children[1].get()))
      return false;

    for (Item *condition : join.join_conditions) {
      if (!Utils::is_simple_equijoin(condition)) continue;
      auto *eq = down_cast<Item_func_eq *>(condition);
      Field *a = down_cast<Item_field *>(eq->get_arg(0)->real_item())->field;
      Field *b = down_cast<Item_field *>(eq->get_arg(1)->real_item())->field;
      if (!a || !b || a->is_nullable() || b->is_nullable() || !a->eq_def(b) || a->result_type() != eq->compare_type() ||
          (eq->compare_type() == STRING_RESULT && eq->compare_collation() != a->charset()))
        continue;
      equalities.emplace_back(a, b);
      equalities.emplace_back(b, a);
    }
    return true;
  }

  // The same proof applies to a primary key and a complete NOT NULL
  // unique key. Never infer uniqueness from a prefix of a composite key.
  template <class Bound>
  static bool DeterminesRow(const KEY &key, Bound bound) {
    if (!(key.flags & HA_NOSAME) || (key.flags & HA_NULL_PART_KEY) || !key.user_defined_key_parts) return false;
    for (uint i = 0; i < key.user_defined_key_parts; ++i) {
      const auto &part = key.key_part[i];
      if (!part.field || part.field->is_nullable() || (part.key_part_flag & HA_PART_KEY_SEG) || !bound(part.field))
        return false;
    }
    return true;
  }

  table_map Closure(TABLE *root) const {
    table_map known = root->pos_in_table_list->map();
    table_map before;
    do {
      before = known;
      for (TABLE *table : tables) {
        const auto bit = table->pos_in_table_list->map();
        if (known & bit) continue;
        const auto bound = [&](Field *field) {
          return std::any_of(equalities.begin(), equalities.end(), [&](const auto &edge) {
            return edge.second == field && edge.first->table->pos_in_table_list &&
                   (edge.first->table->pos_in_table_list->map() & known);
          });
        };
        for (uint i = 0; i < table->s->keys; ++i) {
          if (DeterminesRow(table->key_info[i], bound)) {
            known |= bit;
            break;
          }
        }
      }
    } while (known != before);
    return known;
  }
};
}  // namespace

// Projection pruning has already run. Preserve the original Items, their
// collations and all representative-row fields. Only grouping equality changes.
std::vector<Item *> JoinAccessSelection::ReducedGroupKeys(const LocalAgg &agg, const PlanNode *probe) {
  if (agg.group_by.size() < 2) return {};
  GroupDependencies dependencies;
  if (!dependencies.Collect(probe)) return {};
  table_map required = 0;
  for (Item *key : agg.group_by) {
    if (!key || key->type() != Item::FIELD_ITEM) return {};
    Field *field = down_cast<Item_field *>(key)->field;
    if (!field || !field->table || !field->table->pos_in_table_list || !field->table->read_set ||
        !bitmap_is_set(field->table->read_set, field->field_index()) ||
        (field->result_type() == STRING_RESULT && key->collation.collation != field->charset()))
      return {};
    required |= field->table->pos_in_table_list->map();
  }
  std::vector<Item *> best;
  for (TABLE *table : dependencies.tables) {
    if (!(required & table->pos_in_table_list->map())) continue;
    for (uint i = 0; i < table->s->keys; ++i) {
      const KEY &key = table->key_info[i];
      if (key.user_defined_key_parts >= (best.empty() ? agg.group_by.size() : best.size())) continue;
      std::vector<Item *> candidate;
      const auto grouped = [&](Field *field) {
        for (Item *item : agg.group_by) {
          if (down_cast<Item_field *>(item)->field == field) {
            candidate.push_back(item);
            return true;
          }
        }
        return false;
      };
      if (GroupDependencies::DeterminesRow(key, grouped) && !(required & ~dependencies.Closure(table)))
        best = std::move(candidate);
    }
  }
  return best;
}

// Restrict this first substitution to an inner lookup immediately consumed
// by a hash aggregate. No join or filter crosses the aggregate boundary.
void JoinAccessSelection::SelectLookup(THD *thd, LocalAgg &agg) {
  using Type = PlanNode::Type;
  Plan &input = agg.children.front();
  auto &loop = *static_cast<NestLoopJoin *>(input.get());
  auto *path = loop.original_path;
  if (!path || path->type != AccessPath::NESTED_LOOP_JOIN || path->parameter_tables ||
      path->nested_loop_join().join_type != JoinType::INNER || !loop.batch_output_requested ||
      loop.children.size() != 2 || !loop.children[0] || !loop.children[1] || !agg.join || !agg.join->query_block)
    return;

  Opt_trace_object trace(&thd->opt_trace);
  trace.add_alnum("decision", "rapid_join_access");
  const auto keep = [&](const char *reason) { trace.add_alnum("kept", reason); };
  const auto *block = agg.join->query_block;
  const auto *hints = block->opt_hints_qb;
  const bool scalar = agg.is_global && agg.group_by.empty();
  if ((!scalar && (agg.group_by.empty() || (agg.strategy != AggregateStrategy::HASH && !agg.can_hash_sorted_loop))) ||
      agg.temptable_src || agg.key_set || agg.hash_output_order || (block->active_options() & SELECT_STRAIGHT_JOIN) ||
      (hints && (hints->is_specified(JOIN_ORDER_HINT_ENUM) || hints->is_specified(JOIN_PREFIX_HINT_ENUM) ||
                 hints->is_specified(JOIN_SUFFIX_HINT_ENUM))))
    return keep("aggregate_or_order");

  Plan &outer = loop.children[0];
  Plan *leaf = &loop.children[1];
  auto *filter = (*leaf)->type() == Type::FILTER ? static_cast<Filter *>(leaf->get()) : nullptr;
  if (filter) {
    if (!filter->condition || filter->children.size() != 1 || !filter->children[0] ||
        filter->condition->has_subquery() || filter->condition->is_non_deterministic())
      return keep("residual");
    leaf = &filter->children.front();
  }

  // A global aggregate can change input order only for order-independent
  // expressions. Keep ordered, approximate, DISTINCT and volatile cases.
  if (scalar) {
    if (filter || outer->type() != Type::SCAN || agg.aggregates.empty()) return keep("scalar_input");
    for (Item_func *function : agg.aggregates) {
      auto *sum = down_cast<Item_sum *>(function);
      if (sum->has_with_distinct() || sum->is_non_deterministic() || sum->has_subquery() ||
          (sum->sum_func() != Item_sum::COUNT_FUNC &&
           (sum->sum_func() != Item_sum::SUM_FUNC || sum->result_type() != DECIMAL_RESULT)))
        return keep("scalar_expression");
    }
  }

  auto *lookup = (*leaf)->original_path;
  if ((*leaf)->type() != Type::REF_LOOKUP || !lookup ||
      (lookup->type != AccessPath::REF && lookup->type != AccessPath::EQ_REF))
    return keep("not_lookup");

  const bool unique = lookup->type == AccessPath::EQ_REF;
  if (!unique && lookup->ref().reverse) return keep("reverse_scan");

  TABLE *table = unique ? lookup->eq_ref().table : lookup->ref().table;
  const Index_lookup *ref = unique ? lookup->eq_ref().ref : lookup->ref().ref;
  Field *field = Executor::detail::ParallelLookupKey(table, ref);
  if (!field || !table->pos_in_table_list || table->part_info || table->is_nullable() || ref->keypart_hash)
    return keep("lookup_key");
  // WideningLookupCost can fall back to REF fanout for a missing row
  // count. That estimate cannot price a full scan against a lookup.
  if (!table->file || table->file->stats.records == HA_POS_ERROR) return keep("unknown_scan_rows");
  const auto &key = table->key_info[ref->key].key_part[0];

  const auto *sort = outer->type() == Type::SORT ? static_cast<Sort *>(outer.get()) : nullptr;
  bool restore_order = false;
  if (sort && (sort->children.size() != 1 || !sort->children.front() ||
               !Utils::CanDiscardGroupingOrder(agg, *sort, &restore_order)))
    return keep("required_sort");

  auto *probe = sort ? sort->children.front().get() : outer.get();
  // Predicate pushdown can replace the filter with a residual node that
  // has no AccessPath. The original sort input still prices the complete
  // predicate. Use that estimate without replacing the rewritten subtree.
  auto *probe_path = probe->original_path;
  if (!probe_path && probe->type() == Type::FILTER && sort && sort->original_path &&
      sort->original_path->type == AccessPath::SORT)
    probe_path = sort->original_path->sort().child;

  if (!probe_path) return keep("missing_probe_path");

  if (!Utils::AnalyzePipelineCapabilities(thd, probe) ||
      !Utils::AnalyzePipelineCapabilities(thd, loop.children[1].get()) ||
      !Utils::AnalyzePipelineCapabilities(thd, &loop))
    return keep("batch_unavailable");

  std::vector<Item *> reduced_keys;
  if (sort && !restore_order) reduced_keys = ReducedGroupKeys(agg, probe);

  if (!scalar && agg.strategy == AggregateStrategy::STREAMING && reduced_keys.empty()) return keep("group_dependency");

  // Cost helpers emit individual anonymous trace records, so keep them
  // inside an array even when several build orientations are considered.
  double probes;
  LookupCosts costs;
  bool build_outer;
  {
    Opt_trace_array estimates(&thd->opt_trace, "estimates");
    probes = SelectivityEstimator::estimate_output_rows(thd, probe_path);
    // The scan may have gained a sampled predicate since enumeration.
    if (scalar && static_cast<ScanTable *>(probe)->prune_predicate && probe->estimated_rows != HA_POS_ERROR)
      probes = probe->estimated_rows;
    build_outer = Utils::PreferOuterLookupBuild(probe_path, table, probes);
    if (probes > 0 && std::isfinite(probes)) {
      WideningLookupCost(thd, lookup, probes, build_outer, probe_path, &costs);

      if (costs.lookup > 0 && !probe_path->parameter_tables && probe->type() != Type::STREAM) {
        LookupCosts alternative;
        WideningLookupCost(thd, lookup, probes, !build_outer, probe_path, &alternative);

        if (alternative.hash > 0 && alternative.spill == 0 && alternative.hash < costs.hash) {
          build_outer = !build_outer;
          costs = alternative;
        }
      }
    }
  }

  const double fanout = lookup->num_output_rows();
  if (!(probes > 0 && fanout > 0) || !std::isfinite(probes * fanout)) return keep("unknown_cardinality");
  if (!(costs.lookup > 0 && costs.table_rows > 0)) return keep("unknown_cost");

  // REF already charges the projected gather and fanout. Only discount
  // parallel range positioning. Coordinator replay is still serial.
  double saved_sort = sort ? std::max(0.0, sort->cost - probe_path->cost()) : 0.0;
  if (restore_order) {
    // Scale the existing sort price to the estimated output cardinality.
    // Keep the original path if grouping offers no ordering work reduction.
    const double groups = agg.estimated_rows;
    const double rows = sort->estimated_rows;
    if (!(groups > 0 && groups < rows && saved_sort > 0)) return keep("no_sort_reduction");

    const double output_cost = saved_sort * (groups * std::log2(groups)) / (rows * std::log2(rows));
    saved_sort -= output_cost;
    trace.add("sort_input_rows", rows).add("sort_output_groups", groups).add("output_sort_cost", output_cost);
  }
  constexpr double keys = Executor::detail::LookupSource::kKeys;
  const double workers = std::min<double>(Executor::Parallel::MaxThreads(thd), std::floor(probes / keys));
  double parallel = 0;
  if (workers >= 2 && fanout <= Executor::IndexProbeWindow::kRangeRows) {
    const double positioning = probes * RapidCostConstants::kArtRangeSetupCost;
    const double dispatch = std::ceil(probes / keys) * RapidCostConstants::kIndexLookupFixedOverhead;
    parallel = costs.lookup - positioning * (1 - 1 / workers) + dispatch;
  }

  const bool local_filter = !filter || !(filter->condition->used_tables() & ~table->pos_in_table_list->map());
  const bool hashable = local_filter && !table->force_index && !probe_path->parameter_tables && costs.spill == 0 &&
                        MatchesLookup(loop.source_join_predicate, field, key.field);
  // The newly exposed residual runs against the entire inner scan.
  const double hash =
      hashable ? costs.hash + (filter ? costs.table_rows * RapidCostConstants::kVectorCpuPerRow : 0) : 0;
  if (scalar) {
    // Price only the extra scattered range gathers. The base REF cost
    // already includes positioning, projected cell decoding and staging.
    // Serial reads cannot overlap random column loads across worker windows.
    const auto layout = Utils::projected_column_layout(table);
    if (!hashable || unique || fanout <= 1 || !layout.numeric_only || !(layout.row_bytes > 0))
      return keep("scalar_lookup");
    const double bytes = probes * (fanout - 1) * layout.row_bytes;
    constexpr double kSerialGatherPerByte = 0.004;
    constexpr double kParallelGatherPerByte = 0.0002;
    costs.lookup += bytes * kSerialGatherPerByte;
    if (parallel > 0) parallel += bytes * kParallelGatherPerByte;
    trace.add("gather_bytes", bytes).add("lookup_workers", workers);
  }
  const Strategy method = JoinAccessSelection::Choose(costs.lookup + saved_sort, costs.lookup, parallel, hash);
  trace.add_utf8("table", table->s->table_name.str)
      .add("probes", probes)
      .add("fanout", fanout)
      .add("sort_saving", saved_sort)
      .add("serial", costs.lookup)
      .add("parallel", parallel)
      .add("hash", hash)
      .add("build_outer", build_outer);
  if (method == Strategy::Keep) return keep("no_saving");

  std::unique_ptr<HashJoin> replacement;
  if (method == Strategy::Hash) {
    auto scan = std::make_unique<ScanTable>();
    scan->source_table = table;
    scan->rpd_table = Utils::rpd_lookup_func()(table);
    if (!scan->rpd_table || !Utils::AnalyzePipelineCapabilities(thd, scan.get())) return keep("scan_unavailable");
    if (costs.table_rows >= static_cast<double>(HA_POS_ERROR)) return keep("unknown_scan_rows");
    scan->estimated_rows = static_cast<ha_rows>(costs.table_rows);
    scan->original_path = new (thd->mem_root) AccessPath();
    scan->original_path->type = AccessPath::TABLE_SCAN;
    scan->original_path->table_scan().table = table;
    scan->original_path->set_num_output_rows(costs.table_rows);
    replacement = std::make_unique<HashJoin>();
    replacement->original_path = path;
    replacement->estimated_rows = loop.estimated_rows;
    replacement->cost = probe->cost + hash;
    replacement->join_conditions.push_back(loop.source_join_predicate->expr->equijoin_conditions[0]);
    replacement->children.resize(2);
    *leaf = std::move(scan);
    if (filter)
      filter->estimated_rows = static_cast<ha_rows>(costs.table_rows * std::min(1.0, filter->estimated_rows / fanout));
  }

  if (!reduced_keys.empty()) {
    trace.add("original_group_keys", static_cast<ulonglong>(agg.group_by.size()))
        .add("reduced_group_keys", static_cast<ulonglong>(reduced_keys.size()));
    agg.group_by = std::move(reduced_keys);
    agg.strategy = AggregateStrategy::HASH;
  }
  if (sort) {
    if (restore_order) agg.hash_output_order = sort->order;

    Plan unsorted = std::move(outer->children.front());
    outer = std::move(unsorted);
    agg.requires_hash_grouping = true;
  }

  if (replacement) {
    if (!scalar) agg.requires_hash_grouping = true;
    replacement->children[build_outer ? 1 : 0] = std::move(outer);
    replacement->children[build_outer ? 0 : 1] = std::move(loop.children[1]);

    for (size_t i = 0; i < 2; ++i)
      replacement->child_multiplicity[i] =
          Utils::prove_at_most_one(replacement->children[i].get(), replacement->join_conditions);
    input = std::move(replacement);
    trace.add_alnum("selected", "hash");
  } else {
    loop.serial_lookup = method == Strategy::SerialLookup;
    loop.cost = probe->cost + (loop.serial_lookup ? costs.lookup : parallel);
    trace.add_alnum("selected", loop.serial_lookup ? "serial_lookup" : "parallel_lookup");
  }
}

void JoinAccessSelection::apply(Plan &root) {
  using Type = PlanNode::Type;
  THD *thd = current_thd;
  if (!thd || !thd->lex->using_hypergraph_optimizer()) return;

  DBUG_EXECUTE_IF("rapid_disable_join_access_selection", { return; });
  DBUG_EXECUTE_IF("rapid_force_vectorized_nlj", { return; });

  PlanNode *node = root.get();
  while (node && node->children.size() == 1 &&
         (node->type() == Type::SORT || node->type() == Type::TOP_N || node->type() == Type::STREAM ||
          node->type() == Type::LIMIT || node->type() == Type::FILTER)) {
    node = node->children.front().get();
  }

  if (!node || node->type() != Type::LOCAL_AGGREGATE || node->children.size() != 1 || !node->children.front()) return;

  auto &agg = *static_cast<LocalAgg *>(node);
  auto *input = agg.children.front().get();
  if (input->type() == Type::NESTED_LOOP_JOIN) return SelectLookup(thd, agg);

  // Already-hashed pipelines need no lookup substitution. Preserve any
  // required output order and only narrow the grouping key itself.
  if (agg.strategy != AggregateStrategy::HASH || !agg.join || agg.join->rollup_state != JOIN::RollupState::NONE ||
      agg.temptable_src || agg.key_set || agg.group_by.size() < 2)
    return;
  // MySQL can omit dependent columns from its grouping sort. That sort
  // then fails the exact grouping-list comparison during translation.
  const auto *sort = input->type() == Type::SORT ? static_cast<Sort *>(input) : nullptr;
  if (sort && (sort->children.size() != 1 || !Utils::CanDiscardGroupingOrder(agg, *sort))) return;
  const auto *source = sort ? sort->children.front().get() : input;
  if (!Utils::AnalyzePipelineCapabilities(thd, source)) return;
  auto keys = ReducedGroupKeys(agg, source);
  if (keys.empty()) return;
  Opt_trace_object trace(&thd->opt_trace);
  trace.add_alnum("decision", "rapid_group_dependency")
      .add("original_group_keys", static_cast<ulonglong>(agg.group_by.size()))
      .add("reduced_group_keys", static_cast<ulonglong>(keys.size()));
  agg.group_by = std::move(keys);
  if (sort) {
    Plan unsorted = std::move(input->children.front());
    agg.children.front() = std::move(unsorted);
    agg.requires_hash_grouping = true;
  }
}
}  // namespace Optimizer
}  // namespace ShannonBase
