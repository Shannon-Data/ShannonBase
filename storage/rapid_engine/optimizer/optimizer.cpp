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

   Copyright (c) 2023, 2026, Shannon Data AI and/or its affiliates.

   The fundmental code for imcs optimizer.
*/
#include "storage/rapid_engine/optimizer/optimizer.h"
#include "storage/rapid_engine/cost/planning_statistics.h"
#include "storage/rapid_engine/executor/iterators/nested_loop_iterator.h"
#include "storage/rapid_engine/optimizer/rules/cost_refinement.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

#include "include/my_dbug.h"        //DBUG_PRINT
#include "scope_guard.h"            // create_scope_guard
#include "sql-common/my_decimal.h"  // my_decimal2string
#include "sql/field.h"
#include "sql/filesort.h"
#include "sql/iterators/basic_row_iterators.h"
#include "sql/iterators/hash_join_iterator.h"  //HashJoinIterator
#include "sql/iterators/timing_iterator.h"
#include "sql_string.h"  // StringBuffer

#include "sql/join_optimizer/cost_model.h"
#include "sql/join_optimizer/materialize_path_parameters.h"
#include "sql/join_optimizer/walk_access_paths.h"
#include "sql/temp_table_param.h"  // Func_ptr_array for derived column mapping
// #include "sql/range_optimizer/range_optimizer.h"  //KEY_PART,QUICK_RANGE
#include "sql/opt_trace.h"
#include "sql/range_optimizer/tree.h"  //SEL_ARG
#include "sql/sql_class.h"
#include "sql/sql_lex.h"                    //Query_expression
#include "sql/sql_opt_exec_shared.h"        //Index_lookup
#include "sql/sql_optimizer.h"              //JOIN
#include "sql/table.h"                      //Table
#include "storage/innobase/include/univ.i"  //ut_a

#include "storage/rapid_engine/executor/executor.h"             // ParallelWorkers
#include "storage/rapid_engine/resource_management/res_mgmt.h"  // work_governor

#include "storage/rapid_engine/include/rapid_column_info.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/optimizer/rules/condition_pushdown.h"
#include "storage/rapid_engine/optimizer/rules/join_access_selection.h"
#include "storage/rapid_engine/optimizer/rules/join_reorder.h"
#include "storage/rapid_engine/optimizer/rules/prune.h"
#include "storage/rapid_engine/utils/utils.h"

#include "storage/rapid_engine/executor/iterators/aggregate_iterator.h"
#include "storage/rapid_engine/executor/iterators/materialize_iterator.h"
#include "storage/rapid_engine/executor/iterators/runtime_join_key_set.h"
#include "storage/rapid_engine/executor/iterators/sort_iterator.h"
#include "storage/rapid_engine/executor/iterators/stream_iterator.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/optimizer/path/access_path.h"
#include "storage/rapid_engine/optimizer/utils.h"
#include "storage/rapid_engine/populate/log_commons.h"

namespace ShannonBase {
namespace Optimizer {
using Imcs::make_predicate;
namespace {
bool HasGrouping(const JOIN *join) {
  return join != nullptr && (join->grouped || !join->group_fields.is_empty() ||
                             (join->query_block != nullptr && join->query_block->group_list.first != nullptr));
}

table_map GroupingTableMap(const JOIN *join) {
  if (join == nullptr) return 0;
  table_map tables{0};
  ORDER *group = join->group_list.order;
  if (group == nullptr && join->query_block != nullptr) group = join->query_block->group_list.first;
  if (group != nullptr) {
    for (; group != nullptr; group = group->next) {
      if (group->item != nullptr && *group->item != nullptr)
        tables |= (*group->item)->used_tables() & ~PSEUDO_TABLE_BITS;
    }
  } else {
    for (const Cached_item &cached : join->group_fields) {
      if (cached.get_item() != nullptr) tables |= cached.get_item()->used_tables() & ~PSEUDO_TABLE_BITS;
    }
  }
  return tables;
}

void SplitConjunctions(Item *condition, std::vector<Item *> *out) {
  if (condition == nullptr || out == nullptr) return;
  if (condition->type() == Item::COND_ITEM) {
    auto *cond = down_cast<Item_cond *>(condition);
    if (cond->functype() == Item_func::COND_AND_FUNC) {
      List_iterator<Item> it(*cond->argument_list());
      Item *child;
      while ((child = it++)) SplitConjunctions(child, out);
      return;
    }
  }
  out->push_back(condition);
}

template <typename... Types>
constexpr bool IsFieldTypeOneOf(enum_field_types type, Types... allowed) {
  return ((type == allowed) || ...);
}

bool IsHashAggregateGroupField(const Field *field) {
  return field != nullptr && ShannonBase::Executor::VectorizedAggregateIterator::IsHashGroupKeyFieldType(field->type());
}

// Sorting a dictionary-encoded group key wins only when the dictionary is
// large in absolute terms and most rows would open a new hash group.
constexpr double kDictionarySortMinDistinct{4096.0};
constexpr double kDictionarySortDistinctFraction{0.5};

bool PreferSortedAggregateForDictionary(const JOIN *join, const AccessPath *sorted_input) {
  // Keep explicit hash-path tests and forced spill on the hash aggregate.
  DBUG_EXECUTE_IF("rapid_hash_aggregate_row_input", { return false; });
  DBUG_EXECUTE_IF("rapid_hash_aggregate_tiny_budget", { return false; });
  DBUG_EXECUTE_IF("rapid_hash_aggregate_hash_path", { return false; });

  if (join == nullptr || sorted_input == nullptr || sorted_input->type != AccessPath::SORT ||
      sorted_input->sort().child == nullptr)
    return false;

  ORDER *group = join->group_list.order;
  if (group == nullptr && join->query_block != nullptr) group = join->query_block->group_list.first;
  if (group == nullptr || group->next != nullptr || group->item == nullptr || *group->item == nullptr) return false;

  Item *item = (*group->item)->real_item();
  if (item == nullptr || item->type() != Item::FIELD_ITEM) return false;

  Field *field = down_cast<Item_field *>(item)->field;
  if (field == nullptr || !ShannonBase::Utils::Util::is_string(field->type())) return false;

  auto *table = Utils::rpd_lookup_func()(field->table);
  if (table == nullptr || field->field_index() >= table->meta().fields.size()) return false;

  const auto &dictionary = table->meta().fields[field->field_index()].dictionary;
  const double rows = sorted_input->sort().child->num_output_rows();

  if (dictionary == nullptr || rows <= 0.0) return false;
  const double distinct = static_cast<double>(dictionary->size() > 0 ? dictionary->size() - 1 : 0);
  // Only favor sorting when the dictionary suggests that most rows would
  // create a new hash group. The estimate can be conservative for small
  // tables, in which case the existing hash path remains available.
  return distinct >= kDictionarySortMinDistinct && distinct >= rows * kDictionarySortDistinctFraction;
}

// WriteHashSpillRow framing: a record-type tag, then the key length and the
// packed-row blob length, then the key bytes and the row image itself.
constexpr size_t kSpillRecordTagBytes = sizeof(uint8_t);
constexpr size_t kSpillLengthFieldBytes = 2 * sizeof(uint64_t);
// Floor on the encoded group key: length prefix plus a one-byte NULL marker.
constexpr size_t kSpillKeyFloorBytes = sizeof(uint64_t) + 1;

bool QueryOrderMayDependOnGroupingSort(const JOIN *join);

// Compare an ordered full-index scan with hashing the same rows. Verify the
// grouping key is the leading index field: use_order may be false when MySQL
// offered the index only as a covering scan. In that case we must explicitly
// request index order before using streaming aggregation.
bool PreferOrderedAggregate(THD *thd, const JOIN *join, const AccessPath *input) {
  DBUG_EXECUTE_IF("rapid_hash_aggregate_row_input", { return false; });
  DBUG_EXECUTE_IF("rapid_hash_aggregate_tiny_budget", { return false; });
  DBUG_EXECUTE_IF("rapid_hash_aggregate_hash_path", { return false; });

  if (!join || !input || input->type != AccessPath::INDEX_SCAN) return false;

  const auto &scan = input->index_scan();
  TABLE *table = scan.table;
  const unsigned long need = HA_READ_ORDER | (scan.reverse ? HA_READ_PREV : HA_READ_NEXT);
  if (!table || !table->file || table->part_info || (table->file->index_flags(scan.idx, 0, true) & need) != need)
    return false;

  const double rows = input->num_output_rows();
  if (!std::isfinite(rows) || rows <= 0) return false;

  ORDER *group = join->group_list.order;
  if (!group && join->query_block) group = join->query_block->group_list.first;
  const KEY &key = table->key_info[scan.idx];
  std::vector<const Field *> fields;
  size_t key_bytes = 0;
  const auto collect = [&](Item *item) {
    if (!item || item->real_item()->type() != Item::FIELD_ITEM) return false;
    Field *field = down_cast<Item_field *>(item->real_item())->field;
    if (!field || field->table != table) return false;
    fields.push_back(field);
    key_bytes += field->pack_length();
    return true;
  };
  if (group) {
    for (; group; group = group->next) {
      if (!group->item || !collect(*group->item)) return false;
    }
  } else {
    for (const Cached_item &cached : join->group_fields) {
      if (!collect(cached.get_item())) return false;
    }
  }
  if (fields.empty()) return false;

  // A full non-null unique prefix makes every row a group, including when
  // GROUP BY also lists dependent columns. Otherwise the entire grouping
  // tuple must be a leading index prefix, in any permutation.
  const bool unique =
      (key.flags & HA_NOSAME) && !(key.flags & HA_NULL_PART_KEY) && fields.size() >= key.user_defined_key_parts;
  const size_t parts = unique ? key.user_defined_key_parts : fields.size();
  if (!parts || parts > key.user_defined_key_parts) return false;
  for (size_t i = 0; i < parts; ++i) {
    const auto &part = key.key_part[i];
    if ((part.key_part_flag & HA_PART_KEY_SEG) || std::find(fields.begin(), fields.end(), part.field) == fields.end())
      return false;
  }

  double groups = rows;
  if (!unique && fields.size() == 1) {
    ColumnEstimate stats;
    if (!PlanningStatistics::Column(thd, fields.front(), &stats)) return false;
    groups = std::min(rows, stats.non_null_distinct_values + (stats.null_fraction > 0 ? 1.0 : 0.0));
  } else if (!unique) {
    // Use joint prefix statistics. Multiplying independent column NDVs
    // overprices hash state for correlated keys.
    if (!key.has_records_per_key(parts - 1) || !(key.records_per_key(parts - 1) > 0)) return false;
    groups = std::min(rows, rows / key.records_per_key(parts - 1));
  }
  if (groups <= 0) return false;

  size_t aggregates{0};
  if (join->sum_funcs) {
    for (Item_sum **sum = join->sum_funcs; *sum; ++sum) ++aggregates;
  }

  double row_bytes = table->s->null_bytes;
  for (uint i = 0; i < table->s->fields; ++i) {
    if (!table->read_set || bitmap_is_set(table->read_set, i)) row_bytes += table->field[i]->pack_length();
  }

  const double group_bytes =
      row_bytes + key_bytes + Executor::VectorizedAggregateIterator::HashGroupFixedBytes(aggregates);
  // Price the initial hash arena using the same split as the executor.
  // Adaptive growth is not guaranteed at planning time.
  const size_t grant =
      Utils::hash_aggregate_memory_budget(thd, Executor::VectorizedAggregateIterator::kDefaultHashMemoryLimit);
  const double budget = Executor::VectorizedAggregateIterator::HashArenaBudget(grant);
  // Input aggregation work is common. Hash additionally allocates group state;
  // an ordered scan instead walks the ART. When hash state exceeds the grant,
  // price one write/read of rows not represented by resident groups. More
  // repartition passes can only make hashing dearer.
  // WriteHashSpillRow stores a tag, key/blob lengths, encoded key and row.
  const double spill_row_bytes =
      row_bytes + kSpillRecordTagBytes + kSpillLengthFieldBytes + std::max<size_t>(key_bytes, kSpillKeyFloorBytes);
  const auto work =
      RpdCostEstimator::AggregateOrderEstimator::estimate(rows, groups, spill_row_bytes, group_bytes, budget);
  // io_factor() prices compressed IMCS memory reads (0.125 by default), not
  // spill files. These records are uncompressed and written/read on disk.
  const double spill_byte_cost =
      RapidCostConstants::kSpillWriteReadPasses / RapidCostConstants::kIoBlockBytes * MySQLCostConstants::IO_BLOCK_READ;
  // An ordered scan of a secondary index follows secondary-key row ids and
  // gathers rows scattered across IMCUs; a primary/clustered scan can be
  // served as independent physical ranges. Charge the secondary walk its
  // measured row-gather premium so ordered aggregation over a secondary key
  // prefers the hash aggregate instead of streaming with scattered gathers,
  // while primary-key ordered grouping remains eligible.
  const bool clustered_scan = scan.idx >= 0 && static_cast<uint>(scan.idx) == table->s->primary_key;
  const double art_row_cost = RapidCostConstants::kVectorCpuPerRow * RapidCostConstants::kArtBatchFetchFactor *
                              (clustered_scan ? 1.0 : RapidCostConstants::kArtSecondaryOrderedFactor);
  // A hash aggregate must sort its output when the grouping order also
  // supplies ORDER BY. Price comparisons over groups, not input rows.
  const double sort_per_group = QueryOrderMayDependOnGroupingSort(join) && groups > 1
                                    ? std::log2(groups) * RapidCostConstants::kVectorCpuPerRow
                                    : 0.0;
  const double group_cost = RapidCostConstants::kHashBuildPerRow + sort_per_group;
  const bool ordered = work.prefer_ordered(group_cost, art_row_cost, spill_byte_cost);
  Opt_trace_object trace(&thd->opt_trace, "rapid_aggregate_order");
  trace.add("input_rows", rows)
      .add("group_columns", fields.size())
      .add("unique_prefix", unique)
      .add("groups", groups)
      .add("group_bytes", group_bytes)
      .add("hash_budget_bytes", budget)
      .add("spill_bytes", work.spill_bytes)
      .add("hash_extra_cost", work.groups * group_cost + work.spill_bytes * spill_byte_cost)
      .add("art_order_extra_cost", work.index_rows * art_row_cost)
      .add("choose_ordered_art_scan", ordered);
  return ordered;
}

bool IsHashAggregateValueField(const Field *field) {
  return field != nullptr && !field->is_flag_set(UNSIGNED_FLAG) &&
         IsFieldTypeOneOf(field->type(), MYSQL_TYPE_LONG, MYSQL_TYPE_LONGLONG, MYSQL_TYPE_FLOAT, MYSQL_TYPE_DOUBLE,
                          MYSQL_TYPE_NEWDECIMAL);
}

bool CanUseHashAggregate(const JOIN *join, THD *trace_thd, ORDER *grouping_order = nullptr) {
  auto fail = [&](const char *reason) {
    if (trace_thd != nullptr && trace_thd->opt_trace.is_started()) {
      Opt_trace_object trace(&trace_thd->opt_trace);
      trace.add_alnum("decision", "rapid_hash_aggregate_miss").add_alnum("reason", reason);
    }
    return false;
  };

  if (join == nullptr || !HasGrouping(join) || join->sum_funcs == nullptr ||
      join->rollup_state != JOIN::RollupState::NONE)
    return fail("not_grouped_or_rollup");

  // A mixed tuple uses the same comparison format for every component.
  // Check the fields too, since a truncated collation key can merge groups.
  bool expression_keys = false;
  for (ORDER *part = grouping_order; part; part = part->next) {
    if ((*part->item)->real_item()->type() != Item::FIELD_ITEM) expression_keys = true;
  }
  const auto valid_group_item = [expression_keys, trace_thd](Item *item) {
    if (!item) return false;
    item = item->real_item();
    if (expression_keys) return Executor::CanEncodeScalarKey(trace_thd, item, /*fixed_width=*/false);
    return item->type() == Item::FIELD_ITEM && IsHashAggregateGroupField(down_cast<Item_field *>(item)->field);
  };

  ORDER *group = join->group_list.order;
  if (group == nullptr && join->query_block != nullptr) group = join->query_block->group_list.first;

  if (group != nullptr) {
    for (; group != nullptr; group = group->next) {
      if (group->item == nullptr || !valid_group_item(*group->item)) return fail("group_item");
    }
  } else {
    // The legacy optimizer cleans group_list after creating its temporary
    // table path, but retains the resolved grouping expressions here.
    if (join->group_fields.is_empty()) return fail("no_group_keys");
    for (const Cached_item &cached : join->group_fields) {
      if (!valid_group_item(cached.get_item())) return fail("group_field_item");
    }
  }

  for (Item_sum **sum = join->sum_funcs; *sum != nullptr; ++sum) {
    Item_sum *agg = *sum;
    if (agg->has_with_distinct()) return fail("aggregate_distinct");

    switch (agg->sum_func()) {
      case Item_sum::COUNT_FUNC:
        if (agg->arg_count == 0) continue;  // COUNT(*)
        if (agg->get_arg(0) == nullptr) return fail("count_arg_null");

        if (agg->get_arg(0)->const_item()) {
          // COUNT(NULL) has different state semantics from COUNT(non-NULL
          // constant); keep it on the native/scalar path for now.
          if (agg->get_arg(0)->is_null()) return fail("count_const_null");
          continue;
        }
        if (agg->get_arg(0)->real_item()->type() != Item::FIELD_ITEM) {
          if (ShannonBase::Executor::VectorizableAggregateValueExpr(agg) == nullptr) return fail("count_expression");
          continue;
        }
        // COUNT(col) reads only the NULL flag, so any column type will do.
        continue;
      case Item_sum::SUM_FUNC:
      case Item_sum::MIN_FUNC:
      case Item_sum::MAX_FUNC:
      case Item_sum::AVG_FUNC:
        break;
      default:
        return fail("aggregate_kind");
    }

    if (agg->arg_count == 0 || agg->get_arg(0) == nullptr) return fail("aggregate_arg_missing");

    Item *argument = agg->get_arg(0)->real_item();
    if (argument->type() != Item::FIELD_ITEM) {
      // SUM/AVG over an arithmetic expression -- SUM(l_extendedprice * (1 -
      // l_discount)) and friends, i.e. most of TPC-H. The hash aggregate
      // evaluates the argument into a synthetic field per row; asking the
      // executor keeps that safety argument in one place, and it answers no for
      // MIN/MAX, which therefore still need a bare column here.
      if (ShannonBase::Executor::VectorizableAggregateValueExpr(agg) == nullptr) return fail("aggregate_expression");
      continue;
    }
    if (!IsHashAggregateValueField(down_cast<Item_field *>(argument)->field) &&
        !Executor::VectorizableStringExtremum(agg))
      return fail("aggregate_field_type");
  }
  return true;
}

// A sort directly below a grouped AggregateIterator is only needed to make
// equal keys adjacent. Hash aggregation does not need that full-row ordering;
// when it also satisfies ORDER BY, the final (much smaller) group set is sorted
// instead. Keep the test strict: the sort must contain exactly the group keys,
// with no DISTINCT or LIMIT semantics attached.
bool IsGroupingSort(const AccessPath *path, const JOIN *join) {
  if (path == nullptr || path->type != AccessPath::SORT || !HasGrouping(join)) return false;
  const auto &sort = path->sort();
  if (sort.child == nullptr || sort.order == nullptr || sort.remove_duplicates || sort.limit != HA_POS_ERROR)
    return false;

  ORDER *group_order = join->group_list.order;
  if (group_order == nullptr && join->query_block != nullptr) group_order = join->query_block->group_list.first;
  size_t sort_item_count{0};
  for (ORDER *order = sort.order; order != nullptr; order = order->next) {
    if (order->item == nullptr || *order->item == nullptr) return false;
    ++sort_item_count;
  }

  size_t group_item_count{0};
  const auto appears_in_sort = [&sort, &group_item_count](Item *group_item) {
    if (group_item == nullptr) return false;
    ++group_item_count;
    bool found{false};
    for (ORDER *order = sort.order; order != nullptr; order = order->next) {
      if (order->item != nullptr && *order->item != nullptr &&
          group_item->real_item()->eq((*order->item)->real_item(), /*binary_cmp=*/true)) {
        found = true;
        break;
      }
    }
    return found;
  };

  if (group_order != nullptr) {
    for (ORDER *group = group_order; group != nullptr; group = group->next) {
      if (group->item == nullptr || !appears_in_sort(*group->item)) return false;
    }
  } else {
    if (join->group_fields.is_empty()) return false;
    for (const Cached_item &cached : join->group_fields) {
      if (!appears_in_sort(cached.get_item())) return false;
    }
  }
  return group_item_count == sort_item_count;
}

// Hash aggregation does not consume group order. MySQL may place the grouping
// sort below joins (order-preserving nested loops) so a streaming aggregate can
// read sorted groups; once Rapid chooses a hash aggregate that sort is dead
// weight, and worse, a parallel pipeline cannot cross it. Drop only a sort
// whose keys are exactly the GROUP BY keys, and only when a separate top sort
// must exist for an unconsumed ORDER BY (or when there is no ORDER BY at all).
bool IsGroupingSortNode(const Sort *sort, const JOIN *join) {
  if (sort == nullptr || join == nullptr || sort->order == nullptr || sort->remove_duplicates ||
      sort->limit != HA_POS_ERROR)
    return false;
  ORDER *group_order = join->group_list.order;
  if (group_order == nullptr && join->query_block != nullptr) group_order = join->query_block->group_list.first;
  if (group_order == nullptr) return false;

  size_t group_count{0};
  for (ORDER *group = group_order; group != nullptr; group = group->next) {
    if (group->item == nullptr || *group->item == nullptr) return false;
    ++group_count;
    bool found{false};
    for (ORDER *order = sort->order; order != nullptr; order = order->next) {
      if (order->item == nullptr || *order->item == nullptr) continue;
      if ((*group->item)->real_item()->eq((*order->item)->real_item(), /*binary_cmp=*/true)) {
        found = true;
        break;
      }
    }
    if (!found) return false;
  }

  size_t sort_count{0};
  for (ORDER *order = sort->order; order != nullptr; order = order->next) {
    if (order->item == nullptr || *order->item == nullptr) return false;
    ++sort_count;
  }
  return group_count > 0 && group_count == sort_count;
}

bool QueryOrderMayDependOnGroupingSort(const JOIN *join) {
  ORDER *order = join != nullptr && join->query_block != nullptr ? join->query_block->order_list.first : nullptr;
  if (order == nullptr) return false;

  ORDER *group = join->group_list.order;
  if (group == nullptr && join->query_block != nullptr) group = join->query_block->group_list.first;
  if (group == nullptr) return true;

  for (; order != nullptr; order = order->next) {
    if (order->item == nullptr || *order->item == nullptr) return true;
    Item *item = (*order->item)->real_item();
    // An aggregate or computed ORDER BY expression is evaluated above the
    // aggregate, so a top sort always exists; the grouping sort cannot supply it.
    if (item->type() != Item::FIELD_ITEM) return false;
    Field *field = down_cast<Item_field *>(item)->field;
    bool found{false};
    for (ORDER *g = group; g != nullptr; g = g->next) {
      if (g->item == nullptr || *g->item == nullptr) continue;
      Item *group_item = (*g->item)->real_item();
      if (group_item->type() == Item::FIELD_ITEM && down_cast<Item_field *>(group_item)->field == field) {
        found = true;
        break;
      }
    }
    if (!found) return false;
  }
  return true;
}

std::unique_ptr<PlanNode> DropRedundantGroupingSorts(std::unique_ptr<PlanNode> node, const JOIN *join) {
  if (!node) return node;
  for (auto &child : node->children) child = DropRedundantGroupingSorts(std::move(child), join);
  if (node->type() == PlanNode::Type::SORT && node->children.size() == 1 && node->children[0] != nullptr &&
      IsGroupingSortNode(static_cast<const Sort *>(node.get()), join)) {
    return std::move(node->children[0]);
  }
  return node;
}

// Like IsGroupingSort(), but additionally accepts a sort key that is
// equivalent to a GROUP BY key through one of the join's equijoin conditions.
// This matters when the NLJ outer side is sorted on the join key of the other
// table (e.g. t2.grp) while GROUP BY references t1.grp and t1.grp = t2.grp:
// the join output is then ordered by the group key as well.
// The core may have selected scan + grouping sort before Rapid prices hash
// state. Offer a legal ordered index here too; otherwise merely stripping the
// sort makes hash aggregation mandatory regardless of group cardinality.
AccessPath *ChooseOrderedAggregateInput(THD *thd, const JOIN *join, AccessPath *input, bool grouping_sort) {
  if (!input) return nullptr;
  if (!grouping_sort && input->type == AccessPath::INDEX_SCAN)
    return PreferOrderedAggregate(thd, join, input) ? input : nullptr;
  ORDER *order = grouping_sort ? input->sort().order : nullptr;
  if (grouping_sort && (!order || order->next)) return nullptr;
  AccessPath *scan = grouping_sort ? input->sort().child : input;
  TABLE *table{nullptr};
  if (scan->type == AccessPath::TABLE_SCAN) table = scan->table_scan().table;
  if (scan->type == AccessPath::INDEX_SCAN) table = scan->index_scan().table;
  if (!table || table->part_info) return nullptr;
  for (uint key = 0; key < table->s->keys; ++key) {
    if (!table->keys_in_use_for_query.is_set(key) || !table->keys_in_use_for_group_by.is_set(key)) continue;
    const KEY &key_info = table->key_info[key];
    if (key_info.actual_key_parts == 0) continue;
    const bool descending_key = (key_info.key_part[0].key_part_flag & HA_REVERSE_SORT) != 0;
    const bool reverse = (order != nullptr && order->direction == ORDER_DESC) != descending_key;
    auto *candidate = NewIndexScanAccessPath(thd, table, key, true, reverse, scan->count_examined_rows);
    candidate->set_num_output_rows(scan->num_output_rows());
    candidate->num_output_rows_before_filter = scan->num_output_rows_before_filter;
    candidate->parameter_tables = scan->parameter_tables;
    candidate->set_cost(scan->cost() + std::max(0.0, scan->num_output_rows()) * RapidCostConstants::kVectorCpuPerRow *
                                           RapidCostConstants::kArtBatchFetchFactor);
    candidate->set_cost_before_filter(candidate->cost());
    candidate->set_init_cost(0.0);
    candidate->set_init_once_cost(0.0);
    if (PreferOrderedAggregate(thd, join, candidate)) return candidate;
  }
  return nullptr;
}

bool IsGroupingSortOfJoin(const AccessPath *path, const JOIN *join, const JoinPredicate *join_predicate) {
  if (path == nullptr || path->type != AccessPath::SORT || !HasGrouping(join)) return false;
  const auto &sort = path->sort();
  if (sort.child == nullptr || sort.order == nullptr || sort.remove_duplicates || sort.limit != HA_POS_ERROR)
    return false;

  const auto items_equivalent = [join_predicate](const Item *a, const Item *b) {
    if (a == nullptr || b == nullptr) return false;
    const Item *ra = a->real_item();
    const Item *rb = b->real_item();
    if (ra->eq(rb, /*binary_cmp=*/true)) return true;
    if (join_predicate == nullptr || join_predicate->expr == nullptr) return false;
    for (Item_eq_base *cond : join_predicate->expr->equijoin_conditions) {
      if (cond == nullptr) continue;
      const Item *left = cond->get_arg(0)->real_item();
      const Item *right = cond->get_arg(1)->real_item();
      if ((ra->eq(left, /*binary_cmp=*/true) && rb->eq(right, /*binary_cmp=*/true)) ||
          (ra->eq(right, /*binary_cmp=*/true) && rb->eq(left, /*binary_cmp=*/true))) {
        return true;
      }
    }
    return false;
  };

  size_t sort_item_count{0};
  for (ORDER *order = sort.order; order != nullptr; order = order->next) {
    if (order->item == nullptr || *order->item == nullptr) return false;
    ++sort_item_count;
  }

  size_t group_item_count{0};
  ORDER *group_order = join->group_list.order;
  if (group_order == nullptr && join->query_block != nullptr) group_order = join->query_block->group_list.first;
  if (group_order != nullptr) {
    for (ORDER *group = group_order; group != nullptr; group = group->next) {
      if (group->item == nullptr) return false;
      ++group_item_count;
      bool found{false};
      for (ORDER *order = sort.order; order != nullptr && !found; order = order->next) {
        if (order->item != nullptr && *order->item != nullptr && items_equivalent(*group->item, *order->item)) {
          found = true;
        }
      }
      if (!found) return false;
    }
  } else {
    if (join->group_fields.is_empty()) return false;
    for (const Cached_item &cached : join->group_fields) {
      Item *item = cached.get_item();
      if (item == nullptr) return false;
      ++group_item_count;
      bool found{false};
      for (ORDER *order = sort.order; order != nullptr && !found; order = order->next) {
        if (order->item != nullptr && *order->item != nullptr && items_equivalent(item, *order->item)) {
          found = true;
        }
      }
      if (!found) return false;
    }
  }
  return group_item_count == sort_item_count;
}

bool IsGroupOrderedIndexScan(const AccessPath *path, const JOIN *join) {
  if (path == nullptr || path->type != AccessPath::INDEX_SCAN || !HasGrouping(join)) return false;
  const auto &index_scan = path->index_scan();
  // Without use_order the storage engine is free to return rows in any order. A reverse scan is
  // fine: a streaming aggregate only needs equal keys to be adjacent, not ascending.
  if (!index_scan.use_order) return false;
  const TABLE *table = index_scan.table;
  if (table == nullptr || table->s == nullptr || index_scan.idx < 0 ||
      static_cast<uint>(index_scan.idx) >= table->s->keys)
    return false;
  const KEY &key = table->key_info[index_scan.idx];

  std::vector<const Field *> group_fields;
  const auto collect = [&group_fields, table](Item *item) {
    if (item == nullptr) return false;
    Item *resolved = item->real_item();
    if (resolved->type() != Item::FIELD_ITEM) return false;
    const Field *field = down_cast<Item_field *>(resolved)->field;
    // A group key on the inner table is not ordered by the outer scan.
    if (field == nullptr || field->table != table) return false;
    group_fields.push_back(field);
    return true;
  };

  ORDER *group_order = join->group_list.order;
  if (group_order == nullptr && join->query_block != nullptr) group_order = join->query_block->group_list.first;
  if (group_order != nullptr) {
    for (ORDER *group = group_order; group != nullptr; group = group->next) {
      if (group->item == nullptr || !collect(*group->item)) return false;
    }
  } else {
    if (join->group_fields.is_empty()) return false;
    for (const Cached_item &cached : join->group_fields) {
      if (!collect(cached.get_item())) return false;
    }
  }
  if (group_fields.empty() || group_fields.size() > key.user_defined_key_parts) return false;

  // The group keys must be exactly the index's leading key parts, as a set. Requiring every leading
  // part to be a group key is what makes equal keys adjacent: a leading part that is not grouped on
  // would interleave rows from different groups.
  for (size_t i = 0; i < group_fields.size(); ++i) {
    const Field *part_field = key.key_part[i].field;
    if (std::find(group_fields.begin(), group_fields.end(), part_field) == group_fields.end()) return false;
  }
  return true;
}

// Moved to Utils::has_parameterization() so that can_convert_to_hash_join() -- which decides what
// ModifyNestedLoopJoinCost() charges -- and this translator agree on which joins become hash joins.
bool AccessPathHasParameterization(const AccessPath *root) { return Utils::has_parameterization(root); }

bool NoSpillBuildWouldNotFit(const THD *thd, AccessPath *build_side, AccessPath *probe_side) {
  const size_t budget = Utils::hash_join_memory_budget(thd);
  if (budget == 0 || build_side == nullptr) return false;

  const double row_width = Utils::projected_input_layout(build_side).row_width;
  if (row_width <= 1.0) return false;

  const double build_rows = std::max(0.0, build_side->num_output_rows());
  if (build_rows * row_width <= static_cast<double>(budget)) return false;

  // Overflow alone is fine. Only bail out when the forced orientation is also
  // far larger than the probe side, so the spill is caused by the orientation.
  const double probe_rows = (probe_side != nullptr) ? std::max(1.0, probe_side->num_output_rows()) : 1.0;
  constexpr double kAbsurdBuildToProbeRatio{8.0};
  return build_rows > probe_rows * kAbsurdBuildToProbeRatio;
}

bool BuildExceedsMemoryBudget(const THD *thd, const AccessPath *build_side) {
  const size_t budget = Utils::hash_join_memory_budget(thd);
  if (budget == 0 || build_side == nullptr) return false;

  const double row_width = Utils::projected_input_layout(build_side).row_width;
  if (row_width <= 1.0) return false;

  const double build_rows = std::max(0.0, build_side->num_output_rows());
  return build_rows * row_width > static_cast<double>(budget);
}

// Compare projected build footprints; keep a 2x margin so small sampling
// differences do not flip join orientation.
bool OuterIsCheaperBuild(THD *thd, const AccessPath *outer, const AccessPath *inner) {
  if (outer == nullptr || inner == nullptr) return false;
  if (outer->type == AccessPath::STREAM || inner->type == AccessPath::STREAM) return false;
  if (outer->parameter_tables != 0 || inner->parameter_tables != 0) return false;

  // A composite unique-key correction also applies to retained build rows.
  // Carry it through subsequent one-to-one lookups on either side.
  const double outer_rows = SelectivityEstimator::estimate_output_rows(thd, outer);
  const double inner_rows = SelectivityEstimator::estimate_output_rows(thd, inner);
  if (!(outer_rows > 0.0) || !(inner_rows > 0.0)) return false;

  const double outer_width = Utils::projected_input_layout(outer).row_width;
  const double inner_width = Utils::projected_input_layout(inner).row_width;
  if (!(outer_width > 0.0) || !(inner_width > 0.0)) return false;
  return outer_rows * outer_width * 2.0 <= inner_rows * inner_width;
}

// Decomposes a field=field equality into its two Fields. Returns false for anything else.
bool EquijoinFields(Item *item, Field **left, Field **right) {
  if (item == nullptr || !Utils::is_simple_equijoin(item)) return false;
  auto *func = down_cast<Item_func *>(item);
  Item *a = func->arguments()[0]->real_item();
  Item *b = func->arguments()[1]->real_item();
  if (a->type() != Item::FIELD_ITEM || b->type() != Item::FIELD_ITEM) return false;
  *left = down_cast<Item_field *>(a)->field;
  *right = down_cast<Item_field *>(b)->field;
  return *left != nullptr && *right != nullptr;
}

// True if `condition` compares the same two fields as one of `join_conditions` -- the equalities
// that become the hash key -- in either operand order. Such a conjunct is enforced by the join
// itself and may be dropped; anything else must still be applied somewhere.
bool IsRepresentedByHashKey(Item *condition, const std::vector<Item *> &join_conditions) {
  Field *cond_left, *cond_right;
  if (!EquijoinFields(condition, &cond_left, &cond_right)) return false;
  for (Item *key : join_conditions) {
    Field *key_left, *key_right;
    if (!EquijoinFields(key, &key_left, &key_right)) continue;
    if ((cond_left == key_left && cond_right == key_right) || (cond_left == key_right && cond_right == key_left))
      return true;
  }
  return false;
}

// Check whether the top-level sort provides the grouping order.
// GROUP BY only requires equal keys to be adjacent, so either ASC or DESC
// is valid. The sort must also preserve the full row set for the aggregate. Sort and GROUP BY must contain exactly the
// same keys.
static bool DeliversGroupOrder(const PlanNode *node, ORDER *group_order) {
  if (node == nullptr || group_order == nullptr || node->type() != PlanNode::Type::SORT) return false;
  const auto *sort = static_cast<const Sort *>(node);
  // A truncating or de-duplicating sort does not deliver the group's full row
  // set, so the aggregate below it cannot rely on the ordering alone.
  if (sort->order == nullptr || sort->remove_duplicates || sort->limit != HA_POS_ERROR) return false;

  size_t sort_keys{0};
  for (ORDER *o = sort->order; o != nullptr; o = o->next) {
    if (o->item == nullptr || *o->item == nullptr) return false;
    ++sort_keys;
  }

  size_t group_keys{0};
  for (ORDER *g = group_order; g != nullptr; g = g->next) {
    if (g->item == nullptr || *g->item == nullptr) return false;
    ++group_keys;
    bool found{false};
    for (ORDER *o = sort->order; o != nullptr; o = o->next) {
      if ((*g->item)->real_item()->eq((*o->item)->real_item(), /*binary_cmp=*/true)) {
        found = true;
        break;
      }
    }
    if (!found) return false;
  }
  // A sort key that is not a group key would interleave rows of different
  // groups, so the two key sets have to match exactly, not merely overlap.
  return group_keys > 0 && group_keys == sort_keys;
}

// Inner nested loops emit matches in outer order. A grouping sort can
// therefore survive several lookups before a final lookup is widened.
// Check the translated plan so a swapped hash build breaks the proof.
bool HasSortedLoopProbe(const PlanNode *node, const JOIN *join) {
  if (!node || node->type() != PlanNode::Type::NESTED_LOOP_JOIN) return false;
  while (node->type() == PlanNode::Type::NESTED_LOOP_JOIN) {
    const auto *path = node->original_path;
    if (!path || path->type != AccessPath::NESTED_LOOP_JOIN || path->nested_loop_join().join_type != JoinType::INNER ||
        node->children.empty() || !node->children.front())
      return false;
    node = node->children.front().get();
  }
  return node->type() == PlanNode::Type::SORT && IsGroupingSortNode(static_cast<const Sort *>(node), join);
}

bool HasUnorderedHashOutput(const PlanNode *node) {
  if (node == nullptr) return false;
  if (node->type() == PlanNode::Type::HASH_JOIN) {
    return !static_cast<const HashJoin *>(node)->preserves_probe_order;
  }
  // Sort/TopN/Limit and projection-like wrappers may sit between the aggregate
  // and join in the logical plan.  They do not make the join->aggregate field
  // bindings safe, so inspect the complete subtree rather than only Filter.
  for (const auto &child : node->children) {
    if (HasUnorderedHashOutput(child.get())) return true;
  }
  return false;
}

// Keep temporary-table bindings and filtered index selection in the respective
// translators. Both use the same rules once the input plan has been built.
std::pair<bool, bool> ChooseAggregateStrategy(THD *thd, const JOIN *join, Plan &input, bool can_hash,
                                              bool grouping_sort, bool ordered_scan, bool sorted_dictionary = false) {
  const bool sorted_join = input && input->type() == PlanNode::Type::HASH_JOIN && !HasUnorderedHashOutput(input.get());
  const bool hash = can_hash && !sorted_join && !sorted_dictionary && !ordered_scan;
  if (hash && input && !QueryOrderMayDependOnGroupingSort(join))
    input = DropRedundantGroupingSorts(std::move(input), join);

  if (thd->opt_trace.is_started()) {
    Opt_trace_object trace(&thd->opt_trace);
    trace.add_alnum("decision", "rapid_agg_plan")
        .add_alnum("strategy", hash ? "hash" : "streaming")
        .add("can_hash", can_hash)
        .add("grouping_sort", grouping_sort)
        .add("sorted_hash_join", sorted_join)
        .add("prefer_sorted_dictionary", sorted_dictionary)
        .add("prefer_ordered_scan", ordered_scan);
  }
  return {hash, sorted_join};
}

// AccessPath::num_output_rows() uses kUnknownRowCount (-1.0) as a sentinel for "not yet
// estimated". PlanNode::estimated_rows is unsigned (ha_rows); a naive static_cast<ha_rows> of
// that negative sentinel wraps to a value near UINT64_MAX instead of clamping to 0.
inline ha_rows SafeRowEstimate(double rows) { return rows > 0.0 ? static_cast<ha_rows>(rows) : 0; }

LocalAgg *FindPlanLocalAgg(PlanNode *node) {
  if (node == nullptr) return nullptr;
  if (node->type() == PlanNode::Type::LOCAL_AGGREGATE) return static_cast<LocalAgg *>(node);
  // Filtering before LIMIT, top-N or a window can change which rows survive.
  // Only cross unary operators that preserve the selected groups.
  if (node->children.size() != 1) return nullptr;
  if (node->type() == PlanNode::Type::FILTER || node->type() == PlanNode::Type::STREAM)
    return FindPlanLocalAgg(node->children[0].get());
  if (node->type() == PlanNode::Type::SORT && static_cast<Sort *>(node)->limit == HA_POS_ERROR)
    return FindPlanLocalAgg(node->children[0].get());
  return nullptr;
}

Field *FindDerivedGroupField(const MaterializeDerived *derived, const LocalAgg *aggregate, Field *derived_field) {
  if (derived == nullptr || aggregate == nullptr || derived_field == nullptr) return nullptr;
  const AccessPath *original = derived->original_path;
  if (original == nullptr || original->type != AccessPath::MATERIALIZE) return nullptr;
  const MaterializePathParameters *param = original->materialize().param;
  if (param == nullptr || param->limit_rows != HA_POS_ERROR || param->reject_multiple_rows ||
      param->m_operands.size() != 1)
    return nullptr;

  for (const MaterializePathParameters::Operand &operand : param->m_operands) {
    Temp_table_param *ttp = operand.temp_table_param;
    if (ttp == nullptr || ttp->items_to_copy == nullptr) continue;
    for (const Func_ptr &func : *ttp->items_to_copy) {
      Field *result = func.result_field();
      if (result == nullptr) continue;
      if (result != derived_field &&
          (result->table != derived_field->table || result->field_index() != derived_field->field_index()))
        continue;
      Item *source = func.func() ? func.func()->real_item() : nullptr;
      if (source == nullptr) continue;
      for (Item *group_item : aggregate->group_by) {
        Item *group = group_item ? group_item->real_item() : nullptr;
        if (group == nullptr) continue;
        if (source == group || source->eq(group, /*binary_cmp=*/false)) {
          if (group->type() == Item::FIELD_ITEM) return down_cast<Item_field *>(group)->field;
        }
        if (source->type() == Item::FIELD_ITEM && group->type() == Item::FIELD_ITEM &&
            down_cast<Item_field *>(source)->field == down_cast<Item_field *>(group)->field) {
          return down_cast<Item_field *>(group)->field;
        }
      }
    }
  }
  return nullptr;
}

// True when the sort emits exactly the aggregate's group keys.
static bool SortCoversGroupBy(const Sort *sort, const LocalAgg *aggregate) {
  if (sort == nullptr || sort->order == nullptr || aggregate == nullptr || aggregate->group_by.empty()) return false;
  size_t order_count{0};
  for (ORDER *o = sort->order; o != nullptr; o = o->next) {
    if (++order_count > aggregate->group_by.size()) return false;
    Item *item = (o->item != nullptr && o->item[0] != nullptr) ? o->item[0]->real_item() : nullptr;
    if (item == nullptr || item->type() != Item::FIELD_ITEM) return false;
    auto *field = down_cast<Item_field *>(item)->field;
    bool found{false};
    for (Item *group : aggregate->group_by) {
      Item *group_item = group ? group->real_item() : nullptr;
      if (group_item != nullptr && group_item->type() == Item::FIELD_ITEM &&
          down_cast<Item_field *>(group_item)->field == field) {
        found = true;
        break;
      }
    }
    if (!found) return false;
  }
  return order_count == aggregate->group_by.size();
}

// Push a build-side join key set into a probe-side materialized aggregate.
bool AttachJoinKeySetPushdown(THD *thd, HashJoin *join) {
  if (thd == nullptr || join == nullptr || join->children.size() < 2 || join->children[0] == nullptr ||
      join->children[1] == nullptr)
    return false;
  auto miss = [&](const char *reason, const char *detail = "") -> bool {
    if (thd->opt_trace.is_started()) {
      Opt_trace_object trace(&thd->opt_trace);
      trace.add_alnum("decision", "rapid_join_key_set_miss").add_alnum("reason", reason);
      if (detail != nullptr && detail[0] != '\0') trace.add_utf8("detail", detail);
    }
    return false;
  };
  if (join->children[0]->type() != PlanNode::Type::MATERIALIZE_DERIVED)
    return miss("probe_not_derived", join->children[0]->type() == PlanNode::Type::HASH_JOIN ? "hash_join" : "other");

  auto *derived = static_cast<MaterializeDerived *>(join->children[0].get());
  if (derived->inner_plans.empty() || derived->inner_plans[0] == nullptr) return miss("derived_empty");

  LocalAgg *aggregate = FindPlanLocalAgg(derived->inner_plans[0].get());
  if (aggregate == nullptr)
    return miss("no_local_agg", derived->inner_plans[0]->type() == PlanNode::Type::SCAN ? "scan_root" : "other_root");

  if (aggregate->olap == ROLLUP_TYPE) return miss("rollup");

  const AccessPath *original = join->original_path;
  if (original == nullptr || original->type != AccessPath::HASH_JOIN) return miss("no_hash_join_path");

  const RelationalExpression *expr =
      original->hash_join().join_predicate ? original->hash_join().join_predicate->expr : nullptr;
  if (expr == nullptr ||
      (expr->type != RelationalExpression::INNER_JOIN && expr->type != RelationalExpression::STRAIGHT_INNER_JOIN))
    return miss("join_type_not_inner");

  TABLE *tmp_table = derived->tmp_table;
  if (tmp_table == nullptr && original->hash_join().outer != nullptr &&
      original->hash_join().outer->type == AccessPath::MATERIALIZE &&
      original->hash_join().outer->materialize().param != nullptr) {
    tmp_table = original->hash_join().outer->materialize().param->table;
  }
  if (tmp_table == nullptr) return miss("no_tmp_table");

  Field *best_group{nullptr}, *best_capture{nullptr};
  double best_fraction{1.0};
  const char *unmapped_detail{nullptr};
  for (Item_eq_base *condition : expr->equijoin_conditions) {
    Field *left_field, *right_field;
    if (!EquijoinFields(condition, &left_field, &right_field)) continue;

    Field *derived_field{nullptr};
    Field *capture_field{nullptr};
    if (left_field->table == tmp_table && right_field->table != tmp_table) {
      derived_field = left_field;
      capture_field = right_field;
    } else if (right_field->table == tmp_table && left_field->table != tmp_table) {
      derived_field = right_field;
      capture_field = left_field;
    }
    if (derived_field == nullptr || capture_field == nullptr) continue;

    Field *group_field = FindDerivedGroupField(derived, aggregate, derived_field);
    if (group_field == nullptr) {
      if (unmapped_detail == nullptr) unmapped_detail = derived_field->field_name;
      continue;
    }

    // Both readers interpret raw 4/8-byte values as signed integers. In
    // particular, dictionary codes from different columns are not comparable.
    const auto supported = [](const Field *field) {
      return !field->is_unsigned() && (field->type() == MYSQL_TYPE_LONG || field->type() == MYSQL_TYPE_LONGLONG);
    };
    if (!supported(group_field) || !supported(derived_field) || !supported(capture_field)) continue;

    // The captured set cannot contain more distinct keys than build rows
    // or the build column's domain. Estimate coverage of the probe domain
    // under uniformity. Keep the original choice for ties or missing stats.
    double fraction = 1.0;
    ColumnEstimate probe, build;
    const double rows = join->children[1]->estimated_rows;
    if (rows > 0 && PlanningStatistics::Column(thd, group_field, &probe) && probe.non_null_distinct_values > 0) {
      const double keys = PlanningStatistics::Column(thd, capture_field, &build)
                              ? std::min(rows, build.non_null_distinct_values)
                              : rows;
      fraction = std::min(1.0, keys / probe.non_null_distinct_values);
    }
    if (!best_group || fraction < best_fraction) {
      best_group = group_field;
      best_capture = capture_field;
      best_fraction = fraction;
    }
  }
  if (!best_group) {
    if (unmapped_detail != nullptr) return miss("group_field_unmapped", unmapped_detail);
    return miss("no_equijoin_key");
  }

  auto *context = down_cast<Rapid_execution_context *>(thd->lex->secondary_engine_execution_context());
  if (context == nullptr) return miss("no_rapid_context");
  if (aggregate->strategy != AggregateStrategy::HASH) {
    if (aggregate->strategy == AggregateStrategy::STREAMING && aggregate->children.size() == 1 &&
        aggregate->children[0] != nullptr && aggregate->children[0]->type() == PlanNode::Type::SORT) {
      auto *grouping_sort = static_cast<Sort *>(aggregate->children[0].get());
      if (grouping_sort->remove_duplicates || grouping_sort->limit != HA_POS_ERROR || grouping_sort->order == nullptr ||
          grouping_sort->children.empty() || !grouping_sort->children[0] ||
          !SortCoversGroupBy(grouping_sort, aggregate)) {
        return miss("aggregate_not_hash");
      }
      aggregate->hash_output_order = grouping_sort->order;
      aggregate->children[0] = std::move(grouping_sort->children[0]);
      aggregate->strategy = AggregateStrategy::HASH;
      if (thd->opt_trace.is_started()) {
        Opt_trace_object trace(&thd->opt_trace);
        trace.add_alnum("decision", "rapid_join_key_set_force_hash");
      }
    } else {
      return miss("aggregate_not_hash");
    }
  }

  auto key_set_holder = std::make_shared<Executor::RuntimeJoinKeySet>();
  auto *key_set = key_set_holder.get();
  context->RegisterRuntimeJoinKeySet(std::move(key_set_holder));

  aggregate->key_set = key_set;
  aggregate->key_set_group_field = best_group;
  join->key_set = key_set;
  join->key_set_capture_field = best_capture;

  if (thd->opt_trace.is_started()) {
    Opt_trace_object trace(&thd->opt_trace);
    trace.add_alnum("decision", "rapid_join_key_set_pushdown")
        .add_alnum("group_field", best_group->field_name)
        .add_alnum("capture_field", best_capture->field_name)
        .add("estimated_coverage", best_fraction);
  }
  return true;
}

JoinType ToJoinType(RelationalExpression::Type type) {
  switch (type) {
    case RelationalExpression::INNER_JOIN:
    case RelationalExpression::STRAIGHT_INNER_JOIN:
    case RelationalExpression::MULTI_INNER_JOIN:
      return JoinType::INNER;
    case RelationalExpression::LEFT_JOIN:
      return JoinType::OUTER;
    case RelationalExpression::SEMIJOIN:
      return JoinType::SEMI;
    case RelationalExpression::ANTIJOIN:
      return JoinType::ANTI;
    case RelationalExpression::FULL_OUTER_JOIN:
      return JoinType::FULL_OUTER;
    default:
      return JoinType::INNER;
  }
}

// MySQL leaves HAVING-on-aggregate filters at selectivity 1. Detect such a
// filter so callers do not base a lookup-widening decision on that estimate.
bool PathHasUnestimatedAggregateFilter(const AccessPath *path) {
  if (path == nullptr) return false;
  bool found{false};
  WalkAccessPaths(path, static_cast<const JOIN *>(nullptr), WalkAccessPathPolicy::ENTIRE_TREE,
                  [&found](const AccessPath *candidate, const JOIN *) {
                    if (found || candidate == nullptr) return found;
                    if (candidate->type != AccessPath::FILTER || candidate->filter().condition == nullptr) return false;
                    if (candidate->num_output_rows() < candidate->filter().child->num_output_rows()) return false;
                    WalkItem(candidate->filter().condition, enum_walk::PREFIX, [&found](Item *item) {
                      if (item != nullptr && item->type() == Item::SUM_FUNC_ITEM) found = true;
                      return found;
                    });
                    return found;
                  });
  return found;
}

}  // namespace

Timer::Timer() { m_begin = std::chrono::steady_clock::now(); }

bool Utils::CanDiscardGroupingOrder(const LocalAgg &aggregate, const Sort &sort, bool *restore_order) {
  if (restore_order) *restore_order = false;
  // MySQL sets sort.unwrap_rollup for ordinary interesting orders too.
  // Only the query's rollup state tells us whether it needs rollup rows.
  if (!aggregate.join || !aggregate.join->query_block || aggregate.join->rollup_state != JOIN::RollupState::NONE ||
      (aggregate.strategy != AggregateStrategy::HASH && !aggregate.can_hash_sorted_loop) ||
      aggregate.group_by.empty() || aggregate.temptable_src || aggregate.key_set || aggregate.hash_output_order ||
      sort.limit != HA_POS_ERROR || sort.remove_duplicates || sort.force_sort_rowids || !sort.order)
    return false;

  // A consumed order can move above the lookup only if the hash aggregate
  // can reproduce the complete tuple, including its original directions.
  if (QueryOrderMayDependOnGroupingSort(aggregate.join)) {
    if (!restore_order || aggregate.strategy != AggregateStrategy::HASH || !SortCoversGroupBy(&sort, &aggregate) ||
        !IsGroupingSortNode(&sort, aggregate.join))
      return false;
    *restore_order = true;
    return true;
  }

  for (auto *key = sort.order; key; key = key->next) {
    if (!key->item || !*key->item || (*key->item)->real_item()->type() != Item::FIELD_ITEM) return false;
  }
  return true;
}

std::chrono::nanoseconds Timer::lap() {
  const auto now = std::chrono::steady_clock::now();
  const auto lap_duration = std::chrono::nanoseconds{now - m_begin};
  m_begin = now;
  return lap_duration;
}

std::string Timer::lap_formatted() {
  // Previously returned the empty string from an untouched stringstream, which
  // made every rule-timing DBUG_PRINT log nothing.
  const auto elapsed = lap();
  auto stream = std::stringstream{};
  stream << std::fixed << std::setprecision(3) << (static_cast<double>(elapsed.count()) / 1e6) << " ms";
  return stream.str();
}

void Optimizer::AddDefaultRules() {
  // becareful the order of rules. The rules be applied in the order of added.
  // Make predicates available
  m_optimize_rules.emplace_back(std::make_unique<PredicatePushDown>());
  // Use predicates for IMCU pruning
  m_optimize_rules.emplace_back(std::make_unique<StorageIndexPrune>());
  // After predicates clarify needed columns
  m_optimize_rules.emplace_back(std::make_unique<ProjectionPruning>());
  // Push a plain LIMIT/OFFSET into a scan only after predicate pushdown has
  // removed every Filter that the scan can evaluate itself. Sorts, joins and
  // aggregates remain barriers in the conservative implementation.
  m_optimize_rules.emplace_back(std::make_unique<TopNPushDown>());
  // Relocates a LocalAgg below its HashJoin child only where HashJoin::join_type and
  // HashJoin::child_multiplicity prove it changes nothing (see AggregationPushDown::apply).
  m_optimize_rules.emplace_back(std::make_unique<AggregationPushDown>());
  m_optimize_rules.emplace_back(std::make_unique<JoinReOrder>());
  m_optimize_rules.emplace_back(std::make_unique<JoinAccessSelection>());
  // Re-estimate the final Rapid plan after all structural rewrites.
  m_optimize_rules.emplace_back(std::make_unique<CostRefinement>());
  m_registered.store(true, std::memory_order_relaxed);
}

namespace Parallel {
/** Plan-time view of whether a pipeline can run on native parallel workers.
    Only static facts are used: the runtime additionally requires a batch
    iterator and an idle worker budget, so this is an upper bound, not a
    promise. */
struct ParallelizableContext {
  bool parallel{false};
  const char *reason{"unsupported_node"};
};

ParallelizableContext ClassifyParallelInput(const PlanNode *node);

bool HasIndexLookupInput(const PlanNode *node) {
  if (node == nullptr) return false;
  if (node->type() == PlanNode::Type::REF_LOOKUP) return true;
  for (const auto &child : node->children)
    if (HasIndexLookupInput(child.get())) return true;
  return false;
}

// Inner nested loops can replay a materialized inner block; a lookup inner
// also runs parallel for OUTER/SEMI/ANTI, where workers probe their own ART
// cursors and emit column-level NULL complements instead of shared records.
bool NestedLoopParallelCapable(const PlanNode *node) {
  const AccessPath *path = node->original_path;
  if (path == nullptr || path->type != AccessPath::NESTED_LOOP_JOIN) return false;
  const JoinType type = path->nested_loop_join().join_type;
  if (type == JoinType::INNER) return true;
  if (type != JoinType::OUTER && type != JoinType::SEMI && type != JoinType::ANTI) return false;
  return node->children.size() >= 2 && HasIndexLookupInput(node->children[1].get());
}

/** Why a subtree cannot feed a batch pipeline; nullptr when it can.
    Only structural blockers are reported: an unsupported nested loop, a MySQL
    native island, an ordered deduplication or a union. Index lookups are
    handled by the lookup join source; scan width/limit, materialization
    spilling and index metadata are decided per iterator at execution time
    and fall back to serial when unsupported. */
const char *BlockingReason(const PlanNode *node) {
  if (node == nullptr) return nullptr;
  switch (node->type()) {
    case PlanNode::Type::NESTED_LOOP_JOIN:
      if (!NestedLoopParallelCapable(node)) return "nested_loop_join";
      break;
    case PlanNode::Type::REMOVE_DUPLICATES:
      return "ordered_deduplication";
    case PlanNode::Type::MYSQL_NATIVE:
      return "mysql_native_island";
    case PlanNode::Type::UNION:
      return "union";
    default:
      break;
  }
  for (const auto &child : node->children)
    if (const char *reason = BlockingReason(child.get())) return reason;
  return nullptr;
}

ParallelizableContext ClassifyParallelInput(const PlanNode *node) {
  ParallelizableContext result;
  if (node == nullptr) {
    result = {false, "no_input"};
    return result;
  }
  if (const char *reason = BlockingReason(node); reason != nullptr) {
    result = {false, reason};
    return result;
  }
  if (node->type() == PlanNode::Type::HASH_JOIN) {
    const auto *join = static_cast<const HashJoin *>(node);
    if (join->join_type != JoinType::INNER && join->join_type != JoinType::SEMI && join->join_type != JoinType::OUTER &&
        join->join_type != JoinType::ANTI) {
      result = {false, "unsupported_join_type"};
      return result;
    }
    if (join->join_conditions.empty()) {
      // A one-row build can be broadcast. The executor verifies the actual
      // cardinality and absence of residual predicates before starting workers.
      if (join->join_type == JoinType::OUTER && join->children.size() == 2 && join->children[1] &&
          join->children[1]->estimated_rows == 1)
        return {true, "singleton_outer_candidate"};

      result = {false, "no_equality_condition"};
      return result;
    }
  }
  result = {true, "batch_pipeline"};
  return result;
}

bool AggregateParallelizable(const LocalAgg *agg, ParallelizableContext *result) {
  if (agg->olap != olap_type::UNSPECIFIED_OLAP_TYPE) {
    *result = {false, "rollup_not_supported"};
    return false;
  }
  for (Item_func *item : agg->aggregates) {
    switch (static_cast<Item_sum *>(item)->sum_func()) {
      case Item_sum::COUNT_FUNC:
      case Item_sum::SUM_FUNC:
      case Item_sum::AVG_FUNC:
        break;
      default:
        *result = {false, "unsupported_aggregate"};
        return false;
    }
  }
  *result =
      agg->children.empty() ? ParallelizableContext{false, "no_input"} : ClassifyParallelInput(agg->children[0].get());
  return result->parallel;
}

bool JoinParallelCandidate(const HashJoin *join, ParallelizableContext *result) {
  *result = ClassifyParallelInput(join);
  return result->parallel;
}

/** Classify one node; op is null for nodes that carry no parallel decision. */
const char *ClassifyNode(const PlanNode *node, ParallelizableContext *result) {
  switch (node->type()) {
    case PlanNode::Type::LOCAL_AGGREGATE:
      AggregateParallelizable(static_cast<const LocalAgg *>(node), result);
      return "aggregate";
    case PlanNode::Type::HASH_JOIN:
      JoinParallelCandidate(static_cast<const HashJoin *>(node), result);
      return "hash_join";
    case PlanNode::Type::NESTED_LOOP_JOIN:
      *result = ClassifyParallelInput(node);
      return "nested_loop_join";
    case PlanNode::Type::MATERIALIZE_DERIVED:
      *result = ClassifyParallelInput(node);
      return "materialized_derived";
    case PlanNode::Type::MYSQL_NATIVE:
      *result = {false, "mysql_native_island"};
      return "mysql_native";
    default:
      return nullptr;
  }
}

bool PlanHasParallelCandidate(const PlanNode *node) {
  if (node == nullptr) return false;

  ParallelizableContext cls;
  if (ClassifyNode(node, &cls) != nullptr && cls.parallel) return true;

  for (const auto &child : node->children)
    if (PlanHasParallelCandidate(child.get())) return true;
  return false;
}

void EmitParallelCandidates(Opt_trace_context &trace, const PlanNode *node) {
  if (node == nullptr) return;

  ParallelizableContext cls;
  if (const char *op = ClassifyNode(node, &cls); op != nullptr) {
    Opt_trace_object entry(&trace);
    entry.add_alnum("operator", op)
        .add_alnum("parallel_capable", cls.parallel ? "yes" : "no")
        .add_alnum("reason", cls.reason);
  }
  for (const auto &child : node->children) EmitParallelCandidates(trace, child.get());
}

const char *IsolationName(ResMgmt::IsolationMode mode) {
  switch (mode) {
    case ResMgmt::IsolationMode::OFF:
      return "off";
    case ResMgmt::IsolationMode::OBSERVE:
      return "observe";
    case ResMgmt::IsolationMode::SOFT:
      return "soft";
    case ResMgmt::IsolationMode::STRICT_CPU:
      return "strict_cpu";
    case ResMgmt::IsolationMode::AUTO:
      return "auto";
  }
  return "unknown";
}

}  // namespace Parallel

/** Records, at planning time, whether any operator could run on parallel
    workers. Execution-only facts (batch iterator availability, free worker
    slots, row counts) are deliberately not claimed here. */
void TraceQueryPlan(Opt_trace_context &trace, const PlanNode *root, const THD *thd) {
  if (!trace.is_started() || root == nullptr) return;
  const unsigned workers = Executor::Parallel::MaxThreads(const_cast<THD *>(thd));
  const ResMgmt::IsolationMode mode = ResMgmt::work_governor().mode();
  const bool isolation_ok = Executor::Parallel::WorkersAllowed(mode);
  const bool plan_ok = Parallel::PlanHasParallelCandidate(root);

  Opt_trace_object parallel(&trace, "rapid_parallel");
  const size_t limit = ResMgmt::work_governor().parallel_limit();
  const size_t recommended = isolation_ok && plan_ok ? std::min<size_t>(workers, limit) : 1;

  parallel.add("session_workers", static_cast<ulonglong>(workers));
  parallel.add("recommended_workers", static_cast<ulonglong>(recommended));
  parallel.add("worker_limit", static_cast<ulonglong>(limit));
  parallel.add_alnum("isolation", Parallel::IsolationName(mode));
  parallel.add_alnum("parallel_capable", recommended > 1 ? "yes" : "no");

  if (workers <= 1 || limit <= 1)
    parallel.add_alnum("blocked_by", "parallel_workers_le_1");
  else if (!isolation_ok)
    parallel.add_alnum("blocked_by", "cpu_isolation");
  else if (!plan_ok)
    parallel.add_alnum("blocked_by", "plan_shape");

  Opt_trace_array candidates(&trace, "candidates");
  Parallel::EmitParallelCandidates(trace, root);
}

Plan Optimizer::Optimize(const OptimizeContext *context, const THD *thd, const JOIN *join) {
  if (!m_registered.load()) AddDefaultRules();
  if (m_optimize_rules.empty()) return nullptr;

  QueryPlan plan;
  plan.root = get_query_plan(const_cast<OptimizeContext *>(context), const_cast<THD *>(thd), const_cast<JOIN *>(join));
  // No plan means "Rapid declines this statement". Running the rules over a
  // null root would leave every one of them to check for it individually.
  if (!plan.root) return nullptr;

  auto *trace_context = &const_cast<THD *>(thd)->opt_trace;
  Opt_trace_object rapid_trace(trace_context);
  {
    Opt_trace_array rules_trace(trace_context, "rapid_optimizer_rules");

    for (auto &rule : m_optimize_rules) {
      Opt_trace_object rule_trace(trace_context);
      if (trace_context->is_started()) rule_trace.add_alnum("rule", rule->name().c_str());

      Opt_trace_array decisions_trace(trace_context, "decisions");
      Timer rule_timer;
      rule->apply(plan.root);

      DBUG_PRINT("optimizer", ("Rule %s took %s", rule->name().c_str(), rule_timer.lap_formatted().c_str()));
    }
  }
  // Planning-time answer to "could this pipeline use parallel workers?". It must
  // be a keyed object, so the rules array above has to be closed first.
  TraceQueryPlan(*trace_context, plan.root.get(), thd);
  return std::move(plan.root);
}

Plan Optimizer::get_query_plan(OptimizeContext *context, THD *thd, const JOIN *join) {
  ut_a(context && thd);
  // Declining is the only safe answer here. A ZeroRows plan is a *correct
  // answer of no rows* and costs almost nothing, so the optimizer picks it --
  // turning "Rapid has nothing to work from" into a silently empty result set.
  if (!join || !join->query_expression()->root_access_path()) return nullptr;

  // The legacy optimizer can replace the inner side of a transformed IN
  // semijoin with FAKE_SINGLE_ROW after it has used the primary handler to
  // optimize the subquery. That placeholder is not executable by a secondary
  // engine: it has neither the inner rows nor the projected join key. Rebuild
  // this narrow shape from the still-resolved inner query block so Rapid can
  // execute it as scan/filter -> hash semijoin.
  if (!thd->lex->using_hypergraph_optimizer()) {
    WalkAccessPaths(
        join->query_expression()->root_access_path(), join, WalkAccessPathPolicy::ENTIRE_TREE,
        [&](AccessPath *path, const JOIN *) {
          if (path->type != AccessPath::HASH_JOIN || path->hash_join().inner == nullptr ||
              path->hash_join().inner->type != AccessPath::MATERIALIZE ||
              path->hash_join().inner->materialize().param == nullptr ||
              (path->hash_join().inner->materialize().param->unit != nullptr &&
               path->hash_join().inner->materialize().param->unit->derived_table != nullptr) ||
              path->hash_join().inner->materialize().param->reject_multiple_rows)
            return false;

          MaterializePathParameters *param = path->hash_join().inner->materialize().param;
          for (MaterializePathParameters::Operand &operand : param->m_operands) {
            if (operand.subquery_path == nullptr || operand.join == nullptr || operand.join->query_block == nullptr)
              continue;

            AccessPath **fake_child{nullptr};
            if (operand.subquery_path->type == AccessPath::FAKE_SINGLE_ROW) {
              fake_child = &operand.subquery_path;
            } else if (operand.subquery_path->type == AccessPath::FILTER &&
                       operand.subquery_path->filter().child != nullptr &&
                       operand.subquery_path->filter().child->type == AccessPath::FAKE_SINGLE_ROW) {
              fake_child = &operand.subquery_path->filter().child;
            }
            if (fake_child == nullptr) continue;

            Query_block *inner_qb =
                param->unit == nullptr ? operand.join->query_block : param->unit->first_query_block();
            JOIN *inner_join = inner_qb == nullptr ? nullptr : inner_qb->join;
            if (inner_qb == nullptr || inner_join == nullptr) continue;

            TABLE *inner_table{nullptr};
            if (param->unit != nullptr) {
              Table_ref *inner_ref = inner_qb->leaf_tables;
              inner_table = inner_ref == nullptr ? nullptr : inner_ref->table;
            } else if (operand.subquery_path->type == AccessPath::FILTER &&
                       operand.subquery_path->filter().condition != nullptr) {
              WalkItem(operand.subquery_path->filter().condition, enum_walk::POSTFIX, [&inner_table](Item *item) {
                if (inner_table == nullptr && item->type() == Item::FIELD_ITEM) {
                  Field *field = down_cast<Item_field *>(item)->field;
                  if (field != nullptr) inner_table = field->table;
                }
                return inner_table != nullptr;
              });
            }

            if (inner_table == nullptr) {
              Table_ref *inner_ref = inner_qb->leaf_tables;
              inner_table = inner_ref == nullptr ? nullptr : inner_ref->table;
            }
            if (inner_table == nullptr) continue;

            // The const-table optimization that produced
            // FAKE_SINGLE_ROW no longer needs a scan and may have
            // narrowed read_set accordingly. A restored scan must
            // populate both the predicate and materialized-key
            // fields; keep this conservative because the operand's
            // copy_items list can reference hidden expressions.
            if (inner_table->read_set != nullptr) bitmap_set_all(inner_table->read_set);

            AccessPath *inner_path = NewTableScanAccessPath(thd, inner_table, /*count_examined_rows=*/true);
            // JOIN::where_cond is the optimized condition and can
            // already be folded against the const-table row that
            // was replaced above. Reuse the query block's original
            // predicate so the restored scan evaluates every row.
            Item *inner_condition = inner_qb->where_cond();
            if (inner_condition != nullptr) inner_path = NewFilterAccessPath(thd, inner_path, inner_condition);

            operand.subquery_path = inner_path;
            operand.join = inner_join;
          }
          return false;
        });
  }

  TranslateState root_state;
  // Batch transport is the default execution model. Operators still fall back
  // to row images when a shape or blocker cannot serve batches.
  root_state.batch_requested = true;
  if (translate_access_path(&root_state, thd, join->query_expression()->root_access_path(), join)) return nullptr;

  // translate_access_path() sets plan_node on every success path, so this is
  // unreachable today; decline rather than answer with an empty result if that
  // invariant ever breaks.
  if (!root_state.plan_node) return nullptr;
  return std::move(root_state.plan_node);
}

bool Optimizer::translate_access_path(TranslateState *state, THD *thd, AccessPath *path, const JOIN *join) {
  if (!path) return true;

  switch (path->type) {
    case AccessPath::TABLE_SCAN:
    case AccessPath::INDEX_SCAN:
    case AccessPath::INDEX_RANGE_SCAN: {
      // The optimizer satisfies ORDER BY with an ordered index scan instead of
      // a Sort. Only a query block that asks for an order can depend on that:
      // use_order marks an index that delivers an interesting order, which the
      // winning plan need not consume -- Rapid aggregates and joins by hash, so
      // reading such a scan in rowid order is both correct and cheaper.
      const bool order_wanted =
          join != nullptr && join->query_block != nullptr && join->query_block->order_list.elements > 0;

      auto rapid_can_scan = [](const TABLE *tab, uint keynr, unsigned long need) {
        return tab != nullptr && tab->file != nullptr && (tab->file->index_flags(keynr, 0, true) & need) == need;
      };

      // An ordered scan whose order is actually consumed now reads off the ART
      // index below (ScanTable::index_no), so it stays vectorized. What the ART
      // cannot deliver -- an index with no ordered codec, or a direction it does
      // not advertise -- still declines rather than answering in rowid order.
      const bool ordered_index_scan =
          path->type == AccessPath::INDEX_SCAN && path->index_scan().use_order && order_wanted;
      if (ordered_index_scan) {
        const auto &is = path->index_scan();
        const unsigned long need = HA_READ_ORDER | (is.reverse ? HA_READ_PREV : HA_READ_NEXT);
        if (!rapid_can_scan(is.table, static_cast<uint>(is.idx), need)) return true;
      }
      if (path->type == AccessPath::INDEX_RANGE_SCAN && path->index_range_scan().reverse) {
        return true;
      }
      if (path->type == AccessPath::INDEX_RANGE_SCAN && thd->lex->using_hypergraph_optimizer() && order_wanted) {
        const auto &irs = path->index_range_scan();
        const TABLE *irs_table =
            (irs.used_key_part != nullptr && irs.num_used_key_parts > 0 && irs.used_key_part[0].field != nullptr)
                ? irs.used_key_part[0].field->table
                : nullptr;
        if (!rapid_can_scan(irs_table, irs.index, HA_READ_ORDER | HA_READ_RANGE | HA_READ_NEXT)) return true;
        make_native_plan(state, path);
        return false;
      }

      auto scan = std::make_unique<ScanTable>();
      scan->original_path = path;
      TABLE *table{nullptr};
      if (path->type == AccessPath::INDEX_SCAN) {
        table = path->index_scan().table;
        scan->scan_type = ScanTable::ScanType::INDEX_SCAN;
        // Only an order the query block asked for makes the scan read off the
        // index; use_order alone just marks an index that happens to deliver
        // one, and rowid order is the cheaper way to read the same rows.
        scan->has_required_order = ordered_index_scan;
        scan->index_no = path->index_scan().idx;
        scan->reverse = path->index_scan().reverse;
      } else if (path->type == AccessPath::INDEX_RANGE_SCAN) {
        const auto &irs = path->index_range_scan();
        if (irs.used_key_part != nullptr && irs.num_used_key_parts > 0 && irs.used_key_part[0].field != nullptr)
          table = irs.used_key_part[0].field->table;

        scan->scan_type = ScanTable::ScanType::INDEX_SCAN;
        if (irs.ranges != nullptr && irs.num_ranges > 0) {
          /*
            prune_predicate is an optimisation, not the qualifier: MySQL keeps a
            Filter above this scan that re-applies the condition, so omitting it
            costs time and never rows.

            Under hypergraph there is no such Filter, so the predicate is the
            only thing qualifying rows. Both readings matter here: it may not
            be wrong, and it may not be partial.

            The ranges are an OR, so converting some of them and dropping the
            rest qualifies against a narrower condition than the query asked
            for -- rows vanish, and where a Filter does sit above it cannot put
            back a row the scan already refused. So it is every range or none.

            On incomplete conversion, keep the native range path and return
            immediately; continuing would overwrite it with this partial scan.

            The type gate that belongs to zone-map pruning is deliberately not
            applied here. It compares through double for min/max, which is a
            different question from evaluating a cell, and using it cost every
            BIGINT UNSIGNED range its pushdown.
          */
          std::vector<std::unique_ptr<Imcs::Predicate>> all_predicates;
          bool ranges_fully_converted{true};
          for (unsigned i = 0; i < irs.num_ranges; ++i) {
            QUICK_RANGE *qr = irs.ranges[i];
            if (!qr) continue;

            auto range_pred = Optimizer::convert_range_to_predicate(qr, table, irs.index);
            if (!range_pred) {
              ranges_fully_converted = false;
              break;
            }
            all_predicates.push_back(std::move(range_pred));
          }

          if (!ranges_fully_converted) {
            make_native_plan(state, path);
            return false;
          }
          if (!all_predicates.empty()) {
            scan->prune_predicate = (all_predicates.size() == 1)
                                        ? std::move(all_predicates[0])
                                        : Imcs::Predicate_Builder::create_or(std::move(all_predicates));
          }
        }
      } else {
        table = path->table_scan().table;
        scan->scan_type = ScanTable::ScanType::FULL_TABLE_SCAN;
      }
      ut_a(table);

      // Temporary / materialized tables (e.g. LATERAL derived tables) are not
      // loaded in Rapid; fall back to MySQL native scan so that the materialize
      // → invalidate cycle works correctly for each outer row.
      if (table->s->tmp_table != NO_TMP_TABLE) {
        auto native = std::make_unique<MySQLNative>();
        native->original_path = path;
        native->estimated_rows = SafeRowEstimate(path->num_output_rows());
        state->plan_node = std::move(native);
        state->state_map = table->pos_in_table_list->map();
        return false;
      }

      auto share = ShannonBase::loaded_tables()->get(table->s->db.str, table->s->table_name.str);
      if (!share) {
        make_native_plan(state, path);
        return false;
      }
      auto table_id = share->m_tableid;
      scan->rpd_table = Imcs::Imcs::instance()->get_rpd_table(table_id);
      if (!scan->rpd_table) {
        make_native_plan(state, path);
        return false;
      }
      /*
        A partitioned table is read by MySQL's own TableScanIterator, not by
        VectorizedTableScanIterator (ScanTable::ToAccessPath() clears the flag
        again from the data dictionary). Say so here, before any rule runs:
        the native iterator cannot apply a pushed predicate, so predicate
        pushdown has to know not to move a WHERE into this scan and leave
        nothing to re-apply it.
      */
      if (share->is_partitioned) scan->vectorized = false;

      scan->cost = path->cost();
      scan->estimated_rows = SafeRowEstimate(path->num_output_rows());
      scan->source_table = table;

      state->state_map = table->pos_in_table_list->map();

      auto *rapid_ctx = down_cast<Rapid_execution_context *>(thd->lex->secondary_engine_execution_context());
      if (rapid_ctx) {
        auto *cost_info = rapid_ctx->GetTableCost(table);
        if (cost_info && cost_info->can_use_si) {
          scan->use_storage_index = true;
        }
      }
      state->plan_node = std::move(scan);
      return false;
    } break;
    case AccessPath::NESTED_LOOP_JOIN: {
      const auto &nlj = path->nested_loop_join();
      const table_map nlj_outer_tables = Utils::get_tablescovered(nlj.outer);
      auto ref_keys_supplied_by_outer = [&](const Index_lookup *ref) {
        if (ref == nullptr) return false;

        for (uint i = 0; i < ref->key_parts; ++i) {
          const Item *item = ref->items[i];
          if (item == nullptr) return false;

          const table_map used = const_cast<Item *>(item)->used_tables();
          if (used & (OUTER_REF_TABLE_BIT | RAND_TABLE_BIT)) return false;
          if (used & ~nlj_outer_tables) return false;
        }
        return true;
      };
      const AccessPath *lookup_path = nlj.inner;
      while (lookup_path != nullptr && lookup_path->type == AccessPath::FILTER)
        lookup_path = lookup_path->filter().child;

      const Index_lookup *lookup{nullptr};
      TABLE *lookup_table{nullptr};
      if (lookup_path != nullptr && lookup_path->type == AccessPath::REF) {
        lookup = lookup_path->ref().ref;
        lookup_table = lookup_path->ref().table;
      }

      if (lookup_path != nullptr && lookup_path->type == AccessPath::EQ_REF) {
        lookup = lookup_path->eq_ref().ref;
        lookup_table = lookup_path->eq_ref().table;
      }
      // Transport pricing cannot preempt an already cheaper hash-join candidate.
      const double raw_outer_rows = nlj.outer && lookup && thd->lex->using_hypergraph_optimizer()
                                        ? SelectivityEstimator::estimate_output_rows(thd, nlj.outer)
                                        : (nlj.outer ? nlj.outer->num_output_rows() : -1.0);
      const double nlj_outer_rows = PathHasUnestimatedAggregateFilter(nlj.outer) && raw_outer_rows > 0
                                        ? std::max(1.0, raw_outer_rows * 0.01)
                                        : raw_outer_rows;
      const bool build_outer_lookup = nlj.join_type == JoinType::INNER && lookup_table != nullptr &&
                                      Utils::PreferOuterLookupBuild(nlj.outer, lookup_table, raw_outer_rows);
      bool prefer_hash = thd->lex->using_hypergraph_optimizer() && lookup != nullptr &&
                         ref_keys_supplied_by_outer(lookup) &&
                         WideningLookupCost(thd, lookup_path, nlj_outer_rows, build_outer_lookup, nlj.outer);

      DBUG_EXECUTE_IF("rapid_force_vectorized_nlj", { prefer_hash = false; });

      if (!prefer_hash && Executor::SelectVectorizedNestedLoop(thd, path, state->batch_requested)) {
        TranslateState outer, inner;
        // The selected join consumes chunks itself. Preserve that demand on
        // both inputs, including REF lookups below residual filters and
        // nested joins; otherwise the batch core falls back to SQL rows.
        outer.batch_requested = inner.batch_requested = true;
        inner.costed_batch_lookup = true;
        if (translate_access_path(&outer, thd, nlj.outer, join) || translate_access_path(&inner, thd, nlj.inner, join))
          return true;

        if (!outer.plan_node || !inner.plan_node) {
          make_native_plan(state, path);
          return false;
        }

        auto node = std::make_unique<NestLoopJoin>();
        node->original_path = path;
        node->batch_output_requested = state->batch_requested;
        node->estimated_rows = SafeRowEstimate(path->num_output_rows());
        node->cost = path->cost();

        if (thd->lex->using_hypergraph_optimizer()) {
          node->source_join_predicate = nlj.join_predicate;
          node->already_expanded_predicates = nlj.already_expanded_predicates;
          node->equijoin_predicates = nlj.equijoin_predicates;
        }
        node->pfs_batch_mode = nlj.pfs_batch_mode;
        node->children.push_back(std::move(outer.plan_node));
        node->children.push_back(std::move(inner.plan_node));
        state->state_map = outer.state_map | inner.state_map;
        state->plan_node = std::move(node);
        return false;
      }
      /*
       * nested_loop_join().join_predicate is written only by the hypergraph
       * optimizer (sql/join_optimizer/join_optimizer.cc). The legacy executor
       * builds its nested loops through CreateNestedLoopAccessPath(), which
       * assigns outer/inner/join_type/pfs_batch_mode and nothing else -- and
       * AccessPath's default constructor initializes only a few bitfields,
       * leaving the union that holds join_predicate indeterminate.
       *
       * Testing that field on a legacy plan is therefore a read of an
       * uninitialized union member, not a real null check. Measured on a fresh
       * MEM_ROOT block it does come back null -- so the previous
       * `HasGrouping(join) && nlj_legacy.join_predicate` guard did take the
       * native path -- but that is allocator behaviour, not a guarantee: a
       * recycled block holding non-null bytes would instead fall through and
       * dereference join_predicate->expr below. Keep legacy nested loops native
       * without inspecting the field at all.
       */
      if (!thd->lex->using_hypergraph_optimizer()) {
        make_native_plan(state, path);
        return false;
      }
      // Hash Join requires a full scan of the build (inner) side.
      // Point lookups (REF / EQ_REF) return only matching rows and must be
      // widened to an index or table scan.
      AccessPath &inner_scan_storage = *new (thd->mem_root) AccessPath();
      AccessPath *inner_child = nlj.inner;
      AccessPath *inner_filter{nullptr};
      AccessPath *lookup_child = inner_child;
      if (lookup_child != nullptr && lookup_child->type == AccessPath::FILTER &&
          lookup_child->filter().child != nullptr &&
          (lookup_child->filter().child->type == AccessPath::REF ||
           lookup_child->filter().child->type == AccessPath::EQ_REF)) {
        inner_filter = lookup_child;
        lookup_child = lookup_child->filter().child;
      }

      std::vector<Item *> widened_key_conditions;
      auto rebuild_ref_key_conditions = [&](TABLE *ref_table, const Index_lookup *ref) {
        if (ref_table == nullptr || ref == nullptr) return;

        const uint key_idx = ref->key;
        if (key_idx >= ref_table->s->keys) return;

        const KEY *key_info = &ref_table->key_info[key_idx];
        for (uint i = 0; i < ref->key_parts; ++i) {
          Item *outer_expr = ref->items[i];
          if (outer_expr == nullptr) continue;
          Field *inner_field = key_info->key_part[i].field;
          if (inner_field == nullptr) continue;
          Item *right = new (thd->mem_root) Item_field(inner_field);
          widened_key_conditions.push_back(new (thd->mem_root) Item_func_eq(outer_expr->real_item(), right));
        }
      };
      // A widened lookup reads the whole table; keeping the point lookup's cost made a
      // full scan look as cheap as a single probe.
      auto widened_scan_cost = [](TABLE *tbl, const AccessPath *original) {
        const double lookup_cost = original->cost();
        if (tbl == nullptr || tbl->file == nullptr) return lookup_cost;
        return std::max(lookup_cost, tbl->file->table_scan_cost().total_cost());
      };

      auto widened_table_rows = [](TABLE *tbl, double fallback) {
        if (tbl == nullptr || tbl->file == nullptr) return fallback;

        auto share = ShannonBase::loaded_tables()->get(tbl->s->db.str, tbl->s->table_name.str);
        if (share != nullptr) {
          Imcs::RpdTable *rpd = Imcs::Imcs::instance()->get_rpd_table(share->m_tableid);
          if (rpd != nullptr && rpd->count_total_rows() > 0) return static_cast<double>(rpd->count_total_rows());
        }
        if (tbl->file->stats.records != HA_POS_ERROR && tbl->file->stats.records > 0)
          return static_cast<double>(tbl->file->stats.records);
        return fallback;
      };

      // Widening trades one lookup per outer row for one scan of the table plus
      // a hash build, priced by the cost model from the row estimates. The plan
      // was charged the lookup loop, so widening can only make it cheaper.
      bool keep_point_lookup{false};
      bool widened_lookup{false};

      switch (lookup_child->type) {
        case AccessPath::REF: {
          if (!ref_keys_supplied_by_outer(lookup_child->ref().ref)) break;  // keep the lookup

          TABLE *ref_table = lookup_child->ref().table;
          if (!prefer_hash) {
            // Keep the lookup, but not at the price of the island: the outer
            // side is often a filtered full scan, which stays vectorized under
            // a nested loop. make_native_plan() would drain it row at a time.
            keep_point_lookup = true;
            break;
          }

          inner_scan_storage.type = AccessPath::TABLE_SCAN;
          inner_scan_storage.table_scan().table = ref_table;
          inner_scan_storage.set_cost(widened_scan_cost(ref_table, lookup_child));
          const double full_scan_rows = widened_table_rows(ref_table, lookup_child->num_output_rows());
          inner_scan_storage.set_num_output_rows(full_scan_rows);
          inner_scan_storage.vectorized = true;
          rebuild_ref_key_conditions(ref_table, lookup_child->ref().ref);
          inner_child = &inner_scan_storage;
          widened_lookup = true;
        } break;
        case AccessPath::EQ_REF: {
          if (!ref_keys_supplied_by_outer(lookup_child->eq_ref().ref)) break;  // keep the lookup
          TABLE *ref_table = lookup_child->eq_ref().table;
          if (!prefer_hash) {
            // As in the REF case: keep the lookup, keep the island.
            keep_point_lookup = true;
            break;
          }

          inner_scan_storage.type = AccessPath::TABLE_SCAN;
          inner_scan_storage.table_scan().table = ref_table;
          inner_scan_storage.set_cost(widened_scan_cost(ref_table, lookup_child));
          const double full_scan_rows = widened_table_rows(ref_table, lookup_child->num_output_rows());
          inner_scan_storage.set_num_output_rows(full_scan_rows);
          inner_scan_storage.vectorized = true;
          rebuild_ref_key_conditions(ref_table, lookup_child->eq_ref().ref);
          inner_child = &inner_scan_storage;
          widened_lookup = true;
        } break;
        case AccessPath::INDEX_SCAN:
          // Already an index scan — keep as-is, no conversion needed.
          break;
        default:
          break;  // Use inner child as-is (e.g. TABLE_SCAN, FILTER, etc.).
      }

      if (widened_lookup && inner_filter != nullptr) {
        const double lookup_rows = lookup_child->num_output_rows();
        const double filtered_rows = inner_filter->num_output_rows();
        const double filter_ratio =
            lookup_rows > 0 && filtered_rows > 0 && filtered_rows < lookup_rows ? filtered_rows / lookup_rows : 1.0;
        AccessPath *filtered = NewFilterAccessPath(thd, &inner_scan_storage, inner_filter->filter().condition);
        filtered->filter().materialize_subqueries = inner_filter->filter().materialize_subqueries;
        filtered->set_cost(inner_scan_storage.cost());
        filtered->set_cost_before_filter(inner_scan_storage.cost());
        filtered->set_init_cost(inner_scan_storage.init_cost());
        filtered->set_init_once_cost(inner_scan_storage.init_once_cost());
        filtered->set_num_output_rows(inner_scan_storage.num_output_rows() * filter_ratio);
        filtered->num_output_rows_before_filter = inner_scan_storage.num_output_rows();
        filtered->vectorized = true;
        inner_child = filtered;
      }

      // Once the outer side is the cheaper build, build there instead of keeping the point lookup.
      const bool swap_build = nlj.join_type == JoinType::INNER && OuterIsCheaperBuild(thd, nlj.outer, inner_child);
      // Do not force a spill-prone orientation for a build far larger than the
      // probe side; keep the point lookup in that shape. The size-only revert
      // was removed so fan-out lookup costs retain their widening decision.
      const bool sorted_outer = nlj.outer != nullptr && nlj.outer->type == AccessPath::SORT;
      if (widened_lookup && !sorted_outer && !swap_build && NoSpillBuildWouldNotFit(thd, inner_child, nlj.outer)) {
        inner_child = nlj.inner;
        keep_point_lookup = true;
        widened_lookup = false;
        widened_key_conditions.clear();
      }

      TranslateState outer_state, inner_state;
      // This join becomes a hash join (or a batch nested loop that keeps the
      // inner point lookup); either way both inputs can transport batches.
      outer_state.batch_requested = inner_state.batch_requested = true;
      inner_state.costed_batch_lookup = true;
      if (translate_access_path(&outer_state, thd, nlj.outer, join)) return true;
      if (translate_access_path(&inner_state, thd, inner_child, join)) return true;

      // Either side may translate to "supported but no plan node"; a null child
      // would later crash HashJoin/NestLoopJoin::ToAccessPath. Fall back to the
      // native plan for this join island instead.
      if (outer_state.plan_node == nullptr || inner_state.plan_node == nullptr) {
        make_native_plan(state, path);
        return false;
      }

      // Correlated LATERAL subqueries must stay as nested-loop joins — a hash
      // join would build the inner side once and probe all outer rows, but the
      // inner depends on the current outer correlation value and must be
      // re-executed per outer row. Streamed lateral derived tables show up as
      // STREAM, while materialized ones carry a non-zero parameter_tables on
      // the inner subtree (e.g. the MATERIALIZE access path for the lateral
      // derived table).
      if (keep_point_lookup || inner_child->type == AccessPath::STREAM || AccessPathHasParameterization(inner_child)) {
        auto nl_node = std::make_unique<NestLoopJoin>();
        nl_node->original_path = path;
        nl_node->source_join_predicate = nlj.join_predicate;
        nl_node->batch_output_requested = state->batch_requested;
        nl_node->pfs_batch_mode = false;

        nl_node->children.push_back(std::move(outer_state.plan_node));
        nl_node->children.push_back(std::move(inner_state.plan_node));

        state->plan_node = std::move(nl_node);
        state->state_map = Utils::get_tablescovered(path);
        return false;
      }

      // If MySQL sorted the NLJ outer side for streaming GROUP BY, convert to
      // a sorted hash join. The vectorized iterator is probe-major and thus
      // retains the probe-side ordering. Keep the sorted outer side as the
      // probe so the join output stays in GROUP BY / ORDER BY order.
      auto node = std::make_unique<HashJoin>();
      node->original_path = path;

      const bool using_hypergraph = thd->lex->using_hypergraph_optimizer();
      // An interesting index order can be discarded when translating the
      // probe to a rowid scan. Streaming groups require the actual order.
      const bool ordered_probe = outer_state.plan_node->type() == PlanNode::Type::SCAN &&
                                 static_cast<const ScanTable *>(outer_state.plan_node.get())->has_required_order &&
                                 IsGroupOrderedIndexScan(nlj.outer, join);
      node->preserves_probe_order =
          !swap_build && (IsGroupingSortOfJoin(nlj.outer, join, nlj.join_predicate) || ordered_probe ||
                          (widened_lookup && HasSortedLoopProbe(outer_state.plan_node.get(), join)));
      node->allow_spill = BuildExceedsMemoryBudget(thd, swap_build ? nlj.outer : inner_child);
      if (using_hypergraph) {
        if (nlj.join_predicate && nlj.join_predicate->expr)
          extract_join_conditions(nlj.join_predicate->expr, node->join_conditions);
      }

      for (Item *key_condition : widened_key_conditions) {
        if (!IsRepresentedByHashKey(key_condition, node->join_conditions))
          node->join_conditions.push_back(key_condition);
      }

      if (node->join_conditions.empty()) {
        if (inner_child == nlj.inner) {
          auto nl_node = std::make_unique<NestLoopJoin>();
          nl_node->original_path = path;
          nl_node->source_join_predicate = nlj.join_predicate;
          nl_node->batch_output_requested = state->batch_requested;
          nl_node->pfs_batch_mode = false;
          nl_node->children.push_back(std::move(outer_state.plan_node));
          nl_node->children.push_back(std::move(inner_state.plan_node));
          state->plan_node = std::move(nl_node);
          state->state_map = Utils::get_tablescovered(path);
          return false;
        }
        make_native_plan(state, path);
        return false;
      }

      // Extra post-join filters.
      std::vector<Item *> post_join_filters;
      if (nlj.join_predicate) {
        extract_post_join_filters(nlj.join_predicate, Utils::get_tablescovered(path), post_join_filters);
      }

      Plan inner_plan = std::move(inner_state.plan_node);
      // A legacy NLJ inner Filter may contain both the cross-table lookup
      // predicate and genuine inner-table predicates. Dropping the entire
      // Filter loses the latter. Keep local predicates on the inner input and
      // only remove simple cross-table equijoins represented by the hash key.
      if (inner_plan && inner_plan->type() == PlanNode::Type::FILTER) {
        auto *filter_node = static_cast<Filter *>(inner_plan.get());
        std::vector<Item *> conjuncts;
        SplitConjunctions(filter_node->condition, &conjuncts);
        std::vector<Item *> local_predicates;
        const table_map join_tables = Utils::get_tablescovered(path);
        for (Item *condition : conjuncts) {
          const table_map used = condition ? condition->used_tables() : 0;
          if ((used & ~inner_state.state_map) == 0) {
            local_predicates.push_back(condition);
          } else if (IsRepresentedByHashKey(condition, node->join_conditions)) {
            // Enforced by the hash key itself; dropping it changes nothing.
          } else if (condition != nullptr && (used & ~join_tables) == 0) {
            // An inner NLJ filter not represented by the hash key cannot be
            // moved above a non-inner join. Keep the original match protocol.
            if (nlj.join_type != JoinType::INNER) {
              make_native_plan(state, path);
              return false;
            }
            post_join_filters.push_back(condition);
          } else {
            // References tables this join does not provide; no correct place to put
            // it here. Preserve the native plan rather than risk changing semantics.
            make_native_plan(state, path);
            return false;
          }
        }

        if (filter_node->children.empty()) {
          make_native_plan(state, path);
          return false;
        }
        Plan inner_child_plan = std::move(filter_node->children[0]);
        if (!local_predicates.empty()) {
          auto local_filter = std::make_unique<Filter>();
          local_filter->condition = Utils::combine_with_and(local_predicates, thd);
          local_filter->children.push_back(std::move(inner_child_plan));
          inner_plan = std::move(local_filter);
        } else {
          inner_plan = std::move(inner_child_plan);
        }
      }

      if (swap_build) {
        node->children.push_back(std::move(inner_plan));
        node->children.push_back(std::move(outer_state.plan_node));
      } else {
        node->children.push_back(std::move(outer_state.plan_node));
        node->children.push_back(std::move(inner_plan));
      }

      // Preserve the SQL join type and per-child multiplicity after widening;
      // rules such as AggregationPushDown and JoinReOrder rely on them.
      node->join_type =
          nlj.join_predicate && nlj.join_predicate->expr ? ToJoinType(nlj.join_predicate->expr->type) : nlj.join_type;
      node->child_multiplicity[0] = Utils::prove_at_most_one(node->children[0].get(), node->join_conditions);
      node->child_multiplicity[1] = Utils::prove_at_most_one(node->children[1].get(), node->join_conditions);

      // Hash join emits probe rows in input order. The sorted outer side stays
      // the probe (children[0]), so its ordering is preserved for a streaming
      // aggregate above us.
      if (!post_join_filters.empty()) {
        auto filter = std::make_unique<Filter>();
        filter->condition = ShannonBase::Optimizer::Utils::combine_with_and(post_join_filters);
        filter->children.push_back(std::move(node));
        state->plan_node = std::move(filter);
      } else {
        state->plan_node = std::move(node);
      }

      state->state_map = Utils::get_tablescovered(path);
      return false;
    } break;
    case AccessPath::HASH_JOIN: {
      auto &hj = path->hash_join();
      if (hj.join_predicate == nullptr || hj.join_predicate->expr == nullptr) {
        make_native_plan(state, path);
        return false;
      }

      TranslateState outer_state, inner_state;
      outer_state.batch_requested = inner_state.batch_requested = true;
      if (translate_access_path(&outer_state, thd, hj.outer, join)) return true;
      if (translate_access_path(&inner_state, thd, hj.inner, join)) return true;

      // A child translation may legitimately succeed without yielding a plan
      // node (unsupported shape handled by returning empty). Pushing a null
      // child would crash HashJoin::ToAccessPath; keep this join island native.
      if (outer_state.plan_node == nullptr || inner_state.plan_node == nullptr) {
        make_native_plan(state, path);
        return false;
      }

      auto node = std::make_unique<HashJoin>();
      node->original_path = path;
      const table_map grouping_tables = GroupingTableMap(join);
      const bool can_swap_join_inputs = hj.join_predicate != nullptr && hj.join_predicate->expr != nullptr &&
                                        hj.join_predicate->expr->type == RelationalExpression::INNER_JOIN;
      // Only a grouping sort on the build side can restore a useful probe
      // order by swapping. A grouping column alone is not ordered, and
      // swapping it can put the entire fact table on the build side.
      const bool group_side_is_inner = can_swap_join_inputs && grouping_tables != 0 &&
                                       (grouping_tables & inner_state.state_map) != 0 &&
                                       (grouping_tables & outer_state.state_map) == 0 && IsGroupingSort(hj.inner, join);
      const bool build_outer_for_cost =
          can_swap_join_inputs && !group_side_is_inner && OuterIsCheaperBuild(thd, hj.outer, hj.inner);
      const bool swap_build = group_side_is_inner || build_outer_for_cost;
      node->preserves_probe_order = group_side_is_inner || (!swap_build && IsGroupingSort(hj.outer, join));
      node->allow_spill = BuildExceedsMemoryBudget(thd, swap_build ? hj.outer : hj.inner);
      // 1: extra join condition.
      if (hj.join_predicate) {
        extract_join_conditions(hj.join_predicate->expr, node->join_conditions);
      } else {
        // ut_ad() compiles away in release builds; the braces keep that from becoming an empty-bodied else.
        ut_ad(false);
      }

      // 2: extra post-join filter（extra predicates）
      std::vector<Item *> post_join_filters;
      if (hj.join_predicate) {
        extract_post_join_filters(hj.join_predicate, Utils::get_tablescovered(path), post_join_filters);
      }

      if (ShannonBase::Optimizer::Utils::is_outerjoin(hj.join_predicate) &&
          ShannonBase::Optimizer::Utils::is_zerorows(hj.inner)) {
        return handle_outerjoin_zerorows(state, thd, path, join, inner_state);
      }

      node->children.push_back(std::move(outer_state.plan_node));
      node->children.push_back(std::move(inner_state.plan_node));
      if (swap_build) std::swap(node->children[0], node->children[1]);

      // Groundwork for rules that must not change join result cardinality (eager aggregation
      // pushdown, join reordering): record the join's SQL type and, per child, whether it's
      // proven to match at most one row of the other side. Computed after the swap above so the
      // indices always correspond to the final children[0]/children[1].
      node->join_type = ToJoinType(hj.join_predicate->expr->type);
      node->child_multiplicity[0] = Utils::prove_at_most_one(node->children[0].get(), node->join_conditions);
      node->child_multiplicity[1] = Utils::prove_at_most_one(node->children[1].get(), node->join_conditions);
      AttachJoinKeySetPushdown(thd, node.get());

      if (!post_join_filters.empty()) {
        auto filter = std::make_unique<Filter>();
        filter->condition = ShannonBase::Optimizer::Utils::combine_with_and(post_join_filters);
        filter->children.push_back(std::move(node));
        state->plan_node = std::move(filter);
      } else {
        state->plan_node = std::move(node);
      }

      state->state_map = Utils::get_tablescovered(path);
      return false;
    } break;
    case AccessPath::LIMIT_OFFSET: {
      auto &limit_ap = path->limit_offset();

      TranslateState child_state;
      child_state.batch_requested =
          state->batch_requested && !limit_ap.count_all_rows && !limit_ap.reject_multiple_rows;
      child_state.costed_batch_lookup = state->costed_batch_lookup && child_state.batch_requested;
      if (translate_access_path(&child_state, thd, limit_ap.child, join)) {
        return true;
      }

      // As in HASH_JOIN above: a child translation may succeed without yielding
      // a plan node. Reading estimated_rows off it -- and pushing it as a child
      // -- would dereference null; keep this LIMIT island native instead.
      if (child_state.plan_node == nullptr) {
        make_native_plan(state, path);
        return false;
      }

      double child_rows = child_state.plan_node->estimated_rows;

      auto node = std::make_unique<Limit>();
      node->original_path = path;
      node->limit = limit_ap.limit;
      node->offset = limit_ap.offset;
      node->count_all_rows = limit_ap.count_all_rows;
      node->reject_multiple_rows = limit_ap.reject_multiple_rows;
      node->send_records_override = limit_ap.send_records_override;
      node->children.push_back(std::move(child_state.plan_node));
      node->cost = path->cost();

      if (limit_ap.offset > 0) {
        child_rows = std::max(0.0, child_rows - limit_ap.offset);
      }
      if (limit_ap.limit != HA_POS_ERROR) {
        child_rows = std::min(child_rows, static_cast<double>(limit_ap.limit));
      }
      node->estimated_rows = SafeRowEstimate(child_rows);

      state->plan_node = std::move(node);
      state->state_map = child_state.state_map;
      return false;
    } break;
    case AccessPath::FILTER: {
      auto &f = path->filter();
      // Legacy IN/EXISTS transformations carry materialization and predicate
      // state outside Item itself. Keep that filter as one native island; its
      // parents and join siblings can still be translated independently.
      if (!thd->lex->using_hypergraph_optimizer() &&
          (ShannonBase::Optimizer::Utils::contains_subquery(f.condition) ||
           (join != nullptr && join->query_block != nullptr && join->query_block->has_subquery_transforms()))) {
        make_native_plan(state, path);
        return false;
      }
      // Fall back to MySQL native if the filter contains a correlated subquery
      // or references tables from an outer query block (LATERAL).
      if (ShannonBase::Optimizer::Utils::contains_correlated_subquery(f.condition) ||
          (f.condition->used_tables() & OUTER_REF_TABLE_BIT)) {
        auto native = std::make_unique<MySQLNative>();
        native->original_path = path;
        native->estimated_rows = SafeRowEstimate(path->num_output_rows());
        state->plan_node = std::move(native);
        state->state_map = Utils::get_tablescovered(path);
        return false;
      }
      TranslateState child_state;
      child_state.batch_requested = state->batch_requested;
      child_state.costed_batch_lookup = state->costed_batch_lookup;
      if (translate_access_path(&child_state, thd, f.child, join)) return true;

      auto node = std::make_unique<Filter>();
      node->condition = f.condition;
      node->original_path = path;
      node->children.push_back(std::move(child_state.plan_node));

      state->plan_node = std::move(node);
      state->state_map = child_state.state_map;
      return false;
    } break;
    case AccessPath::TEMPTABLE_AGGREGATE: {
      bool has_grouping = HasGrouping(join);
      const bool legacy_optimizer = !thd->lex->using_hypergraph_optimizer();

      // Temp table aggregate wraps the real query in subquery_path. Bypass the temp table and translate the underlying
      // path directly, then wrap in a LocalAgg to perform the aggregation in Rapid.
      auto &tta = path->temptable_aggregate();
      if (!tta.subquery_path) return true;

      // Hypergraph does not bind the SELECT list to the native temporary
      // table, so it can also stream groups from a costed ART scan. Keep the
      // legacy temporary-table binding contract unchanged.
      AccessPath *aggregate_input = tta.subquery_path;
      ORDER *hash_output_order{nullptr};
      const bool has_grouping_sort = IsGroupingSort(aggregate_input, join);
      const bool can_hash = CanUseHashAggregate(join, thd);
      AccessPath *ordered_input = !legacy_optimizer && has_grouping && can_hash
                                      ? ChooseOrderedAggregateInput(thd, join, aggregate_input, has_grouping_sort)
                                      : nullptr;
      if (ordered_input == nullptr && !legacy_optimizer && has_grouping && has_grouping_sort && can_hash &&
          !PreferSortedAggregateForDictionary(join, aggregate_input)) {
        hash_output_order = aggregate_input->sort().order;
        aggregate_input = aggregate_input->sort().child;
      }

      const bool prefer_ordered_scan = ordered_input != nullptr;
      TranslateState child_state;
      child_state.batch_requested = true;
      if (translate_access_path(&child_state, thd, ordered_input ? ordered_input : aggregate_input, join)) return true;

      if (prefer_ordered_scan && child_state.plan_node && child_state.plan_node->type() == PlanNode::Type::SCAN)
        static_cast<ScanTable *>(child_state.plan_node.get())->has_required_order = true;

      // Native temporary-table bindings are an indivisible physical unit.
      // Limit fallback to this aggregate island instead of the entire query.
      if (child_state.plan_node && child_state.plan_node->type() == PlanNode::Type::MYSQL_NATIVE) {
        make_native_plan(state, path);
        return false;
      }

      const auto [use_hash_aggregate, use_sorted_hash_join] =
          ChooseAggregateStrategy(thd, join, child_state.plan_node, can_hash, has_grouping_sort, prefer_ordered_scan);
      if (has_grouping && !use_hash_aggregate && !use_sorted_hash_join && !prefer_ordered_scan) {
        make_native_plan(state, path);
        return false;
      }

      // Under the legacy optimizer the SELECT list is rebound to the temp
      // table's Fields, so the temp table must stay in the plan. Only the plain
      // single-input hash-aggregate shape is wired for the vectorized
      // temp-table path (VectorizedTemptableAggregateIterator fills that same
      // temp table); anything else keeps core MySQL's iterator.
      const bool legacy_temptable = has_grouping && legacy_optimizer;
      if (legacy_temptable) {
        const bool simple_child =
            child_state.plan_node != nullptr && (child_state.plan_node->type() == PlanNode::Type::SCAN ||
                                                 child_state.plan_node->type() == PlanNode::Type::FILTER);
        // AVG's argument Item is rebound to a temp-table column by the legacy
        // temp-table setup, so the vectorized finalizer (which reads args[0])
        // sees an unpopulated field. Keep any AVG group on the native iterator.
        bool has_avg{false};
        if (join->sum_funcs != nullptr) {
          for (Item_sum **s = join->sum_funcs; *s != nullptr; ++s) {
            if ((*s)->sum_func() == Item_sum::AVG_FUNC) has_avg = true;
          }
        }
        if (!use_hash_aggregate || use_sorted_hash_join || !simple_child || has_avg ||
            join->rollup_state != JOIN::RollupState::NONE || join->having_cond != nullptr) {
          make_native_plan(state, path);
          return false;
        }
      }

      auto node = std::make_unique<LocalAgg>();
      node->original_path = path;
      node->join = const_cast<JOIN *>(join);
      node->olap = UNSPECIFIED_OLAP_TYPE;
      node->is_global = !has_grouping;
      node->strategy = use_hash_aggregate ? AggregateStrategy::HASH : AggregateStrategy::STREAMING;
      node->hash_output_order = use_hash_aggregate ? hash_output_order : nullptr;
      node->streaming_over_sorted_hash = !use_hash_aggregate && use_sorted_hash_join;
      if (legacy_temptable) node->temptable_src = path;

      ORDER *group_order = join ? join->group_list.order : nullptr;
      if (group_order == nullptr && join && join->query_block) group_order = join->query_block->group_list.first;
      if (group_order != nullptr) {
        for (ORDER *group = group_order; group; group = group->next) {
          if (!group->item || !*group->item) continue;
          node->group_by.push_back(*group->item);
        }
      } else if (join != nullptr) {
        // Legacy TEMPTABLE_AGGREGATE has already cleaned group_list. Copy the
        // resolved cached fields before LocalAgg::ToAccessPath rebuilds it.
        for (const Cached_item &cached : join->group_fields) {
          Item *item = cached.get_item();
          if (item == nullptr) continue;
          node->group_by.push_back(item);
        }
      }

      if (join && join->sum_funcs) {
        for (Item_sum **func_ptr = join->sum_funcs; *func_ptr; ++func_ptr) {
          Item_sum *sum_func = *func_ptr;
          if (!sum_func) continue;
          node->aggregates.push_back(sum_func);
        }
      }

      node->estimated_rows = node->is_global ? 1 : SafeRowEstimate(path->num_output_rows());

      // When the child is a HashJoin and there is GROUP BY, insert a Sort
      // on the GROUP BY columns so the streaming aggregate gets ordered input.
      if (has_grouping && !use_hash_aggregate && HasUnorderedHashOutput(child_state.plan_node.get()) &&
          group_order != nullptr && !DeliversGroupOrder(child_state.plan_node.get(), group_order)) {
        auto sort_node = std::make_unique<Sort>();
        sort_node->order = group_order;
        const double sort_rows = static_cast<double>(child_state.plan_node ? child_state.plan_node->estimated_rows : 0);
        const double child_cost = child_state.plan_node ? child_state.plan_node->cost : 0.0;
        sort_node->children.push_back(std::move(child_state.plan_node));
        sort_node->estimated_rows = node->estimated_rows;
        sort_node->cost = child_cost + (sort_rows > 1 ? sort_rows * (1.0 + std::log2(sort_rows)) *
                                                            RapidCostConstants::kVectorCpuPerRow
                                                      : sort_rows * RapidCostConstants::kVectorCpuPerRow);
        node->children.push_back(std::move(sort_node));
      } else {
        node->children.push_back(std::move(child_state.plan_node));
      }
      node->cost = path->cost();

      if (!thd->lex->using_hypergraph_optimizer() && join && join->having_cond) {
        auto having_filter = std::make_unique<Filter>();
        having_filter->condition = join->having_cond;
        having_filter->cost = path->cost();
        having_filter->estimated_rows = SafeRowEstimate(path->num_output_rows());
        having_filter->children.push_back(std::move(node));
        state->plan_node = std::move(having_filter);
      } else {
        state->plan_node = std::move(node);
      }

      state->state_map = child_state.state_map;
      return false;
    } break;
    case AccessPath::AGGREGATE: {
      bool has_grouping = HasGrouping(join);
      auto &agg_ap = path->aggregate();
      AccessPath *aggregate_child = agg_ap.child;
      ORDER *hash_output_order{nullptr};
      const bool has_grouping_sort = IsGroupingSort(aggregate_child, join);

      // A complete pre-grouping sort supplies the exact order to restore
      // after hashing. Keep legacy temporary-table and index orders intact.
      ORDER *grouping_order =
          has_grouping_sort && thd->lex->using_hypergraph_optimizer() ? aggregate_child->sort().order : nullptr;
      const bool can_hash = CanUseHashAggregate(join, thd, grouping_order);
      AccessPath *ordered_input = has_grouping && can_hash
                                      ? ChooseOrderedAggregateInput(thd, join, aggregate_child, has_grouping_sort)
                                      : nullptr;
      // A filter retains the order of its input. In particular, do not
      // replace an ordered composite scan by a rowid scan and then hand
      // those unordered rows to a native streaming aggregate at low memory.
      const bool filtered_order =
          aggregate_child->type == AccessPath::FILTER && IsGroupOrderedIndexScan(aggregate_child->filter().child, join);
      if (filtered_order) {
        const auto &scan = aggregate_child->filter().child->index_scan();
        const unsigned long need = HA_READ_ORDER | (scan.reverse ? HA_READ_PREV : HA_READ_NEXT);
        if (scan.table->part_info || (scan.table->file->index_flags(scan.idx, 0, true) & need) != need) {
          make_native_plan(state, path);
          return false;
        }
        ordered_input = aggregate_child;
      }

      const bool prefer_ordered_scan = ordered_input != nullptr;
      const bool prefer_sorted_dictionary =
          !prefer_ordered_scan && has_grouping_sort && PreferSortedAggregateForDictionary(join, aggregate_child);
      if (prefer_ordered_scan) {
        aggregate_child = ordered_input;
      } else if (has_grouping && can_hash && has_grouping_sort && !prefer_sorted_dictionary) {
        hash_output_order = aggregate_child->sort().order;
        aggregate_child = aggregate_child->sort().child;
      }

      TranslateState child_state;
      child_state.batch_requested = true;
      if (translate_access_path(&child_state, thd, aggregate_child, join)) return true;

      if (filtered_order) {
        auto *filter = child_state.plan_node.get();
        if (!filter || filter->type() != PlanNode::Type::FILTER || filter->children.size() != 1 ||
            !filter->children[0] || filter->children[0]->type() != PlanNode::Type::SCAN) {
          make_native_plan(state, path);
          return false;
        }
        static_cast<ScanTable *>(filter->children[0].get())->has_required_order = true;
      }

      if (prefer_ordered_scan && child_state.plan_node && child_state.plan_node->type() == PlanNode::Type::SCAN)
        static_cast<ScanTable *>(child_state.plan_node.get())->has_required_order = true;

      if (child_state.plan_node && child_state.plan_node->type() == PlanNode::Type::MYSQL_NATIVE) {
        make_native_plan(state, path);
        return false;
      }

      // MySQL already proved the order for a streaming AGGREGATE over
      // this nested loop. Its sort may omit functionally dependent keys.
      // Reuse that proof only if the same outer sort and loop survive
      // translation and all grouping expressions use the outer input.
      // Keep removable sorts eligible for hash aggregation, particularly
      // on semijoins where sorting the unfiltered input can be expensive.
      const auto *child = child_state.plan_node.get();
      const auto *outer =
          agg_ap.child->type == AccessPath::NESTED_LOOP_JOIN ? agg_ap.child->nested_loop_join().outer : nullptr;
      const table_map group_tables = GroupingTableMap(join);
      const bool sorted_loop =
          has_grouping && agg_ap.olap != ROLLUP_TYPE && outer && outer->type == AccessPath::SORT &&
          agg_ap.child->nested_loop_join().join_type == JoinType::INNER && !outer->sort().remove_duplicates &&
          outer->sort().limit == HA_POS_ERROR && child && child->type() == PlanNode::Type::NESTED_LOOP_JOIN &&
          child->original_path == agg_ap.child && !child->children.empty() && child->children.front() &&
          child->children.front()->type() == PlanNode::Type::SORT && child->children.front()->original_path == outer &&
          !IsGroupingSortNode(static_cast<const Sort *>(child->children.front().get()), join) && group_tables &&
          !(group_tables & ~Utils::get_tablescovered(outer));
      const auto [use_hash_aggregate, use_sorted_hash_join] =
          ChooseAggregateStrategy(thd, join, child_state.plan_node, can_hash && !sorted_loop, has_grouping_sort,
                                  prefer_ordered_scan, prefer_sorted_dictionary);
      // A grouping sort that already sits below the aggregate can feed a
      // streaming aggregate directly, whether or not a join sits under it.
      // Restricting this to join pipelines forced every single-table GROUP BY
      // on a non-hash-aggregable shape (string group key, AVG on a non-DOUBLE
      // column) into a full native fallback -- which, via make_native_plan(),
      // also dragged the leaf table scan back to row-at-a-time execution. The
      // Rapid streaming aggregate is exact for every type, and the sorted
      // vectorized scan/filter pipeline underneath stays offloaded.
      const bool use_grouping_sort = has_grouping_sort;
      // A nested loop emits its rows in outer order, so an ordering established below the join
      // survives it just as it survives a probe-order-preserving hash join. MySQL only puts a
      // streaming AGGREGATE over a join with no intervening Sort when it has proven the input
      // already arrives on the group key -- TPC-H Q11 gets that order from the PARTSUPP
      // primary-key scan driving the join, which is why its plan has a "Group aggregate" and no
      // sort. Without this the aggregate fell back to make_native_plan(), and because that
      // fallback replaces the whole subtree it took the join island with it: the query ran
      // 160k x 200 row comparisons natively over InnoDB and timed out at 150 s, even though each
      // half on its own finished in 0.4 s. HasUnorderedHashOutput() still rejects the shape if
      // anything below the loop reorders rows.
      // A semijoin only removes outer rows. A grouping sort immediately on
      // its outer input restores order even after an unordered hash join.
      const bool sorted_semi = aggregate_child->type == AccessPath::NESTED_LOOP_JOIN &&
                               aggregate_child->nested_loop_join().join_type == JoinType::SEMI &&
                               IsGroupingSort(aggregate_child->nested_loop_join().outer, join);
      const bool use_ordered_nested_loop =
          child_state.plan_node != nullptr && child_state.plan_node->type() == PlanNode::Type::NESTED_LOOP_JOIN &&
          (sorted_loop || sorted_semi || !HasUnorderedHashOutput(child_state.plan_node.get()));
      if (has_grouping && !use_hash_aggregate && !use_sorted_hash_join && !use_grouping_sort &&
          !use_ordered_nested_loop && !prefer_ordered_scan) {
        make_native_plan(state, path);
        return false;
      }

      bool is_rollup = (agg_ap.olap == ROLLUP_TYPE);

      auto node = std::make_unique<LocalAgg>();
      node->original_path = path;
      node->join = const_cast<JOIN *>(join);
      node->olap = agg_ap.olap;
      node->can_hash_sorted_loop = sorted_loop && can_hash;
      node->is_global = !(has_grouping || is_rollup);
      node->strategy = use_hash_aggregate ? AggregateStrategy::HASH : AggregateStrategy::STREAMING;
      node->hash_output_order = use_hash_aggregate ? hash_output_order : nullptr;
      node->streaming_over_sorted_hash = !use_hash_aggregate && use_sorted_hash_join;
      // A separate final sort orders the groups that survive HAVING.
      // Expression keys still need the removed sort's key descriptor.
      if (grouping_order && use_hash_aggregate && !is_rollup && join->having_cond && join->query_block &&
          join->query_block->order_list.elements && !join->query_block->has_windows() &&
          !join->query_block->select_limit && !QueryOrderMayDependOnGroupingSort(join)) {
        bool fields_only = true;
        for (ORDER *key = grouping_order; key; key = key->next) {
          if ((*key->item)->real_item()->type() != Item::FIELD_ITEM) fields_only = false;
        }
        if (fields_only) {
          node->hash_output_order = nullptr;
          node->requires_hash_grouping = true;
        }
      }
      // Keep the grouping sort as a replay path. Only bypass it when no
      // consumer can depend on its order and all keys are direct fields.
      if (grouping_order && !is_rollup && !use_hash_aggregate && join->sum_funcs && join->sum_funcs[0] &&
          !join->sum_funcs[1] && !join->query_block->has_windows() && !QueryOrderMayDependOnGroupingSort(join)) {
        Item_sum *sum = join->sum_funcs[0];
        node->try_parallel_distinct = sum->sum_func() == Item_sum::COUNT_DISTINCT_FUNC && sum->arg_count == 1 &&
                                      sum->get_arg(0)->real_item()->type() == Item::FIELD_ITEM;
        for (ORDER *key = grouping_order; key; key = key->next) {
          if ((*key->item)->real_item()->type() != Item::FIELD_ITEM) node->try_parallel_distinct = false;
        }
      }

      ORDER *group_order = join ? join->group_list.order : nullptr;
      if (group_order == nullptr && join && join->query_block) group_order = join->query_block->group_list.first;

      if (!thd->lex->using_hypergraph_optimizer() && join != nullptr && !join->group_fields.is_empty()) {
        // Legacy GROUP BY can already name a later output slice. Cached Items
        // describe this aggregate's physical input; retain their reversed order.
        for (const Cached_item &cached : join->group_fields) node->group_by.push_back(cached.get_item());

        std::reverse(node->group_by.begin(), node->group_by.end());
      } else if (group_order != nullptr) {
        for (ORDER *group = group_order; group; group = group->next) {
          if (!group->item || !*group->item) continue;
          // Keep the ROLLUP wrapper: LocalAgg::ToAccessPath()/PrepareAggregateFields()
          // rebuild JOIN::group_fields from these Items, and the rollup switcher
          // needs the wrapped form.
          node->group_by.push_back(*group->item);
        }
      } else if (join != nullptr) {
        // group_list can be consumed by either MySQL optimizer before Rapid
        // translates the final AccessPath. group_fields is the resolved
        // physical grouping property shared by both optimizer frontends.
        for (const Cached_item &cached : join->group_fields) {
          Item *item = cached.get_item();
          if (item == nullptr) continue;
          node->group_by.push_back(item);
        }
      }

      // Hash output must retain a consumed index ordering just as it retains
      // a removed grouping Sort. Otherwise LIMIT above GROUP BY can return an
      // arbitrary subset, even though the scan itself still runs backwards.
      // A block without an order consumer can skip reconstruction even
      // when the grouping includes fields beyond a unique index prefix.
      const bool unordered_block = thd->lex->using_hypergraph_optimizer() && join && join->query_block &&
                                   !join->query_block->order_list.elements && !join->query_block->select_limit &&
                                   !join->query_block->has_windows();
      const bool unordered_derived = unordered_block && join->query_expression()->derived_table;
      // A rowid scan no longer delivers the grouping order required by
      // native streaming fallback. Keep the spill-capable hash aggregate.
      if (use_hash_aggregate && has_grouping && aggregate_child->type == AccessPath::INDEX_SCAN && child &&
          child->type() == PlanNode::Type::SCAN && !static_cast<const ScanTable *>(child)->has_required_order)
        node->requires_hash_grouping = true;
      if (use_hash_aggregate && !unordered_block && node->hash_output_order == nullptr &&
          aggregate_child->type == AccessPath::INDEX_SCAN && aggregate_child->index_scan().use_order) {
        const auto &scan = aggregate_child->index_scan();
        const KEY &key_info = scan.table->key_info[scan.idx];
        ORDER **tail = &node->hash_output_order;
        size_t covered{0};
        for (uint k = 0; k < key_info.actual_key_parts && covered < node->group_by.size(); ++k) {
          Item *matching{nullptr};
          for (Item *item : node->group_by) {
            Item *real = item->real_item();
            if (real->type() == Item::FIELD_ITEM &&
                down_cast<Item_field *>(real)->field == key_info.key_part[k].field) {
              matching = real;
              break;
            }
          }
          if (!matching) break;

          auto *order = new (thd->mem_root) ORDER();
          order->item_initial = matching;
          const bool descending = scan.reverse != ((key_info.key_part[k].key_part_flag & HA_REVERSE_SORT) != 0);
          order->direction = descending ? ORDER_DESC : ORDER_ASC;
          *tail = order;
          tail = &order->next;
          ++covered;
        }
        if (covered != node->group_by.size()) {
          make_native_plan(state, path);
          return false;
        }
      }

      if (join && join->sum_funcs) {
        for (Item_sum **func_ptr = join->sum_funcs; *func_ptr; ++func_ptr) {
          Item_sum *sum_func = *func_ptr;
          if (!sum_func) continue;

          node->aggregates.push_back(sum_func);
        }
      }

      // A selective filter on a secondary index otherwise gathers every
      // row in key order. Sort only survivors, retaining an explicit order
      // even if the aggregate or its input falls back to row transport.
      bool sort_filtered_input{false};
      if (filtered_order && group_order && unordered_derived && can_hash &&
          !aggregate_child->filter().condition->is_non_deterministic()) {
        const auto *scan = aggregate_child->filter().child;
        const double selected = aggregate_child->num_output_rows();
        sort_filtered_input = static_cast<uint>(scan->index_scan().idx) != scan->index_scan().table->s->primary_key &&
                              selected > 0 && selected * 2 < scan->num_output_rows();
        if (sort_filtered_input)
          static_cast<ScanTable *>(child_state.plan_node->children[0].get())->has_required_order = false;
      }

      // is_global == true: return 1 rows , is_global == false: by MySQL optimizer
      node->estimated_rows = node->is_global ? 1 : SafeRowEstimate(path->num_output_rows());

      // Unsupported aggregate shapes keep the ordered streaming fallback.
      if (sort_filtered_input || (has_grouping && !sorted_loop && !use_hash_aggregate && group_order != nullptr &&
                                  HasUnorderedHashOutput(child_state.plan_node.get()) &&
                                  !DeliversGroupOrder(child_state.plan_node.get(), group_order))) {
        auto sort_node = std::make_unique<Sort>();
        sort_node->order = group_order;
        const double sort_rows = static_cast<double>(child_state.plan_node ? child_state.plan_node->estimated_rows : 0);
        const double child_cost = child_state.plan_node ? child_state.plan_node->cost : 0.0;
        sort_node->children.push_back(std::move(child_state.plan_node));
        sort_node->estimated_rows = sort_filtered_input ? aggregate_child->num_output_rows() : node->estimated_rows;
        sort_node->cost = child_cost + (sort_rows > 1 ? sort_rows * (1.0 + std::log2(sort_rows)) *
                                                            RapidCostConstants::kVectorCpuPerRow
                                                      : sort_rows * RapidCostConstants::kVectorCpuPerRow);
        node->children.push_back(std::move(sort_node));
      } else {
        node->children.push_back(std::move(child_state.plan_node));
      }
      node->cost = path->cost();

      // HAVING（greedy optimization
      if (!thd->lex->using_hypergraph_optimizer() && join && join->having_cond) {
        auto having_filter = std::make_unique<Filter>();
        having_filter->condition = join->having_cond;
        having_filter->cost = path->cost();
        having_filter->estimated_rows = SafeRowEstimate(path->num_output_rows());
        having_filter->children.push_back(std::move(node));
        state->plan_node = std::move(having_filter);
      } else {
        state->plan_node = std::move(node);
      }

      state->state_map = child_state.state_map;
      return false;
    } break;
    case AccessPath::REMOVE_DUPLICATES: {
      const auto &dedup = path->remove_duplicates();
      // Adjacency must be established by an explicit sort. An index order
      // alone may be lost when translating the underlying join.
      if (!thd->lex->using_hypergraph_optimizer() || dedup.child->type != AccessPath::SORT ||
          dedup.child->sort().limit != HA_POS_ERROR || dedup.group_items_size != 1 ||
          dedup.group_items[0]->real_item()->type() != Item::FIELD_ITEM) {
        make_native_plan(state, path);
        return false;
      }
      TranslateState input;
      input.batch_requested = true;
      if (translate_access_path(&input, thd, dedup.child, join)) return true;
      auto node = std::make_unique<RemoveDuplicates>();
      node->original_path = path;
      node->estimated_rows = SafeRowEstimate(path->num_output_rows());
      node->cost = path->cost();
      node->children.push_back(std::move(input.plan_node));
      state->plan_node = std::move(node);
      state->state_map = input.state_map;
      return false;
    }
    case AccessPath::SORT: {
      auto &sort_ap = path->sort();
      // Hypergraph finalization only fills this bitmap for rowid sorts.
      // Addon-field sorts retain their rows and require no handler rowids;
      // initialize the otherwise unspecified member before testing it below.
      if (sort_ap.filesort != nullptr && sort_ap.filesort->using_addon_fields()) sort_ap.tables_to_get_rowid_for = 0;

      TranslateState child_state;
      child_state.batch_requested = Executor::VectorizedSortIterator::CanVectorize(
                                        sort_ap.filesort, sort_ap.unwrap_rollup, sort_ap.tables_to_get_rowid_for) ||
                                    (state->batch_requested && IsGroupingSort(path, join));
      if (translate_access_path(&child_state, thd, sort_ap.child, join)) {
        return true;
      }
      ha_rows limit = sort_ap.limit;
      bool is_topn = (limit != HA_POS_ERROR);
      if (is_topn) {
        auto node = std::make_unique<TopN>();
        node->original_path = path;
        node->filesort = sort_ap.filesort;
        node->order = sort_ap.order;
        node->limit = limit;
        node->children.push_back(std::move(child_state.plan_node));
        node->cost = path->cost();
        node->estimated_rows = std::min(SafeRowEstimate(path->num_output_rows()), limit);

        state->plan_node = std::move(node);
      } else {
        auto node = std::make_unique<Sort>();
        node->original_path = path;
        node->filesort = sort_ap.filesort;
        node->order = sort_ap.order;
        node->limit = HA_POS_ERROR;
        node->remove_duplicates = sort_ap.remove_duplicates;
        node->unwrap_rollup = sort_ap.unwrap_rollup;
        node->force_sort_rowids = sort_ap.force_sort_rowids;
        node->tables_to_get_rowid_for = sort_ap.tables_to_get_rowid_for;
        node->children.push_back(std::move(child_state.plan_node));
        node->cost = path->cost();
        node->estimated_rows = SafeRowEstimate(path->num_output_rows());
        state->plan_node = std::move(node);
      }
      state->state_map = child_state.state_map;
      return false;
    } break;
    case AccessPath::REF:
    case AccessPath::REF_OR_NULL:
    case AccessPath::EQ_REF: {
      if (state->batch_requested && Executor::SelectVectorizedLookup(thd, path, state->costed_batch_lookup)) {
        auto node = std::make_unique<RefLookup>();
        node->costed_batch_consumer = state->costed_batch_lookup;
        node->original_path = path;
        node->cost = path->cost();
        node->estimated_rows = SafeRowEstimate(path->num_output_rows());
        state->plan_node = std::move(node);
        state->state_map = Utils::get_tablescovered(path);
        return false;
      }
      // Normally an EQ_REF inner is rewritten to an INDEX_SCAN by the enclosing
      // join before it reaches here. It can still arrive directly (e.g. as a
      // join's outer/probe input, or a wrapper's child), and returning success
      // without producing a plan node leaves the parent holding a null child
      // (crash in HashJoin::ToAccessPath). Emit a native node instead.
      make_native_plan(state, path);
      return false;
    } break;
    case AccessPath::ZERO_ROWS:
    case AccessPath::ZERO_ROWS_AGGREGATED:
    case AccessPath::FAKE_SINGLE_ROW: {
      auto node = std::make_unique<ZeroRows>();
      node->original_path = path;
      node->rows_returned = (path->type == AccessPath::FAKE_SINGLE_ROW) ? 1 : 0;

      state->filter.zero_row_state_map = Utils::get_tablescovered(path);
      state->plan_node = std::move(node);
      state->state_map = Utils::get_tablescovered(path);
    } break;

    case AccessPath::MATERIALIZE: {
      // Materialize can be：
      // 1. Derived table / CTE
      // 2. Subquery materialization
      // 3. Window function materialization
      auto &mat = path->materialize();
      if (state->batch_requested && Executor::VectorizedMaterializeIterator::CanVectorize(path) &&
          !thd->lex->using_hypergraph_optimizer()) {
        // Keep SQL's operand bindings intact. Only the completed result is
        // cached as Rapid columns before a consumer can initialize a probe.
        auto node = std::make_unique<MaterializeDerived>();
        node->original_path = path;
        node->tmp_table = mat.param->table;
        node->batch_output_requested = true;
        node->cost = path->cost();
        node->estimated_rows = SafeRowEstimate(path->num_output_rows());
        state->plan_node = std::move(node);
        state->state_map = Utils::get_tablescovered(path);
        return false;
      }
      bool is_cte = (mat.param->cte != nullptr);
      bool is_derived = (!is_cte && mat.param->unit != nullptr);
      if (is_cte) {
        Common_table_expr *cte = mat.param->cte;
        TABLE *tmp_table = mat.param->table;
        if (!tmp_table) {
          make_native_plan(state, path);
          return false;
        }
        for (Field **field_ptr = tmp_table->field; *field_ptr; ++field_ptr) {
          Field *field = *field_ptr;
          if (field->is_hidden_by_system() || field->is_hidden_by_user()) continue;
        }

        std::vector<std::unique_ptr<PlanNode>> inner_plans;
        for (size_t i = 0; i < mat.param->m_operands.size(); ++i) {
          const auto &operand = mat.param->m_operands[i];
          Plan operand_plan;
          if (operand.subquery_path) {
            TranslateState operand_state;
            operand_state.batch_requested = state->batch_requested;
            if (!translate_access_path(&operand_state, thd, operand.subquery_path, operand.join))
              operand_plan = std::move(operand_state.plan_node);
          }
          // Preserve one-to-one indexing with MaterializePathParameters::m_operands.
          inner_plans.push_back(std::move(operand_plan));
        }

        auto cte_node = std::make_unique<MaterializeCTE>();
        cte_node->original_path = path;
        cte_node->cte_name = cte ? std::string(cte->name.str, cte->name.length) : "unnamed_cte";
        cte_node->tmp_table = tmp_table;
        for (auto &plan : inner_plans) {
          cte_node->inner_plans.push_back(std::move(plan));
        }

        cte_node->cost = path->cost();
        cte_node->estimated_rows = SafeRowEstimate(path->num_output_rows());
        cte_node->is_recursive = (cte && cte->recursive);

        if (mat.param->limit_rows != HA_POS_ERROR) cte_node->limit = mat.param->limit_rows;

        state->plan_node = std::move(cte_node);
        state->state_map = Utils::get_tablescovered(path);

        return false;
      } else if (is_derived) {
        // Legacy materialization retains temporary-table Item/Field bindings
        // that MaterializeDerived does not currently reproduce.  Executing
        // the rewritten node can collapse a grouped derived table to one row.
        if (!thd->lex->using_hypergraph_optimizer()) {
          make_native_plan(state, path);
          return false;
        }
        Query_expression *unit = mat.param->unit;
        TABLE *tmp_table = mat.param->table;
        if (!unit || !tmp_table) {
          make_native_plan(state, path);
          return false;
        }

        std::vector<std::unique_ptr<PlanNode>> inner_plans;
        for (size_t i = 0; i < mat.param->m_operands.size(); ++i) {
          const auto &operand = mat.param->m_operands[i];
          Plan operand_plan;
          if (operand.subquery_path) {
            TranslateState operand_state;
            operand_state.batch_requested = state->batch_requested;
            if (!translate_access_path(&operand_state, thd, operand.subquery_path, operand.join))
              operand_plan = std::move(operand_state.plan_node);
          }
          // Preserve one-to-one indexing with MaterializePathParameters::m_operands.
          inner_plans.push_back(std::move(operand_plan));
        }

        auto derived_node = std::make_unique<MaterializeDerived>();
        derived_node->batch_output_requested = state->batch_requested;
        derived_node->original_path = path;
        derived_node->tmp_table = tmp_table;

        for (auto &plan : inner_plans) {
          derived_node->inner_plans.push_back(std::move(plan));
        }

        derived_node->cost = path->cost();
        derived_node->estimated_rows = SafeRowEstimate(path->num_output_rows());

        // UNION
        derived_node->has_union = (mat.param->m_operands.size() > 1);
        derived_node->is_union_distinct =
            (mat.param->m_operands.size() > 0 && !mat.param->m_operands[0].disable_deduplication_by_hash_field);

        state->plan_node = std::move(derived_node);
        state->state_map = Utils::get_tablescovered(path);

        return false;
      } else {
        auto native = std::make_unique<MySQLNative>();
        native->original_path = path;
        native->cost = path->cost();
        native->estimated_rows = SafeRowEstimate(path->num_output_rows());

        state->plan_node = std::move(native);
        state->state_map = Utils::get_tablescovered(path);
        return false;
      }
      return false;
    } break;
    case AccessPath::WINDOW: {
      const auto &win = path->window();
      TranslateState child_state;
      child_state.batch_requested = state->batch_requested;
      if (translate_access_path(&child_state, thd, win.child, join)) return true;

      // A child that could not be translated leaves nothing to gain, and
      // re-attaching a native island under a rebuilt WINDOW path would only
      // duplicate what make_native_plan() already does correctly.
      if (child_state.plan_node == nullptr || child_state.plan_node->type() == PlanNode::Type::MYSQL_NATIVE) {
        make_native_plan(state, path);
        return false;
      }

      auto node = std::make_unique<WindowFunc>();
      node->original_path = path;
      node->cost = path->cost();
      node->estimated_rows = SafeRowEstimate(path->num_output_rows());
      node->children.push_back(std::move(child_state.plan_node));

      state->plan_node = std::move(node);
      state->state_map = child_state.state_map;
      return false;
    } break;
    case AccessPath::STREAM: {
      // LATERAL correlated subquery, or a query block MySQL streams into its
      // parent. Translate the inner block so Plan-IR passes (ProjectionPruning,
      // PredicatePushDown, ...) can see the correlated predicate (e.g.
      // t_med.grp = a.grp) and mark the outer correlation column as referenced.
      const auto &stream = path->stream();
      TranslateState child_state;
      child_state.batch_requested =
          Executor::VectorizedStreamIterator::CanVectorize(stream.temp_table_param, stream.table, stream.provide_rowid);
      if (translate_access_path(&child_state, thd, stream.child, stream.join)) return true;

      // A correlated block must re-run per outer row, and its predicates read
      // the outer record, which a Rapid scan cannot evaluate. Only independent
      // blocks are rebuilt.
      const bool correlated =
          stream.join != nullptr && stream.join->query_block != nullptr && stream.join->query_block->is_dependent();

      // Once the inner block translated, rebuild it: wrapping it in MySQLNative
      // returned the original STREAM path and ToAccessPath() then cleared
      // `vectorized` over the whole subtree, so an entire query block fell back
      // to row-at-a-time access just because one STREAM sat on top of it.
      if (!correlated && child_state.plan_node != nullptr &&
          child_state.plan_node->type() != PlanNode::Type::MYSQL_NATIVE) {
        auto node = std::make_unique<Stream>();
        node->original_path = path;
        node->cost = path->cost();
        node->estimated_rows = SafeRowEstimate(path->num_output_rows());
        node->children.push_back(std::move(child_state.plan_node));

        state->plan_node = std::move(node);
        state->state_map = child_state.state_map;
        return false;
      }

      // An untranslatable inner block stays native: keep the child reachable for
      // WalkPlan, and let ToAccessPath() return MySQL's original island.
      auto native = std::make_unique<MySQLNative>();
      native->original_path = path;
      native->estimated_rows = SafeRowEstimate(path->num_output_rows());
      if (child_state.plan_node) native->children.push_back(std::move(child_state.plan_node));

      state->plan_node = std::move(native);
      state->state_map = Utils::get_tablescovered(path);
      return false;
    } break;
    default: {
      // if Rapid can not handle, then re-encapsulate to a Fallback node
      auto original = std::make_unique<MySQLNative>();
      original->original_path = path;
      original->estimated_rows = SafeRowEstimate(path->num_output_rows());
      state->plan_node = std::move(original);
      // Report which tables this native island covers, as every other branch
      // does. Without it the map stays 0, and a parent HASH_JOIN testing
      // `grouping_tables & inner_state.state_map` cannot see that the grouping
      // side sits inside the island -- so it silently declines to swap its
      // inputs and loses preserves_probe_order.
      state->state_map = Utils::get_tablescovered(path);
      // no need to transalte anymore, because it's a MySQL AccessPath.
      return false;
    }
  }

  return false;
}

void Optimizer::extract_join_conditions(const RelationalExpression *expr, std::vector<Item *> &out_conditions) {
  if (!expr) return;

  // Delegates to Utils so can_convert_to_hash_join() -- which decides what
  // ModifyNestedLoopJoinCost() charges -- derives the hash key from the identical rules.
  Utils::collect_join_conditions(expr, out_conditions);
}

void Optimizer::extract_post_join_filters(const JoinPredicate *pred, table_map covered_tables,
                                          std::vector<Item *> &out_filters) {
  if (!pred || !pred->expr) return;
  // ON residuals already belong to the hash join's extra conditions. Moving
  // them above OUTER/SEMI/ANTI changes match/existence semantics: in particular
  // it rejects the NULL-complemented row that an outer join must emit.
  if (pred->expr->type != RelationalExpression::INNER_JOIN &&
      pred->expr->type != RelationalExpression::STRAIGHT_INNER_JOIN)
    return;
  walk_relational_expression(pred->expr, [&](const RelationalExpression *expr) {
    for (Item *item : expr->join_conditions) {
      if (!item) continue;

      table_map used = item->used_tables();
      if ((used & covered_tables) == used) {
        if (!ShannonBase::Optimizer::Utils::is_simple_equijoin(item)) out_filters.push_back(item);
      }
    }
    return false;
  });
}

void Optimizer::walk_relational_expression(const RelationalExpression *expr,
                                           std::function<bool(const RelationalExpression *)> func) {
  if (!expr) return;
  if (func(expr)) return;

  // Do NOT recurse into left/right or multi_children.
  //
  // Semantic: each hypergraph edge's RelationalExpression carries its
  // complete predicate set in the top-level join_conditions /
  // equijoin_conditions. Children represent different edges (processed
  // by their own AccessPath nodes).
  //
  // Memory safety: MoveFilterPredicatesIntoHashJoinCondition creates
  // RelationalExpression nodes that only set type / join_conditions /
  // equijoin_conditions — left / right are uninitialized (the struct
  // has no default member initializers for these raw pointers), so
  // reading them yields garbage bytes that may be non-null.
  (void)expr->type;
}

bool Optimizer::handle_outerjoin_zerorows(TranslateState *parent_state, THD *thd, AccessPath *path, const JOIN *join,
                                          TranslateState &inner_state) {
  // The native iterator already implements NULL-complementation for an empty
  // build side. A false Filter above the join would incorrectly remove every
  // outer row, so keep the original physical path until Rapid has a dedicated
  // zero-build outer-join representation.
  (void)thd;
  (void)join;
  parent_state->filter.zero_row_state_map = inner_state.filter.zero_row_state_map;
  make_native_plan(parent_state, path);
  parent_state->state_map = Utils::get_tablescovered(path);
  return false;
}

std::unique_ptr<Imcs::Predicate> Optimizer::convert_item_to_predicate(const THD *thd, const Item *item) {
  if (!item) return nullptr;

  // Handle different Item types
  switch (item->type()) {
    case Item::FUNC_ITEM:
      return convert_func_item_to_predicate(thd, static_cast<Item_func *>(const_cast<Item *>(item)));
    case Item::COND_ITEM:
      return convert_cond_item_to_predicate(thd, static_cast<Item_cond *>(const_cast<Item *>(item)));
    case Item::FIELD_ITEM:
    case Item::INT_ITEM:
    case Item::STRING_ITEM:
    case Item::REAL_ITEM:
    case Item::DECIMAL_ITEM:
      // These are leaf nodes, typically part of a comparison
      // They don't form predicates by themselves
      return nullptr;
    default:  // Unsupported Item type for predicate conversion
      return nullptr;
  }
}

std::unique_ptr<Imcs::Predicate> Optimizer::convert_item_to_predicate(const THD *thd, const Index_lookup *lookup,
                                                                      const TABLE *table) {
  // Note: Index_lookup::key_err is an *execution-time* flag (set by
  // construct_lookup(); true means the key could not be built and the lookup
  // matches nothing). It carries no meaning during optimization, and the old
  // `!lookup->key_err` guard inverted it -- declining exactly the usable
  // lookups. Gate on the structural preconditions only.
  if (!lookup || lookup->key == -1 || lookup->key_parts == 0) return nullptr;

  // Check for impossible NULL references
  if (lookup->impossible_null_ref()) return nullptr;  // This will never match

  KEY *key_info{nullptr};
  if (table && lookup->key >= 0 && lookup->key < (int)table->s->keys) {
    key_info = &table->key_info[lookup->key];
  }

  // If there's only one key part, create a simple equality predicate
  if (lookup->key_parts == 1) {
    Item *item = lookup->items[0];
    // A non-constant item is the documented "dynamic lookup" case (a join
    // condition such as t1.id = t2.id): there is no constant to store, so no
    // simple predicate can be built.
    if (!item || !item->const_item()) return nullptr;

    // Check if this key part has a guard condition
    if (lookup->cond_guards && lookup->cond_guards[0] && !(*lookup->cond_guards[0])) return nullptr;

    // Get target field information from the key
    Field *target_field{nullptr};
    enum_field_types field_type{MYSQL_TYPE_NULL};
    uint32 col_idx{0};
    if (!key_info || !key_info->key_part) return nullptr;

    target_field = key_info->key_part[0].field;
    if (!target_field) return nullptr;

    field_type = target_field->type();
    col_idx = target_field->field_index();
    // Extract the value with target field type for proper conversion
    // This handles type conversion: string -> datetime, int -> datetime, string -> int, etc.
    // A lookup key, not a scan bound: a NULL value needs no bound-lost guard.
    Imcs::PredicateValue value = Imcs::PredicateValue::build_from_item(thd, item, field_type, target_field);

    // Check if this is a NULL-rejecting equality
    bool is_null_rejecting = (lookup->null_rejecting & 1);
    if (is_null_rejecting && value.is_null()) return nullptr;

    return make_predicate(target_field, col_idx, Imcs::PredicateOperator::EQUAL, value, field_type);
  }

  // Multiple key parts - create compound predicate with AND
  auto compound = std::make_unique<Imcs::Compound_Predicate>(Imcs::PredicateOperator::AND);
  bool has_predicates{false};

  for (uint i = 0; i < lookup->key_parts; i++) {
    Item *item = lookup->items[i];
    // Skip dynamic (non-constant) key parts; see the single-key-part case above.
    if (!item || !item->const_item()) continue;

    // Check if this key part has a guard condition
    if (lookup->cond_guards && lookup->cond_guards[i]) {
      if (!(*lookup->cond_guards[i])) continue;  // Guard is off - skip this condition
    }

    // Get target field information from the key
    Field *target_field{nullptr};
    enum_field_types field_type{MYSQL_TYPE_NULL};
    uint32 col_idx{0};
    if (key_info && i < key_info->user_defined_key_parts) {
      target_field = key_info->key_part[i].field;
      if (!target_field) continue;

      field_type = target_field->type();
      col_idx = target_field->field_index();
    } else {
      // No key info - cannot determine target type, skip this part
      continue;
    }

    // Extract value with proper type conversion
    // item is the lookup value, target_field provides the type information
    // A lookup key, not a scan bound: a NULL value needs no bound-lost guard.
    Imcs::PredicateValue value = Imcs::PredicateValue::build_from_item(thd, item, field_type, target_field);

    // Check for NULL-rejecting
    bool is_null_rejecting = (lookup->null_rejecting & (1 << i));
    if (is_null_rejecting && value.is_null()) return nullptr;  // This key part rejects NULL

    // Create equality predicate for this key part
    auto pred = make_predicate(target_field, col_idx, Imcs::PredicateOperator::EQUAL, value, field_type);
    compound->add_child(std::move(pred));
    has_predicates = true;
  }

  if (!has_predicates) return nullptr;
  // If only one predicate was created, return it directly
  if (compound->children.size() == 1)
    return std::move(compound->children[0]);  // Transfer ownership of the single child

  return compound;
}

std::unique_ptr<Imcs::Predicate> Optimizer::convert_sel_arg_to_predicate(const THD *thd, const SEL_ARG *sel_arg,
                                                                         const KEY_PART_INFO *key_part) {
  if (!sel_arg || sel_arg == opt_range::null_element) return nullptr;

  // create root OR container, to build all discrete intervals
  auto or_predicate = std::make_unique<Imcs::Compound_Predicate>(Imcs::PredicateOperator::OR);

  std::function<void(SEL_ARG *)> traverse_rb_tree = [&](SEL_ARG *arg) {
    if (!arg || arg == opt_range::null_element) return;

    // traverse left subtree (discrete intervals in red-black tree are OR relations)
    traverse_rb_tree(arg->left);

    // process current node's interval conditions
    std::unique_ptr<Imcs::Predicate> current_node_pred;
    Field *field = arg->field;
    uint32 col_idx = field->field_index();
    enum_field_types field_type = field->type();

    if (arg->is_null_interval()) {
      // case1: col IS NULL
      current_node_pred = make_predicate(field, col_idx, Imcs::PredicateOperator::IS_NULL,
                                         Imcs::PredicateValue::null_value(), field_type);
    } else if (arg->is_singlepoint()) {
      // case2：col = 10
      Imcs::PredicateValue val = extract_value_from_sel_arg_min(thd, arg, field_type);
      current_node_pred = make_predicate(field, col_idx, Imcs::PredicateOperator::EQUAL, val, field_type);
    } else {
      // case：range: col > 10 AND col <= 20
      uint min_flag = arg->get_min_flag();
      uint max_flag = arg->get_max_flag();
      bool has_min = !(min_flag & NO_MIN_RANGE);
      bool has_max = !(max_flag & NO_MAX_RANGE);

      if (has_min && has_max) {
        Imcs::PredicateValue min_val = extract_value_from_sel_arg_min(thd, arg, field_type);
        Imcs::PredicateValue max_val = extract_value_from_sel_arg_max(thd, arg, field_type);

        // using between if both bounds are inclusive
        if (!(min_flag & NEAR_MIN) && !(max_flag & NEAR_MAX)) {
          current_node_pred = make_predicate(field, col_idx, min_val, max_val, field_type);
        } else {
          auto range_and = std::make_unique<Imcs::Compound_Predicate>(Imcs::PredicateOperator::AND);
          range_and->add_child(make_predicate(
              field, col_idx,
              (min_flag & NEAR_MIN) ? Imcs::PredicateOperator::GREATER_THAN : Imcs::PredicateOperator::GREATER_EQUAL,
              min_val, field_type));
          range_and->add_child(make_predicate(
              field, col_idx,
              (max_flag & NEAR_MAX) ? Imcs::PredicateOperator::LESS_THAN : Imcs::PredicateOperator::LESS_EQUAL, max_val,
              field_type));
          current_node_pred = std::move(range_and);
        }
      } else if (has_min) {
        Imcs::PredicateValue min_val = extract_value_from_sel_arg_min(thd, arg, field_type);
        auto op =
            (min_flag & NEAR_MIN) ? Imcs::PredicateOperator::GREATER_THAN : Imcs::PredicateOperator::GREATER_EQUAL;
        current_node_pred = make_predicate(field, col_idx, op, min_val, field_type);
      } else if (has_max) {
        Imcs::PredicateValue max_val = extract_value_from_sel_arg_max(thd, arg, field_type);
        auto op = (max_flag & NEAR_MAX) ? Imcs::PredicateOperator::LESS_THAN : Imcs::PredicateOperator::LESS_EQUAL;
        current_node_pred = make_predicate(field, col_idx, op, max_val, field_type);
      }
    }

    // processing And link to next key part if exists
    // if current interval is followed by a restriction on the next column, recursively link them
    if (current_node_pred && arg->next_key_part && arg->next_key_part->root) {
      std::unique_ptr<Imcs::Predicate> next_part_pred =
          convert_sel_arg_to_predicate(thd, arg->next_key_part->root, key_part + 1);

      if (next_part_pred) {
        auto multi_col_and = std::make_unique<Imcs::Compound_Predicate>(Imcs::PredicateOperator::AND);
        multi_col_and->add_child(std::move(current_node_pred));
        multi_col_and->add_child(std::move(next_part_pred));
        current_node_pred = std::move(multi_col_and);
      }
    }

    // processing whole predicate and add to OR list
    if (current_node_pred) {
      or_predicate->add_child(std::move(current_node_pred));
    }

    traverse_rb_tree(arg->right);
  };

  traverse_rb_tree(const_cast<SEL_ARG *>(sel_arg));

  // clean up empty OR
  if (or_predicate->children.empty()) return nullptr;  // or_predicate will be automatically destroyed

  // simplify single-node OR
  if (or_predicate->children.size() == 1)
    return std::move(or_predicate->children[0]);  // Transfer ownership of the single child

  return or_predicate;
}

std::unique_ptr<Imcs::Predicate> Optimizer::convert_quick_range_to_predicate(const THD *thd, const QUICK_RANGE *range,
                                                                             const KEY_PART_INFO *key_part) {
  if (!range || !key_part) return nullptr;

  // Get field information
  Field *field = key_part->field;
  if (!field) return nullptr;

  uint32 col_idx = field->field_index();
  enum_field_types field_type = field->type();

  // Extract min and max values from range
  bool has_min = !(range->flag & NO_MIN_RANGE);
  bool has_max = !(range->flag & NO_MAX_RANGE);
  bool min_inclusive = !(range->flag & NEAR_MIN);
  bool max_inclusive = !(range->flag & NEAR_MAX);

  // If we have both min and max, create BETWEEN predicate
  if (has_min && has_max) {
    // Extract values
    Imcs::PredicateValue min_val = Optimizer::extract_value_from_key_part(thd, range->min_key, key_part, field_type);
    Imcs::PredicateValue max_val = Optimizer::extract_value_from_key_part(thd, range->max_key, key_part, field_type);

    // Adjust for inclusive/exclusive bounds
    if (!min_inclusive || !max_inclusive) {
      // If not fully inclusive, create compound predicate
      auto compound = std::make_unique<Imcs::Compound_Predicate>(Imcs::PredicateOperator::AND);
      if (has_min) {
        auto min_op = min_inclusive ? Imcs::PredicateOperator::GREATER_EQUAL : Imcs::PredicateOperator::GREATER_THAN;
        auto min_pred = make_predicate(field, col_idx, min_op, min_val, field_type);
        compound->add_child(std::move(min_pred));
      }

      if (has_max) {
        auto max_op = max_inclusive ? Imcs::PredicateOperator::LESS_EQUAL : Imcs::PredicateOperator::LESS_THAN;
        auto max_pred = make_predicate(field, col_idx, max_op, max_val, field_type);
        compound->add_child(std::move(max_pred));
      }
      return compound;
    } else {
      // Both inclusive - create BETWEEN predicate
      return make_predicate(field, col_idx, min_val, max_val, field_type);
    }
  }

  // Only min bound
  if (has_min) {
    Imcs::PredicateValue min_val = Optimizer::extract_value_from_key_part(thd, range->min_key, key_part, field_type);
    auto op = min_inclusive ? Imcs::PredicateOperator::GREATER_EQUAL : Imcs::PredicateOperator::GREATER_THAN;
    return make_predicate(field, col_idx, op, min_val, field_type);
  }

  // Only max bound
  if (has_max) {
    Imcs::PredicateValue max_val = Optimizer::extract_value_from_key_part(thd, range->max_key, key_part, field_type);
    auto op = max_inclusive ? Imcs::PredicateOperator::LESS_EQUAL : Imcs::PredicateOperator::LESS_THAN;
    return make_predicate(field, col_idx, op, max_val, field_type);
  }

  // No bounds - this shouldn't happen
  return nullptr;
}

/**
 * Extract value from key part buffer
 */
Imcs::PredicateValue Optimizer::extract_value_from_key_part(const THD *thd, const uchar *key_ptr,
                                                            const KEY_PART_INFO *key_part,
                                                            enum_field_types field_type) {
  (void)thd;
  (void)field_type;  // Taken from key_part->field by the shared decoder.
  if (!key_ptr || !key_part || !key_part->field) return Imcs::PredicateValue::null_value();

  if (key_part->null_bit) {
    if (*key_ptr) return Imcs::PredicateValue::null_value();  // NULL flag is set
    ++key_ptr;                                                // Skip NULL byte
  }

  Imcs::PredicateValue value;
  if (!decode_key_value(key_ptr, key_part->field, value)) return Imcs::PredicateValue::null_value();
  return value;
}

/**
 * Extract value from SEL_ARG (single point)
 */
Imcs::PredicateValue Optimizer::extract_value_from_sel_arg(const THD *thd, const SEL_ARG *sel_arg,
                                                           enum_field_types field_type) {
  if (!sel_arg) return Imcs::PredicateValue::null_value();
  // For single point, min and max are the same
  return extract_value_from_sel_arg_min(thd, sel_arg, field_type);
}

/**
 * Extract a bound value from SEL_ARG
 *
 * SEL_ARG::min_value / max_value point at a handler *key image* for the field,
 * prefixed by a one-byte NULL flag when the field is nullable (see
 * SEL_ARG::store_min_value() and is_null_interval() in sql/range_optimizer/tree.h)
 * -- the same layout QUICK_RANGE::min_key/max_key use. Decode it with the same
 * routine instead of reinterpret_cast-ing the buffer.
 */
Imcs::PredicateValue Optimizer::extract_sel_arg_bound(const SEL_ARG *sel_arg, const uchar *bound) {
  if (!sel_arg || !sel_arg->field || !bound) return Imcs::PredicateValue::null_value();

  Field *field = sel_arg->field;
  if (field->is_nullable()) {
    if (*bound) return Imcs::PredicateValue::null_value();  // NULL flag byte set
    ++bound;
  }

  Imcs::PredicateValue value;
  if (!decode_key_value(bound, field, value)) return Imcs::PredicateValue::null_value();
  return value;
}

Imcs::PredicateValue Optimizer::extract_value_from_sel_arg_min(const THD *thd, const SEL_ARG *sel_arg,
                                                               enum_field_types field_type) {
  (void)thd;
  (void)field_type;  // Derived from SEL_ARG::field by the shared decoder.
  return extract_sel_arg_bound(sel_arg, sel_arg ? sel_arg->min_value : nullptr);
}

Imcs::PredicateValue Optimizer::extract_value_from_sel_arg_max(const THD *thd, const SEL_ARG *sel_arg,
                                                               enum_field_types field_type) {
  (void)thd;
  (void)field_type;
  return extract_sel_arg_bound(sel_arg, sel_arg ? sel_arg->max_value : nullptr);
}

/**
 * Convert function Item to predicate (comparison operations)
 */
std::unique_ptr<Imcs::Predicate> Optimizer::convert_func_item_to_predicate(const THD *thd, const Item_func *func) {
  if (!func) return nullptr;

  switch (func->functype()) {
    case Item_func::EQ_FUNC:
      return convert_comparison_to_predicate(thd, func, Imcs::PredicateOperator::EQUAL);
    case Item_func::NE_FUNC:
      return convert_comparison_to_predicate(thd, func, Imcs::PredicateOperator::NOT_EQUAL);
    case Item_func::LT_FUNC:
      return convert_comparison_to_predicate(thd, func, Imcs::PredicateOperator::LESS_THAN);
    case Item_func::LE_FUNC:
      return convert_comparison_to_predicate(thd, func, Imcs::PredicateOperator::LESS_EQUAL);
    case Item_func::GT_FUNC:
      return convert_comparison_to_predicate(thd, func, Imcs::PredicateOperator::GREATER_THAN);
    case Item_func::GE_FUNC:
      return convert_comparison_to_predicate(thd, func, Imcs::PredicateOperator::GREATER_EQUAL);
    case Item_func::BETWEEN:
      return convert_between_to_predicate(thd, static_cast<const Item_func_between *>(func));
    case Item_func::IN_FUNC:
      return convert_in_to_predicate(thd, static_cast<const Item_func_in *>(func));
    case Item_func::ISNULL_FUNC:
      return convert_isnull_to_predicate(thd, func);
    case Item_func::ISNOTNULL_FUNC:
      return convert_isnotnull_to_predicate(thd, func);
    case Item_func::LIKE_FUNC:
      return convert_like_to_predicate(thd, static_cast<const Item_func_like *>(func), false);
    case Item_func::NOT_FUNC: {
      if (func->argument_count() != 1) return nullptr;
      const Item *inner = func->arguments()[0]->real_item();
      if (inner->type() != Item::FUNC_ITEM || down_cast<const Item_func *>(inner)->functype() != Item_func::LIKE_FUNC)
        return nullptr;
      return convert_like_to_predicate(thd, down_cast<const Item_func_like *>(inner), true);
    }
    case Item_func::COND_AND_FUNC:
    case Item_func::COND_OR_FUNC:
      // These should have been handled by convert_cond_item_to_predicate
      return convert_cond_item_to_predicate(thd, static_cast<const Item_cond *>(func));
    default:
      // Unsupported function type
      return nullptr;
  }
}

/**
 * Convert condition Item to compound predicate (AND/OR/NOT)
 */
std::unique_ptr<Imcs::Predicate> Optimizer::convert_cond_item_to_predicate(const THD *thd, const Item_cond *cond) {
  if (!cond) return nullptr;

  Imcs::PredicateOperator op;
  switch (cond->functype()) {
    case Item_func::COND_AND_FUNC:
      op = Imcs::PredicateOperator::AND;
      break;
    case Item_func::COND_OR_FUNC:
      op = Imcs::PredicateOperator::OR;
      break;
    default:
      return nullptr;
  }

  // Create compound predicate
  auto compound = std::make_unique<Imcs::Compound_Predicate>(op);

  // Convert each child
  List_iterator<Item> li(*(const_cast<Item_cond *>(cond)->argument_list()));
  Item *item;
  while ((item = li++)) {
    std::unique_ptr<Imcs::Predicate> child_pred = Optimizer::convert_item_to_predicate(thd, item);
    // A scan may replace the original filter. Dropping even one branch
    // changes the truth set of the whole expression.
    if (!child_pred) return nullptr;
    compound->add_child(std::move(child_pred));
  }

  // If no children were converted, return nullptr
  if (compound->children.empty()) return nullptr;
  return compound;
}

/**
 * Convert comparison operation to Simple_Predicate
 */
std::unique_ptr<Imcs::Predicate> Optimizer::convert_comparison_to_predicate(const THD *thd, const Item_func *func,
                                                                            Imcs::PredicateOperator op) {
  if (func->argument_count() != 2) return nullptr;

  Item *left = func->arguments()[0];
  Item *right = func->arguments()[1];

  // We need one side to be a field reference
  Item_field *field_item{nullptr};
  Item *value_item{nullptr};

  // Only `field OP constant` maps onto a Simple_Predicate. A column-to-column
  // comparison (t.a = t.b, or a join residual) has no constant to store, so it
  // must stay an ordinary Item evaluated by a Filter above the scan. Checking
  // const_item() here is what keeps PredicateValue::build_from_item() from being handed
  // a Field it cannot evaluate.
  if (left->type() == Item::FIELD_ITEM && right->const_item()) {
    field_item = static_cast<Item_field *>(left);
    value_item = right;
  } else if (right->type() == Item::FIELD_ITEM && left->const_item()) {
    field_item = static_cast<Item_field *>(right);
    value_item = left;

    // Swap operator direction if field is on right
    op = swap_operator(op);
  } else {
    // Not a simple `column OP constant` pattern - can't create a simple predicate
    return nullptr;
  }

  if (!field_item->field) return nullptr;

  Field *field = field_item->field;
  uint32 col_idx = field->field_index();
  enum_field_types field_type = field->type();
  if (field_type == MYSQL_TYPE_STRING && field->charset() != &my_charset_bin &&
      (thd->variables.sql_mode & MODE_PAD_CHAR_TO_FULL_LENGTH))
    return nullptr;
  if (field_type == MYSQL_TYPE_STRING || field_type == MYSQL_TYPE_VARCHAR || field_type == MYSQL_TYPE_VAR_STRING) {
    // Assignment coercion is not comparison coercion: VARCHAR = 1 compares
    // numerically in MySQL, so '01' and '1.0' also match. Storage predicates
    // compare strings using the column collation; require that exact domain
    // before converting the constant or removing the original Item filter.
    const auto *comparison = down_cast<const Item_bool_func2 *>(func);
    if (comparison->compare_type() != STRING_RESULT || comparison->compare_collation() != field->charset())
      return nullptr;
  }
  const ExtractedBound bound = extract_bound(thd, value_item, field_type, field);
  if (bound.lost) return nullptr;
  // `col OP NULL` is UNKNOWN for every row, and the vectorized paths take their
  // comparison constant through as_int()/as_double(), where a NULL value reads as
  // 0 -- which would match exactly the rows where the column is zero. Declining
  // the push leaves the Item above the scan to answer it correctly, so the cost
  // is a scan, not a wrong answer.
  if (bound.value.is_null()) return nullptr;
  return make_predicate(field, col_idx, op, bound.value, field_type);
}

/**
 * Convert BETWEEN to predicate
 */
std::unique_ptr<Imcs::Predicate> Optimizer::convert_between_to_predicate(const THD *thd,
                                                                         const Item_func_between *between) {
  if (between->argument_count() != 3) return nullptr;

  Item *field_arg = between->arguments()[0];
  Item *min_arg = between->arguments()[1];
  Item *max_arg = between->arguments()[2];

  if (field_arg->type() != Item::FIELD_ITEM) return nullptr;

  Item_field *field_item = static_cast<Item_field *>(field_arg);
  if (!field_item->field) return nullptr;

  Field *field = field_item->field;
  uint32 col_idx = field->field_index();
  enum_field_types field_type = field->type();

  // Extract min and max values
  const ExtractedBound min_bound = extract_bound(thd, min_arg, field_type, field);
  const ExtractedBound max_bound = extract_bound(thd, max_arg, field_type, field);
  if (min_bound.lost || max_bound.lost) return nullptr;
  // Same reason as the comparison path: a NULL bound must not reach the
  // vectorized comparison, where it would read as 0.
  if (min_bound.value.is_null() || max_bound.value.is_null()) return nullptr;

  // Check if this is NOT BETWEEN
  bool is_negated = between->negated;
  if (is_negated) {
    // NOT BETWEEN: create compound predicate (val < min OR val > max)
    auto compound = std::make_unique<Imcs::Compound_Predicate>(Imcs::PredicateOperator::OR);
    auto less_pred = make_predicate(field, col_idx, Imcs::PredicateOperator::LESS_THAN, min_bound.value, field_type);
    auto greater_pred =
        make_predicate(field, col_idx, Imcs::PredicateOperator::GREATER_THAN, max_bound.value, field_type);

    compound->add_child(std::move(less_pred));
    compound->add_child(std::move(greater_pred));

    return compound;
  } else {
    // BETWEEN: create simple predicate
    return make_predicate(field, col_idx, min_bound.value, max_bound.value, field_type);
  }
}

/**
 * Convert IN to predicate
 */
std::unique_ptr<Imcs::Predicate> Optimizer::convert_in_to_predicate(const THD *thd, const Item_func_in *in_func) {
  if (in_func->argument_count() < 2) return nullptr;

  Item *field_arg = in_func->arguments()[0];
  if (field_arg->type() != Item::FIELD_ITEM) return nullptr;

  Item_field *field_item = static_cast<Item_field *>(field_arg);
  if (!field_item->field) return nullptr;

  Field *field = field_item->field;
  uint32 col_idx = field->field_index();
  enum_field_types field_type = field->type();

  // Extract values from IN list. A NULL element is valid SQL for IN, so these are
  // not run through the bound-lost rule.
  std::vector<Imcs::PredicateValue> values;
  for (uint i = 1; i < in_func->argument_count(); i++) {
    Item *value_item = in_func->arguments()[i];
    Imcs::PredicateValue val = Imcs::PredicateValue::build_from_item(thd, value_item, field_type, field);
    values.push_back(val);
  }

  bool is_negated = in_func->negated;
  return make_predicate(field, col_idx, values, is_negated, field_type);
}

/**
 * Convert IS NULL to predicate
 */
std::unique_ptr<Imcs::Predicate> Optimizer::convert_isnull_to_predicate(const THD *thd, const Item_func *func) {
  if (func->argument_count() != 1) return nullptr;

  Item *arg = func->arguments()[0];
  if (arg->type() != Item::FIELD_ITEM) return nullptr;

  Item_field *field_item = static_cast<Item_field *>(arg);
  if (!field_item->field) return nullptr;

  Field *field = field_item->field;
  uint32 col_idx = field->field_index();
  enum_field_types field_type = field->type();

  return make_predicate(field, col_idx, Imcs::PredicateOperator::IS_NULL, Imcs::PredicateValue::null_value(),
                        field_type);
}

/**
 * Convert IS NOT NULL to predicate
 */
std::unique_ptr<Imcs::Predicate> Optimizer::convert_isnotnull_to_predicate(const THD *thd, const Item_func *func) {
  if (func->argument_count() != 1) return nullptr;

  Item *arg = func->arguments()[0];
  if (arg->type() != Item::FIELD_ITEM) return nullptr;

  Item_field *field_item = static_cast<Item_field *>(arg);
  if (!field_item->field) return nullptr;

  Field *field = field_item->field;
  uint32 col_idx = field->field_index();
  enum_field_types field_type = field->type();

  return make_predicate(field, col_idx, Imcs::PredicateOperator::IS_NOT_NULL, Imcs::PredicateValue::null_value(),
                        field_type);
}

/**
 * Convert LIKE to predicate
 */
std::unique_ptr<Imcs::Predicate> Optimizer::convert_like_to_predicate(const THD *thd, const Item_func_like *like_func,
                                                                      bool is_negated) {
  if (like_func->argument_count() < 2 || !like_func->escape_is_evaluated()) return nullptr;

  Item *field_arg = like_func->arguments()[0]->real_item();
  Item *pattern_arg = like_func->arguments()[1];

  if (field_arg->type() != Item::FIELD_ITEM || !pattern_arg->const_item() || !pattern_arg->may_evaluate_const(thd))
    return nullptr;

  Item_field *field_item = static_cast<Item_field *>(field_arg);
  if (!field_item->field) return nullptr;

  Field *field = field_item->field;
  if (!field->table || !ShannonBase::Utils::Util::is_string(field->type()) ||
      ShannonBase::Utils::Util::is_off_page(field))
    return nullptr;

  if (field->real_type() == MYSQL_TYPE_ENUM || field->real_type() == MYSQL_TYPE_SET) return nullptr;

  const CHARSET_INFO *charset = like_func->compare_collation();
  if (!charset || field->charset() != charset || pattern_arg->collation.collation != charset) return nullptr;
  if (field->type() == MYSQL_TYPE_STRING && (thd->variables.sql_mode & MODE_PAD_CHAR_TO_FULL_LENGTH)) return nullptr;

  auto *rpd_table = Utils::rpd_lookup_func()(field->table);
  if (!rpd_table || field->field_index() >= rpd_table->meta().fields.size() ||
      !rpd_table->meta().fields[field->field_index()].dictionary)
    return nullptr;

  uint32 col_idx = field->field_index();
  enum_field_types field_type = field->type();

  // Compile only the SQL pattern here. Dictionary IDs/masks are execution
  // state and are rebound by the predicate for the current dictionary.
  String buffer;
  String *pattern = pattern_arg->val_str(&buffer);
  if (!pattern || pattern_arg->null_value || thd->is_error()) return nullptr;

  Imcs::PredicateOperator op = is_negated ? Imcs::PredicateOperator::NOT_LIKE : Imcs::PredicateOperator::LIKE;
  return make_predicate(field, col_idx, op, Imcs::PredicateValue(std::string(pattern->ptr(), pattern->length())),
                        field_type, charset, like_func->escape());
}

std::unique_ptr<Imcs::Predicate> Optimizer::convert_range_to_predicate(const QUICK_RANGE *qr, const TABLE *table,
                                                                       int index_no) {
  const KEY *key_info = &table->key_info[index_no];
  std::vector<std::unique_ptr<Imcs::Predicate>> predicates;

  const uchar *min_ptr = qr->min_key;
  const uchar *max_ptr = qr->max_key;
  uint current_offset{0};

  for (unsigned part_idx = 0; part_idx < key_info->user_defined_key_parts; ++part_idx) {
    const KEY_PART_INFO *key_part = &key_info->key_part[part_idx];
    Field *field = key_part->field;
    uint store_length = key_part->store_length;

    bool has_min = (!(qr->flag & NO_MIN_RANGE) && (current_offset < qr->min_length));
    bool has_max = (!(qr->flag & NO_MAX_RANGE) && (current_offset < qr->max_length));
    if (!has_min && !has_max) break;

    bool is_eq = (has_min && has_max && ((qr->flag & EQ_RANGE) || memcmp(min_ptr, max_ptr, store_length) == 0));
    if (is_eq) {
      const uchar *ptr = min_ptr;
      if (field->is_nullable()) {
        if (*ptr) {
          // NULL flag set: this key part is `col IS NULL`. Emit it rather than
          // dropping the restriction and leaving a broader AND behind.
          predicates.push_back(
              Imcs::Predicate_Builder::create_simple(field->field_index(), Imcs::PredicateOperator::IS_NULL,
                                                     Imcs::PredicateValue::null_value(), field->type(), field));
          goto next_part;
        }
        ptr++;
      }
      Imcs::PredicateValue val;
      if (!decode_key_value(ptr, field, val)) return nullptr;
      predicates.push_back(Imcs::Predicate_Builder::create_simple(field->field_index(), Imcs::PredicateOperator::EQUAL,
                                                                  val, field->type(), field));
    } else {
      if (has_min) {
        const uchar *ptr = min_ptr;
        if (field->is_nullable()) {
          if (*ptr) {
            if (qr->flag & NEAR_MIN) {
              predicates.push_back(
                  Imcs::Predicate_Builder::create_simple(field->field_index(), Imcs::PredicateOperator::IS_NOT_NULL,
                                                         Imcs::PredicateValue::null_value(), field->type(), field));
            }
            goto skip_min;
          }
          ptr++;
        }
        Imcs::PredicateValue min_val;
        if (!decode_key_value(ptr, field, min_val)) return nullptr;
        // NEAR_MIN is only valid if this column is the "first range column"
        Imcs::PredicateOperator op =
            (qr->flag & NEAR_MIN) ? Imcs::PredicateOperator::GREATER_THAN : Imcs::PredicateOperator::GREATER_EQUAL;
        predicates.push_back(
            Imcs::Predicate_Builder::create_simple(field->field_index(), op, min_val, field->type(), field));
      }
    skip_min:
      if (has_max) {
        const uchar *ptr = max_ptr;
        if (field->is_nullable()) {
          if (*ptr) goto skip_max;
          ptr++;
        }
        Imcs::PredicateValue max_val;
        if (!decode_key_value(ptr, field, max_val)) return nullptr;
        Imcs::PredicateOperator op =
            (qr->flag & NEAR_MAX) ? Imcs::PredicateOperator::LESS_THAN : Imcs::PredicateOperator::LESS_EQUAL;
        predicates.push_back(
            Imcs::Predicate_Builder::create_simple(field->field_index(), op, max_val, field->type(), field));
      }
    skip_max:
      break;
    }
  next_part:
    min_ptr += store_length;
    max_ptr += store_length;
    current_offset += store_length;
  }
  if (predicates.empty()) return nullptr;
  return (predicates.size() == 1) ? std::move(predicates[0])
                                  : Imcs::Predicate_Builder::create_and(std::move(predicates));
}

bool Optimizer::decode_key_value(const uchar *key_ptr, const Field *field, Imcs::PredicateValue &out_value) {
  Field *mutable_field = const_cast<Field *>(field);
  auto field_type = mutable_field->type();
  // PredicateValue reads temporal cells as integers, losing sub-second digits.
  // Keep precise temporal ranges in the native range iterator.
  if (is_temporal_type(field_type) && field->decimals() != 0) return false;

  if (field_type == MYSQL_TYPE_NEWDECIMAL) {
    auto new_field = down_cast<Field_new_decimal *>(mutable_field);
    my_decimal dec_val;
    if (binary2my_decimal(E_DEC_FATAL_ERROR & ~E_DEC_OVERFLOW, key_ptr, &dec_val, new_field->precision,
                          new_field->decimals(), true) != E_DEC_OK) {
      return false;
    }

    // Keep the exact decimal, the way the Item-constant decoder below already
    // does. This one decodes a range endpoint, and rounding it to double put
    // the boundary on top of a neighbouring value: with DECIMAL(20,2) rows
    // ...67.89 and ...67.90 sharing one double, `> ...67.89` excluded ...67.90
    // as equal and returned nothing, while the identical query against the
    // same table without an index was right -- only the range path rounded.
    StringBuffer<DECIMAL_MAX_STR_LENGTH + 1> str_buf;
    if (my_decimal2string(E_DEC_FATAL_ERROR, &dec_val, &str_buf) != E_DEC_OK) return false;
    out_value = Imcs::PredicateValue(std::string(str_buf.ptr(), str_buf.length()),
                                     ShannonBase::Imcs::PredicateValueType::DECIMAL);
    return true;
  }

  if (ShannonBase::Utils::Util::is_off_page(field)) {
    // Same handler key-image layout as VARCHAR below -- 2 length bytes then
    // the (prefix-truncated) payload -- but a Field_blob must never be pointed
    // at it: val_str() reads a length prefix *and then a pointer* out of the
    // record, so the key bytes get dereferenced as an address. A BLOB key part
    // crashed here on 0x6363...  ('cccc', the row's own payload).
    const uint data_len = static_cast<uint>(uint2korr(key_ptr));
    out_value =
        Imcs::PredicateValue(std::string(reinterpret_cast<const char *>(key_ptr + HA_KEY_BLOB_LENGTH), data_len));
    return true;
  }

  if (field_type == MYSQL_TYPE_VARCHAR || field_type == MYSQL_TYPE_VAR_STRING) {
    // QUICK_RANGE/min_key/max_key use the handler key-image format, where a
    // variable-length key part always starts with HA_KEY_BLOB_LENGTH (2) bytes.
    // A TABLE::record Field_varstring may instead use a one-byte length prefix
    // (e.g. VARCHAR(32) utf8mb4). Pointing Field::val_str() directly at the
    // handler image therefore shifts the payload and creates a bogus residual
    // range predicate. Decode the handler image explicitly.
    const uint data_len = static_cast<uint>(uint2korr(key_ptr));
    if (data_len > field->field_length) return false;
    out_value =
        Imcs::PredicateValue(std::string(reinterpret_cast<const char *>(key_ptr + HA_KEY_BLOB_LENGTH), data_len));
    return true;
  }

  uchar *old_ptr = mutable_field->field_ptr();
  mutable_field->set_field_ptr(const_cast<uchar *>(key_ptr));

  bool decoded{true};
  if (field_type == MYSQL_TYPE_TIMESTAMP || field_type == MYSQL_TYPE_TIMESTAMP2) {
    // The key image and IMCS cell both store UTC epoch seconds. val_int()
    // would instead return a timezone-dependent YYYYMMDDHHMMSS value.
    my_timeval timestamp;
    int warnings{0};
    decoded = !field->get_timestamp(&timestamp, &warnings) && warnings == 0;
    if (decoded) out_value = Imcs::PredicateValue(static_cast<int64_t>(timestamp.m_tv_sec));
  } else if (is_integer_type(field_type) || is_temporal_type(field_type) || field->real_type() == MYSQL_TYPE_ENUM ||
             field->real_type() == MYSQL_TYPE_SET) {
    out_value = Imcs::PredicateValue(static_cast<int64_t>(field->val_int()));
  } else if (is_numeric_type(field_type)) {
    out_value = Imcs::PredicateValue(static_cast<double>(field->val_real()));
  } else if (is_string_type(field_type)) {
    String str_val;
    String *str = field->val_str(&str_val);
    if (str)
      out_value = Imcs::PredicateValue(std::string(str->ptr(), str->length()));
    else
      decoded = false;
  } else {
    // No branch handled this type. Reporting success would hand the caller a
    // default-constructed value and produce a predicate that does not describe
    // the range at all.
    decoded = false;
  }

  mutable_field->set_field_ptr(old_ptr);
  return decoded;
}

Optimizer::ExtractedBound Optimizer::extract_bound(const THD *thd, const Item *item, enum_field_types target_type,
                                                   const Field *target_field) {
  ExtractedBound bound;
  bound.value = Imcs::PredicateValue::build_from_item(thd, item, target_type, target_field);
  bound.lost = bound.value.is_null() && item != nullptr && item->type() != Item::NULL_ITEM;
  return bound;
}

/**
 * Swap comparison operator when operands are reversed
 */
Imcs::PredicateOperator Optimizer::swap_operator(Imcs::PredicateOperator op) {
  switch (op) {
    case Imcs::PredicateOperator::LESS_THAN:
      return Imcs::PredicateOperator::GREATER_THAN;
    case Imcs::PredicateOperator::LESS_EQUAL:
      return Imcs::PredicateOperator::GREATER_EQUAL;
    case Imcs::PredicateOperator::GREATER_THAN:
      return Imcs::PredicateOperator::LESS_THAN;
    case Imcs::PredicateOperator::GREATER_EQUAL:
      return Imcs::PredicateOperator::LESS_EQUAL;
    case Imcs::PredicateOperator::EQUAL:
    case Imcs::PredicateOperator::NOT_EQUAL:
      // These are symmetric
      return op;
    default:
      return op;
  }
}
}  // namespace Optimizer
}  // namespace ShannonBase
