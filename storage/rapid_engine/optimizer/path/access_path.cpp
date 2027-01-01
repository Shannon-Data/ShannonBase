/* Copyright (c) 2018, 2024, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is designed to work with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have either included with
   the program or referenced in the documentation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

   Copyright (c) 2023, Shannon Data AI and/or its affiliates. */

#include "storage/rapid_engine/optimizer/path/access_path.h"

#include <assert.h>
#include <vector>

#include "sql/filesort.h"
#include "sql/pack_rows.h"
#include "sql/sql_executor.h"
#include "sql/sql_optimizer.h"
#include "sql/sql_update.h"
#include "sql/temp_table_param.h"

#include "sql/iterators/basic_row_iterators.h"
#include "sql/iterators/bka_iterator.h"
#include "sql/iterators/composite_iterators.h"
#include "sql/iterators/delete_rows_iterator.h"
#include "sql/iterators/hash_join_iterator.h"
#include "sql/iterators/ref_row_iterators.h"
#include "sql/iterators/row_iterator.h"
#include "sql/iterators/sorting_iterator.h"
#include "sql/iterators/timing_iterator.h"
#include "sql/iterators/window_iterators.h"

#include "sql/join_optimizer/access_path.h"
#include "sql/join_optimizer/bit_utils.h"
#include "sql/join_optimizer/cost_model.h"
#include "sql/join_optimizer/estimate_selectivity.h"
#include "sql/join_optimizer/overflow_bitset.h"
#include "sql/join_optimizer/relational_expression.h"
#include "sql/join_optimizer/walk_access_paths.h"
#include "sql/mem_root_array.h"
#include "sql/pack_rows.h"
#include "sql/range_optimizer/geometry_index_range_scan.h"
#include "sql/range_optimizer/group_index_skip_scan.h"
#include "sql/range_optimizer/group_index_skip_scan_plan.h"
#include "sql/range_optimizer/index_merge.h"
#include "sql/range_optimizer/index_range_scan.h"
#include "sql/range_optimizer/index_skip_scan.h"
#include "sql/range_optimizer/index_skip_scan_plan.h"
#include "sql/range_optimizer/range_optimizer.h"
#include "sql/range_optimizer/reverse_index_range_scan.h"
#include "sql/range_optimizer/rowid_ordered_retrieval.h"

#include "storage/rapid_engine/executor/iterators/aggregate_iterator.h"
#include "storage/rapid_engine/executor/iterators/filter_iterator.h"
#include "storage/rapid_engine/executor/iterators/hash_join_iterator.h"
#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/executor/iterators/limit_iterator.h"
#include "storage/rapid_engine/executor/iterators/materialize_iterator.h"
#include "storage/rapid_engine/executor/iterators/nested_loop_iterator.h"
#include "storage/rapid_engine/executor/iterators/remove_duplicates_iterator.h"
#include "storage/rapid_engine/executor/iterators/sort_iterator.h"
#include "storage/rapid_engine/executor/iterators/stream_iterator.h"
#include "storage/rapid_engine/executor/iterators/table_scan_iterator.h"
#include "storage/rapid_engine/executor/iterators/window_iterator.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"  // ha_rapid, for explain_extra
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/optimizer/utils.h"
#include "storage/rapid_engine/optimizer/writable_access_path.inc"  //RapidScanParameters
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Optimizer {
using pack_rows::TableCollection;

class IteratorBindingTransaction {
 public:
  IteratorBindingTransaction() = default;
  IteratorBindingTransaction(const IteratorBindingTransaction &) = delete;
  IteratorBindingTransaction &operator=(const IteratorBindingTransaction &) = delete;

  ~IteratorBindingTransaction() {
    if (m_committed) return;

    for (auto it = m_sort_bindings.rbegin(); it != m_sort_bindings.rend(); ++it) {
      if (it->remove_duplicates) {
        it->table->duplicate_removal_iterator = it->old_value;
      } else {
        it->table->sorting_iterator = it->old_value;
      }
    }

    for (auto it = m_path_bindings.rbegin(); it != m_path_bindings.rend(); ++it) {
      it->path->iterator = it->old_value;
    }
  }

  void BindPath(AccessPath *path, RowIterator *iterator) {
    m_path_bindings.push_back({path, path->iterator});
    path->iterator = iterator;
  }

  void BindSort(TABLE *table, bool remove_duplicates, SortingIterator *iterator) {
    SortingIterator *old_value = remove_duplicates ? table->duplicate_removal_iterator : table->sorting_iterator;
    m_sort_bindings.push_back({table, remove_duplicates, old_value});

    if (remove_duplicates) {
      table->duplicate_removal_iterator = iterator;
    } else {
      table->sorting_iterator = iterator;
    }
  }

  void Commit() { m_committed = true; }

 private:
  struct PathBinding {
    AccessPath *path;
    RowIterator *old_value;
  };

  struct SortBinding {
    TABLE *table;
    bool remove_duplicates;
    SortingIterator *old_value;
  };

  std::vector<PathBinding> m_path_bindings;
  std::vector<SortBinding> m_sort_bindings;
  bool m_committed{false};
};

struct IteratorToBeCreated {
  AccessPath *path{nullptr};
  JOIN *join{nullptr};
  bool eligible_for_batch_mode;
  unique_ptr_destroy_only<RowIterator> *destination;
  Bounds_checked_array<unique_ptr_destroy_only<RowIterator>> children;

  bool existence_only{false};
  double outer_rows{-1.0}, inner_rows{-1.0};

  void AllocChildren(MEM_ROOT *mem_root, int num_children) {
    children = Bounds_checked_array<unique_ptr_destroy_only<RowIterator>>::Alloc(mem_root, num_children);
  }
};

void SetupJobsForChildren(MEM_ROOT *mem_root, AccessPath *child, JOIN *join, bool eligible_for_batch_mode,
                          IteratorToBeCreated *job, Mem_root_array<IteratorToBeCreated> *todo) {
  // Make jobs for the child, and we'll return to this job later.
  job->AllocChildren(mem_root, 1);
  todo->push_back(*job);
  todo->push_back({child, join, eligible_for_batch_mode, &job->children[0], {}});
}

void SetupJobsForChildren(MEM_ROOT *mem_root, AccessPath *outer, AccessPath *inner, JOIN *join,
                          bool inner_eligible_for_batch_mode, IteratorToBeCreated *job,
                          Mem_root_array<IteratorToBeCreated> *todo) {
  // Make jobs for the children, and we'll return to this job later.
  // Note that we push the inner before the outer job, so that we get
  // left created before right (invalidators in materialization access paths,
  // used in the old join optimizer, depend on this).
  job->AllocChildren(mem_root, 2);
  todo->push_back(*job);
  todo->push_back({inner, join, inner_eligible_for_batch_mode, &job->children[1], {}});
  todo->push_back({outer, join, false, &job->children[0], {}});
}

bool ShouldEnableBatchMode(AccessPath *path) {
  switch (path->type) {
    case AccessPath::TABLE_SCAN:
    case AccessPath::INDEX_SCAN:
    case AccessPath::INDEX_DISTANCE_SCAN:
    case AccessPath::REF:
    case AccessPath::REF_OR_NULL:
    case AccessPath::PUSHED_JOIN_REF:
    case AccessPath::FULL_TEXT_SEARCH:
    case AccessPath::DYNAMIC_INDEX_RANGE_SCAN:
      return true;
    case AccessPath::FILTER:
      if (path->filter().condition->has_subquery()) {
        return false;
      } else {
        return ShouldEnableBatchMode(path->filter().child);
      }
    case AccessPath::SORT:
      return ShouldEnableBatchMode(path->sort().child);
    case AccessPath::EQ_REF:
    case AccessPath::CONST_TABLE:
      // These can read only one row per scan, so batch mode will never be a
      // win (fall through).
    default:
      // All others, in particular joins.
      return false;
  }
}

static AccessPath *FindSingleAccessPathOfType(AccessPath *path, AccessPath::Type type) {
  AccessPath *found_path{nullptr};

  auto func = [type, &found_path](AccessPath *subpath, const JOIN *) {
#ifdef NDEBUG
    constexpr bool fast_exit{true};
#else
    constexpr bool fast_exit{false};
#endif
    if (subpath->type == type) {
      assert(found_path == nullptr);
      found_path = subpath;
      // If not in debug mode, stop as soon as we find the first one.
      if (fast_exit) {
        return true;
      }
    }
    return false;
  };
  // Our users generally want to stop at STREAM or MATERIALIZE nodes,
  // since they are table-oriented and those nodes have their own tables.
  WalkAccessPaths(path, /*join=*/nullptr, WalkAccessPathPolicy::STOP_AT_MATERIALIZATION, func);
  return found_path;
}

static Prealloced_array<TABLE *, 4> GetUsedTables(AccessPath *child, bool include_pruned_tables) {
  Prealloced_array<TABLE *, 4> tables{PSI_NOT_INSTRUMENTED};
  WalkTablesUnderAccessPath(
      child,
      [&tables](TABLE *table) {
        tables.push_back(table);
        return false;
      },
      include_pruned_tables);
  return tables;
}

/**
  If the path is a FILTER path marked that subqueries are to be materialized,
  do so. If not, do nothing.

  It is important that this is not called until the entire plan is ready;
  not just when planning a single query block. The reason is that a query
  block A with materializable subqueries may itself be part of a materializable
  subquery B, so if one calls this when planning A, the subqueries in A will
  irrevocably be materialized, even if that is not the optimal plan given B.
  Thus, this is done when creating iterators.
 */
bool FinalizeMaterializedSubqueries(THD *thd, JOIN *join, AccessPath *path) {
  if (path->type != AccessPath::FILTER || !path->filter().materialize_subqueries) {
    return false;
  }
  return WalkItem(path->filter().condition, enum_walk::POSTFIX, [thd, join](Item *item) {
    if (!is_quantified_comp_predicate(item)) {
      return false;
    }
    Item_in_subselect *item_subs = down_cast<Item_in_subselect *>(item);
    if (item_subs->strategy == Subquery_strategy::SUBQ_MATERIALIZATION) {
      // This subquery is already set up for materialization.
      return false;
    }
    Query_block *qb = item_subs->query_expr()->first_query_block();
    if (!item_subs->subquery_allows_materialization(thd, qb, join->query_block)) {
      return false;
    }
    if (item_subs->finalize_materialization_transform(thd, qb->join)) {
      return true;
    }
    item_subs->create_iterators(thd);
    return false;
  });
}

/**
  Get the tables that are accessed by EQ_REF and can be on the inner side of an
  outer join. These need some extra care in AggregateIterator when handling
  NULL-complemented rows, so that the cache in EQRefIterator is not disturbed by
  AggregateIterator's switching between groups.
 */
static table_map GetNullableEqRefTables(const AccessPath *root_path) {
  table_map tables{0};
  WalkAccessPaths(root_path, /*join=*/nullptr, WalkAccessPathPolicy::STOP_AT_MATERIALIZATION,
                  [&tables](const AccessPath *path, const JOIN *) {
                    if (path->type == AccessPath::EQ_REF) {
                      const auto &param = path->eq_ref();
                      if (param.table->is_nullable() && !param.ref->disable_cache) {
                        tables |= param.table->pos_in_table_list->map();
                      }
                    }
                    return false;
                  });
  return tables;
}

static RowIterator *FindSingleIteratorOfType(AccessPath *path, AccessPath::Type type) {
  AccessPath *found_path = FindSingleAccessPathOfType(path, type);
  if (found_path == nullptr) {
    return nullptr;
  } else {
    return found_path->iterator->real_iterator();
  }
}

static bool IsSimpleBatchMaterializeInput(const AccessPath *path) {
  if (path == nullptr || !path->vectorized) return false;
  switch (path->type) {
    case AccessPath::TABLE_SCAN:
    case AccessPath::INDEX_SCAN:
      return true;
    case AccessPath::FILTER:
      return !(path->filter().condition->used_tables() & (RAND_TABLE_BIT | OUTER_REF_TABLE_BIT)) &&
             !path->filter().condition->has_subquery() && IsSimpleBatchMaterializeInput(path->filter().child);
    case AccessPath::SORT:
      return IsSimpleBatchMaterializeInput(path->sort().child);
    case AccessPath::LIMIT_OFFSET:
      return !path->limit_offset().count_all_rows && !path->limit_offset().reject_multiple_rows &&
             IsSimpleBatchMaterializeInput(path->limit_offset().child);
    default:
      return false;
  }
}

// The resolver represents NOT EXISTS as a left join with a non-null
// literal in the derived projection. Only an unmatched probe can satisfy
// IS NULL on that literal. Duplicates on the build side cannot affect it.
static bool CanStreamAntiBuild(AccessPath *path, Item *condition) {
  if (!path || path->type != AccessPath::HASH_JOIN || !path->vectorized ||
      !is_function_of_type(condition, Item_func::ISNULL_FUNC))
    return false;
  auto &hash = path->hash_join();
  const auto *expr = hash.join_predicate ? hash.join_predicate->expr : nullptr;
  if (!expr || expr->type != RelationalExpression::LEFT_JOIN || hash.allow_spill_to_disk || hash.store_rowids ||
      !hash.outer || !hash.inner || !hash.inner->vectorized ||
      !ShannonBase::Executor::VectorizedMaterializeIterator::CanVectorize(hash.inner))
    return false;
  for (Item *item : expr->join_conditions)
    if (item->is_non_deterministic() || item->has_subquery()) return false;
  for (Item *item : expr->equijoin_conditions)
    if (item->is_non_deterministic() || item->has_subquery()) return false;

  Item *arg = down_cast<Item_func *>(condition)->arguments()[0]->real_item();
  if (arg->type() != Item::FIELD_ITEM) return false;
  Field *marker = down_cast<Item_field *>(arg)->field;
  const auto *param = hash.inner->materialize().param;
  if (!marker || marker->table != param->table || !param->unit || param->m_operands.size() != 1 ||
      param->ref_slice != -1 || param->reject_multiple_rows || param->limit_rows != HA_POS_ERROR)
    return false;
  const auto &input = param->m_operands[0];
  const auto *projection = input.temp_table_param;
  const auto *sort = input.subquery_path;
  if (!input.copy_items || !input.join || input.join->query_expression()->uncacheable || !projection ||
      !projection->copy_fields.empty() || !projection->items_to_copy || !sort || sort->type != AccessPath::SORT ||
      !sort->sort().filesort || !sort->sort().filesort->m_remove_duplicates ||
      sort->sort().filesort->limit != HA_POS_ERROR || sort->sort().unwrap_rollup ||
      !IsSimpleBatchMaterializeInput(sort->sort().child))
    return false;

  bool found{false};
  for (const Func_ptr &copy : *projection->items_to_copy) {
    if (!copy.func() || !copy.result_field()) return false;
    Item *item = copy.func()->real_item();
    if (item->type() != Item::FIELD_ITEM && item->type() != Item::INT_ITEM) return false;
    if (copy.result_field() == marker) found = item->type() == Item::INT_ITEM && !item->is_nullable();
  }
  return found;
}

static bool CanUseDirectBatchMaterialize(const AccessPath *path) {
  if (!path->vectorized || !ShannonBase::Executor::VectorizedMaterializeIterator::CanVectorize(path)) return false;
  const auto *param = path->materialize().param;
  if (param->m_operands.size() != 1 || param->reject_multiple_rows || MaterializeIsDoingDeduplication(param->table))
    return false;
  const auto &input = param->m_operands[0];
  return input.copy_items && input.join != nullptr && IsSimpleBatchMaterializeInput(input.subquery_path) &&
         ShannonBase::Executor::VectorizedStreamIterator::CanVectorize(input.temp_table_param, param->table, false);
}

/***************************************************************************************************************/
/* this function is identical with CreateIteratorFromAccessPath in sql join optimizer
 * but we replace some Iterators with vectorized execution supported iterators. and replace
 * the root iterator tree whith new one, which it is with vectorized iterator, such as vectorized scan table
 * hash join, etc.
 *
 * The overall execution flow is as follows:
 * ┌─────────────────────────────────────────────────────────────────┐
 * │ Optimizer Phase                                                 │
 * │  ├─ ScanTable::prune_predicate (Predicate tree)                 │
 * │  ├─ ScanTable::projected_columns (Column IDs)                   │
 * │  └─ ScanTable::limit/offset                                     │
 * └─────────────────┬───────────────────────────────────────────────┘
 *                   │ ToAccessPath()
 *                   ↓
 * ┌─────────────────────────────────────────────────────────────────┐
 * │ AccessPath Phase                                                │
 * │  RapidScanParameters {                                          │
 * │    prune_predicate: shared_ptr<Predicate>                       │
 * │    projected_columns: vector<uint32_t>                          │
 * │    limit/offset: ha_rows                                        │
 * │  }                                                              │
 * └─────────────────┬───────────────────────────────────────────────┘
 *                   │ CreateIteratorFromAccessPath()
 *                   ↓
 * ┌─────────────────────────────────────────────────────────────────┐
 * │ Iterator Creation                                               │
 * │  VectorizedTableScanIterator(                                   │
 * │    ..., predicate, projection, limit, offset)                   │
 * └─────────────────┬───────────────────────────────────────────────┘
 *                   │ Init()
 *                   ↓
 * ┌─────────────────────────────────────────────────────────────────┐
 * │ Cursor Configuration                                            │
 * │  RapidCursor::set_scan_predicates(predicate)                    │
 * │  RapidCursor::set_projection_columns(projection)                │
 * │  RapidCursor::set_scan_limit(limit, offset)                     │
 * └─────────────────┬───────────────────────────────────────────────┘
 *                   │ next_batch()
 *                   ↓
 * ┌─────────────────────────────────────────────────────────────────┐
 * │ Execution Phase                                                 │
 * │  For each IMCU:                                                 │
 * │    1. Storage Index Pruning (IMCU level)                        │
 * │       if (imcu->can_skip_imcu(predicates)) skip;                │
 * │    2. IMCU::scan_range() with predicates                        │
 * │       ├─ Visibility check (MVCC)                                │
 * │       ├─ Predicate evaluation (row-by-row)                      │
 * │       └─ Column projection (read only needed columns)           │
 * │    3. Return filtered rows via callback                         │
 * └─────────────────────────────────────────────────────────────────┘
 */
unique_ptr_destroy_only<RowIterator> PathGenerator::CreateIteratorFromAccessPath(THD *thd, MEM_ROOT *mem_root,
                                                                                 OptimizeContext *context,
                                                                                 AccessPath *top_path, JOIN *top_join,
                                                                                 bool top_eligible_for_batch_mode) {
  if (top_path == nullptr) return nullptr;

  size_t memory_operators{0};
  WalkAccessPaths(
      top_path, top_join, WalkAccessPathPolicy::ENTIRE_TREE, [&memory_operators](const AccessPath *path, const JOIN *) {
        if (!path->vectorized) return false;
        switch (path->type) {
          case AccessPath::FILTER:
          case AccessPath::SORT:
          case AccessPath::HASH_JOIN:
          case AccessPath::AGGREGATE:
          case AccessPath::TEMPTABLE_AGGREGATE:
          case AccessPath::WINDOW:
          case AccessPath::REF:
          case AccessPath::REF_OR_NULL:
          case AccessPath::REMOVE_DUPLICATES:
          case AccessPath::NESTED_LOOP_JOIN:
          case AccessPath::STREAM:
          case AccessPath::LIMIT_OFFSET:
            ++memory_operators;
            break;
          case AccessPath::EQ_REF:
            // A unique lookup can own a cache in addition to the record adapter.
            memory_operators += 2;
            break;
          case AccessPath::MATERIALIZE: {
            // A private aggregate can also use a stream and its
            // record adapter before the materialization cache.
            const auto *param = path->materialize().param;
            const auto *child = param->m_operands.size() == 1 ? param->m_operands[0].subquery_path : nullptr;
            const bool aggregate = child && child->type == AccessPath::AGGREGATE && child->vectorized;
            memory_operators += CanUseDirectBatchMaterialize(path) || aggregate ? 2 : 1;
            break;
          }
          default:
            break;
        }
        return false;
      });
  ResMgmt::PlanningMemoryScope memory_scope(thd, ResMgmt::system_memory_limits().query, memory_operators);
  // Cap the combined request before an iterator divides it between the
  // batch source and its record adapter. Capping the halves independently
  // can consume two shares and leave the root without a grant.
  const auto shared_budget = [thd](size_t bytes) { return ResMgmt::PlanningMemoryScope::limit_request(thd, bytes); };
  const auto transport_budget = [&]() {
    return shared_budget(std::min<size_t>(Utils::hash_join_memory_budget(thd), 2 * SHANNON_MB));
  };

  unique_ptr_destroy_only<RowIterator> ret;
  Mem_root_array<IteratorToBeCreated> todo(mem_root);
  IteratorBindingTransaction binding_transaction;

  todo.push_back({top_path, top_join, top_eligible_for_batch_mode, &ret, {}});

  // The access path trees can be pretty deep, and the stack frames can be big
  // on certain compilers/setups, so instead of explicit recursion, we push jobs
  // onto a MEM_ROOT-backed stack. This uses a little more RAM (the MEM_ROOT
  // typically lives to the end of the query), but reduces the stack usage
  // greatly.
  //
  // The general rule is that if an iterator requires any children, it will push
  // jobs for their access paths at the end of the stack and then re-push
  // itself. When the children are instantiated and we get back to the original
  // iterator, we'll actually instantiate it. (We distinguish between the two
  // cases on basis of whether job.children has been allocated or not; the child
  // iterator's destination will point into this array. The child list needs
  // to be allocated in a way that doesn't move around if the TODO job list
  // is reallocated, which we do by means of allocating it directly on the
  // MEM_ROOT.)
  while (!todo.empty()) {
    IteratorToBeCreated job = todo.back();
    todo.pop_back();

    AccessPath *path = job.path;
    JOIN *join = job.join;
    bool eligible_for_batch_mode = job.eligible_for_batch_mode;

    if (job.join != nullptr) {
      assert(!job.join->needs_finalize);
    }

    unique_ptr_destroy_only<RowIterator> iterator;

    ha_rows *examined_rows{nullptr};
    if (path->count_examined_rows && join != nullptr) {
      examined_rows = &join->examined_rows;
    }

    switch (path->type) {
      case AccessPath::TABLE_SCAN:
      case AccessPath::INDEX_SCAN: {
        // ScanTable emits INDEX_SCAN when the scan is driven by the ART index,
        // and TABLE_SCAN otherwise. Both are served by the same vectorized
        // iterator and carry the same Rapid scan parameters; only the native
        // fallback below differs.
        const bool index_scan_path = path->type == AccessPath::INDEX_SCAN;
        TABLE *const scan_table = index_scan_path ? path->index_scan().table : path->table_scan().table;

        if (scan_table == nullptr || scan_table->s == nullptr) {
          return nullptr;
        }

        struct {
          TABLE *table;
        } const param{scan_table};

        std::unique_ptr<Imcs::Predicate> predicate{nullptr};
        std::vector<uint32_t> projection;
        ha_rows limit{HA_POS_ERROR};
        ha_rows offset{0};
        bool use_storage_index{false};
        int scan_index_no{-1};
        bool scan_reverse{false};

        if (path->secondary_engine_data) {
          /*
           * RapidScanParameters is a destructor-free MEM_ROOT object containing
           * non-owning views into the transient Plan IR. Consume those views
           * now, while RapidOptimize() still owns the Plan, and leave the
           * installed AccessPath with no dangling secondary metadata.
           */
          const auto *rapid_scan_param = static_cast<const RapidScanParameters *>(path->secondary_engine_data);

          std::string extra_description;
          if (rapid_scan_param->prune_predicate) {
            extra_description += " [filter: " + rapid_scan_param->prune_predicate->to_string() + "]";
          }

          if (rapid_scan_param->limit != HA_POS_ERROR)
            extra_description += " [limit: " + std::to_string(rapid_scan_param->limit) + "]";

          if (rapid_scan_param->offset != 0)
            extra_description += " [offset: " + std::to_string(rapid_scan_param->offset) + "]";

          predicate = rapid_scan_param->prune_predicate ? rapid_scan_param->prune_predicate->clone() : nullptr;
          if (rapid_scan_param->projected_columns != nullptr) projection = *rapid_scan_param->projected_columns;
          limit = rapid_scan_param->limit;
          offset = rapid_scan_param->offset;
          use_storage_index = rapid_scan_param->use_storage_index;
          scan_index_no = rapid_scan_param->index_no;
          scan_reverse = rapid_scan_param->reverse;

          auto *rapid_handler = dynamic_cast<ha_rapid *>(param.table->file);
          if (rapid_handler) rapid_handler->set_extra_description(extra_description);

          // The Plan IR is destroyed when RapidOptimize() returns. Do not keep
          // non-owning views to it in the installed AccessPath.
          path->secondary_engine_data = nullptr;

#ifndef NDEBUG
          if (predicate) {
            DBUG_PRINT("rapid_optimizer",
                       ("TABLE_SCAN: Passing predicate to iterator: %s", predicate->to_string().c_str()));
          }
          if (!projection.empty()) {
            DBUG_PRINT("rapid_optimizer", ("TABLE_SCAN: Column projection enabled (%zu columns)", projection.size()));
          }
#endif
        }

        const bool use_rapid_scan = path->vectorized &&
                                    param.table->s->table_category == enum_table_category::TABLE_CATEGORY_USER &&
                                    param.table->s->is_secondary_engine();

        if (path->vectorized && param.table->s->table_category == enum_table_category::TABLE_CATEGORY_USER &&
            !param.table->s->is_secondary_engine()) {
          // Malformed Rapid candidate. Do not rely on debug-only assert.
          return nullptr;
        }

        if (use_rapid_scan) {
          iterator = NewIterator<ShannonBase::Executor::VectorizedTableScanIterator>(
              thd, mem_root, param.table, path->num_output_rows(), examined_rows, std::move(predicate), projection,
              limit, offset, use_storage_index, scan_index_no, scan_reverse);
        } else {
          /*
            A pushed predicate can only be honoured by
            VectorizedTableScanIterator, which hands it to the cursor from its
            own Init(). Handing it to the handler from here does not work:
            MySQL's TableScanIterator calls ha_rnd_init() afterwards, and
            RapidCursor::init() clears m_scan_predicates on its first call, so
            the predicate is wiped before a single row is read and the query
            returns unfiltered rows.

            Predicate pushdown refuses to move a WHERE into a scan that will
            not be vectorized, so a predicate reaching here means some later
            rule demoted the scan. Give the whole candidate up: RapidOptimize()
            then keeps MySQL's original plan, which still has its Filter.
          */
          if (predicate) return nullptr;
          if (index_scan_path) {
            const auto &is = path->index_scan();
            if (is.reverse) {
              iterator = NewIterator<IndexScanIterator<true>>(thd, mem_root, is.table, is.idx, is.use_order,
                                                              path->num_output_rows(), examined_rows);
            } else {
              iterator = NewIterator<IndexScanIterator<false>>(thd, mem_root, is.table, is.idx, is.use_order,
                                                               path->num_output_rows(), examined_rows);
            }
          } else {
            iterator =
                NewIterator<TableScanIterator>(thd, mem_root, param.table, path->num_output_rows(), examined_rows);
          }
        }
        break;
      }
      case AccessPath::INDEX_DISTANCE_SCAN: {
        const auto &param = path->index_distance_scan();
        iterator = NewIterator<IndexDistanceScanIterator>(thd, mem_root, param.table, param.idx, param.range,
                                                          path->num_output_rows(), examined_rows);
        break;
      }
      case AccessPath::REF: {
        const auto &param = path->ref();
        if (param.reverse) {
          iterator = NewIterator<RefIterator<true>>(thd, mem_root, param.table, param.ref, param.use_order,
                                                    path->num_output_rows(), examined_rows);
        } else {
          iterator = NewIterator<RefIterator<false>>(thd, mem_root, param.table, param.ref, param.use_order,
                                                     path->num_output_rows(), examined_rows);
        }
        break;
      }
      case AccessPath::REF_OR_NULL: {
        const auto &param = path->ref_or_null();
        iterator = NewIterator<RefOrNullIterator>(thd, mem_root, param.table, param.ref, param.use_order,
                                                  path->num_output_rows(), examined_rows);
        break;
      }
      case AccessPath::EQ_REF: {
        const auto &param = path->eq_ref();
        iterator = NewIterator<EQRefIterator>(thd, mem_root, param.table, param.ref, examined_rows);
        break;
      }
      case AccessPath::PUSHED_JOIN_REF: {
        const auto &param = path->pushed_join_ref();
        iterator = NewIterator<PushedJoinRefIterator>(thd, mem_root, param.table, param.ref, param.use_order,
                                                      param.is_unique, examined_rows);
        break;
      }
      case AccessPath::FULL_TEXT_SEARCH: {
        const auto &param = path->full_text_search();
        iterator = NewIterator<FullTextSearchIterator>(thd, mem_root, param.table, param.ref, param.ft_func,
                                                       param.use_order, param.use_limit, examined_rows);
        break;
      }
      case AccessPath::CONST_TABLE: {
        const auto &param = path->const_table();
        iterator = NewIterator<ConstIterator>(thd, mem_root, param.table, param.ref, examined_rows);
        break;
      }
      case AccessPath::MRR: {
        const auto &param = path->mrr();
        const auto &bka_param = param.bka_path->bka_join();
        iterator = NewIterator<MultiRangeRowIterator>(thd, mem_root, param.table, param.ref, param.mrr_flags,
                                                      bka_param.join_type,
                                                      GetUsedTables(bka_param.outer, /*include_pruned_tables=*/true),
                                                      bka_param.store_rowids, bka_param.tables_to_get_rowid_for);
        break;
      }
      case AccessPath::FOLLOW_TAIL: {
        const auto &param = path->follow_tail();
        iterator = NewIterator<FollowTailIterator>(thd, mem_root, param.table, path->num_output_rows(), examined_rows);
        break;
      }
      case AccessPath::INDEX_RANGE_SCAN: {
        const auto &param = path->index_range_scan();
        TABLE *table = param.used_key_part[0].field->table;
        if (param.geometry) {
          iterator = NewIterator<GeometryIndexRangeScanIterator>(
              thd, mem_root, table, examined_rows, path->num_output_rows(), param.index, param.need_rows_in_rowid_order,
              param.reuse_handler, mem_root, param.mrr_flags, param.mrr_buf_size,
              Bounds_checked_array{param.ranges, param.num_ranges});
        } else if (param.reverse) {
          iterator = NewIterator<ReverseIndexRangeScanIterator>(
              thd, mem_root, table, examined_rows, path->num_output_rows(), param.index, mem_root, param.mrr_flags,
              Bounds_checked_array{param.ranges, param.num_ranges}, param.using_extended_key_parts);
        } else {
          iterator = NewIterator<IndexRangeScanIterator>(
              thd, mem_root, table, examined_rows, path->num_output_rows(), param.index, param.need_rows_in_rowid_order,
              param.reuse_handler, mem_root, param.mrr_flags, param.mrr_buf_size,
              Bounds_checked_array{param.ranges, param.num_ranges});
        }
        break;
      }
      case AccessPath::INDEX_MERGE: {
        const auto &param = path->index_merge();
        unique_ptr_destroy_only<RowIterator> pk_quick_select;
        if (job.children.is_null()) {
          job.AllocChildren(mem_root, param.children->size());
          todo.push_back(job);
          for (size_t child_idx = 0; child_idx < param.children->size(); ++child_idx) {
            todo.push_back({(*param.children)[child_idx],
                            join,
                            /*eligible_for_batch_mode=*/false,
                            &job.children[child_idx],
                            {}});
          }
          continue;
        }
        Mem_root_array<unique_ptr_destroy_only<RowIterator>> children(mem_root);
        children.reserve(param.children->size());
        for (size_t child_idx = 0; child_idx < param.children->size(); ++child_idx) {
          AccessPath *range_scan = (*param.children)[child_idx];
          if (param.allow_clustered_primary_key_scan && param.table->file->primary_key_is_clustered() &&
              range_scan->index_range_scan().index == param.table->s->primary_key) {
            assert(pk_quick_select == nullptr);
            pk_quick_select = std::move(job.children[child_idx]);
          } else {
            children.push_back(std::move(job.children[child_idx]));
          }
        }

        iterator = NewIterator<IndexMergeIterator>(thd, mem_root, mem_root, param.table, std::move(pk_quick_select),
                                                   std::move(children));
        break;
      }
      case AccessPath::ROWID_INTERSECTION: {
        const auto &param = path->rowid_intersection();
        if (job.children.is_null()) {
          job.AllocChildren(mem_root, param.children->size() + (param.cpk_child != nullptr ? 1 : 0));
          todo.push_back(job);
          for (size_t child_idx = 0; child_idx < param.children->size(); ++child_idx) {
            todo.push_back({(*param.children)[child_idx],
                            join,
                            /*eligible_for_batch_mode=*/false,
                            &job.children[child_idx],
                            {}});
          }
          if (param.cpk_child != nullptr) {
            todo.push_back({param.cpk_child,
                            join,
                            /*eligible_for_batch_mode=*/false,
                            &job.children[param.children->size()],
                            {}});
          }
          continue;
        }

        // TODO(sgunders): Consider just sending in the array here,
        // changing types in the constructor.
        Mem_root_array<unique_ptr_destroy_only<RowIterator>> children(mem_root);
        children.reserve(param.children->size());
        for (size_t child_idx = 0; child_idx < param.children->size(); ++child_idx) {
          children.push_back(std::move(job.children[child_idx]));
        }

        unique_ptr_destroy_only<RowIterator> cpk_child;
        if (param.cpk_child != nullptr) {
          cpk_child = std::move(job.children[param.children->size()]);
        }
        iterator = NewIterator<RowIDIntersectionIterator>(thd, mem_root, mem_root, param.table,
                                                          param.retrieve_full_rows, param.need_rows_in_rowid_order,
                                                          std::move(children), std::move(cpk_child));
        break;
      }
      case AccessPath::ROWID_UNION: {
        const auto &param = path->rowid_union();
        if (job.children.is_null()) {
          job.AllocChildren(mem_root, param.children->size());
          todo.push_back(job);
          for (size_t child_idx = 0; child_idx < param.children->size(); ++child_idx) {
            todo.push_back({(*param.children)[child_idx],
                            join,
                            /*eligible_for_batch_mode=*/false,
                            &job.children[child_idx],
                            {}});
          }
          continue;
        }
        // TODO(sgunders): Consider just sending in the array here,
        // changing types in the constructor.
        Mem_root_array<unique_ptr_destroy_only<RowIterator>> children(mem_root);
        children.reserve(param.children->size());
        for (unique_ptr_destroy_only<RowIterator> &child : job.children) {
          children.push_back(std::move(child));
        }
        iterator = NewIterator<RowIDUnionIterator>(thd, mem_root, mem_root, param.table, std::move(children));
        break;
      }
      case AccessPath::INDEX_SKIP_SCAN: {
        const IndexSkipScanParameters *param = path->index_skip_scan().param;
        iterator = NewIterator<IndexSkipScanIterator>(
            thd, mem_root, path->index_skip_scan().table, param->index_info, path->index_skip_scan().index,
            param->eq_prefix_len, param->eq_prefix_key_parts, param->eq_prefixes,
            path->index_skip_scan().num_used_key_parts, mem_root, param->has_aggregate_function, param->min_range_key,
            param->max_range_key, param->min_search_key, param->max_search_key, param->range_cond_flag,
            param->range_key_len);
        break;
      }
      case AccessPath::GROUP_INDEX_SKIP_SCAN: {
        const GroupIndexSkipScanParameters *param = path->group_index_skip_scan().param;
        iterator = NewIterator<GroupIndexSkipScanIterator>(
            thd, mem_root, path->group_index_skip_scan().table, &param->min_functions, &param->max_functions,
            param->have_agg_distinct, param->min_max_arg_part, param->group_prefix_len, param->group_key_parts,
            param->real_key_parts, param->max_used_key_length, param->index_info, path->group_index_skip_scan().index,
            param->key_infix_len, mem_root, param->is_index_scan, &param->prefix_ranges, &param->key_infix_ranges,
            &param->min_max_ranges);
        break;
      }
      case AccessPath::DYNAMIC_INDEX_RANGE_SCAN: {
        const auto &param = path->dynamic_index_range_scan();
        iterator = NewIterator<DynamicRangeIterator>(thd, mem_root, param.table, param.qep_tab, examined_rows);
        break;
      }
      case AccessPath::TABLE_VALUE_CONSTRUCTOR: {
        assert(join != nullptr);
        Query_block *query_block = join->query_block;
        iterator = NewIterator<TableValueConstructorIterator>(
            thd, mem_root, examined_rows, *query_block->row_value_list, path->table_value_constructor().output_refs);
        break;
      }
      case AccessPath::FAKE_SINGLE_ROW:
        iterator = NewIterator<FakeSingleRowIterator>(thd, mem_root, examined_rows);
        break;
      case AccessPath::ZERO_ROWS: {
        iterator = NewIterator<ZeroRowsIterator>(thd, mem_root, CollectTables(thd, path));
        break;
      }
      case AccessPath::ZERO_ROWS_AGGREGATED:
        iterator = NewIterator<ZeroRowsAggregatedIterator>(thd, mem_root, join, examined_rows);
        break;
      case AccessPath::MATERIALIZED_TABLE_FUNCTION: {
        const auto &param = path->materialized_table_function();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.table_path, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        iterator = NewIterator<MaterializedTableFunctionIterator>(thd, mem_root, param.table_function, param.table,
                                                                  std::move(job.children[0]));
        break;
      }
      case AccessPath::UNQUALIFIED_COUNT:
        iterator = NewIterator<UnqualifiedCountIterator>(thd, mem_root, join);
        break;
      case AccessPath::NESTED_LOOP_JOIN: {
        const auto &param = path->nested_loop_join();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.outer, param.inner, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }

        if (path->vectorized && path->secondary_engine_data != nullptr) {
          const auto *params = static_cast<const RapidNestedLoopParameters *>(path->secondary_engine_data);
          // The physical plan is complete. Publish the corrected join estimate
          // before consuming the parameters so EXPLAIN and the iterator agree.
          path->set_num_output_rows(ExecutionSizingRows(path));
          iterator = NewIterator<ShannonBase::Executor::VectorizedNestedLoopIterator>(
              thd, mem_root, std::move(job.children[0]), std::move(job.children[1]), param.join_type,
              param.pfs_batch_mode, GetUsedTables(path, true), GetUsedTables(param.outer, true),
              GetUsedTables(param.inner, true), shared_budget(params->memory_budget), path->num_output_rows(),
              params->inner_single_row, params->serial_lookup);
          path->secondary_engine_data = nullptr;
        } else {
          iterator = NewIterator<NestedLoopIterator>(thd, mem_root, std::move(job.children[0]),
                                                     std::move(job.children[1]), param.join_type, param.pfs_batch_mode);
        }
        break;
      }
      case AccessPath::NESTED_LOOP_SEMIJOIN_WITH_DUPLICATE_REMOVAL: {
        const auto &param = path->nested_loop_semijoin_with_duplicate_removal();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.outer, param.inner, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        iterator = NewIterator<NestedLoopSemiJoinWithDuplicateRemovalIterator>(
            thd, mem_root, std::move(job.children[0]), std::move(job.children[1]), param.table, param.key,
            param.key_len);
        break;
      }
      case AccessPath::BKA_JOIN: {
        const auto &param = path->bka_join();
        AccessPath *mrr_path = FindSingleAccessPathOfType(param.inner, AccessPath::MRR);
        if (job.children.is_null()) {
          mrr_path->mrr().bka_path = path;
          SetupJobsForChildren(mem_root, param.outer, param.inner, join,
                               /*inner_eligible_for_batch_mode=*/false, &job, &todo);
          continue;
        }

        MultiRangeRowIterator *mrr_iterator = down_cast<MultiRangeRowIterator *>(mrr_path->iterator->real_iterator());
        iterator = NewIterator<BKAIterator>(
            thd, mem_root, std::move(job.children[0]), GetUsedTables(param.outer, /*include_pruned_tables=*/true),
            std::move(job.children[1]), thd->variables.join_buff_size, param.mrr_length_per_rec, param.rec_per_key,
            param.store_rowids, param.tables_to_get_rowid_for, mrr_iterator, param.join_type);
        break;
      }
      case AccessPath::HASH_JOIN: {
        const auto &param = path->hash_join();

        if (param.inner == nullptr || param.outer == nullptr) {
          return nullptr;
        }

        if (job.children.is_null()) {
          job.outer_rows = ExecutionSizingRows(param.outer);
          job.inner_rows = ExecutionSizingRows(param.inner);
          SetupJobsForChildren(mem_root, param.outer, param.inner, join,
                               /*inner_eligible_for_batch_mode=*/true, &job, &todo);
          // The outer job is at the top of the stack, followed by the build.
          todo[todo.size() - 2].existence_only = job.existence_only;
          continue;
        }

        const JoinPredicate *join_predicate = param.join_predicate;
        const Prealloced_array<TABLE *, 4> build_tables = GetUsedTables(param.inner, /*include_pruned_tables=*/true);
        const Prealloced_array<TABLE *, 4> probe_tables = GetUsedTables(param.outer, /*include_pruned_tables=*/true);
        const bool use_vectorized_hash_join =
            path->vectorized && !param.store_rowids && join_predicate != nullptr && join_predicate->expr != nullptr;

        std::vector<HashJoinCondition> conditions;
        const Mem_root_array<Item *> *extra_conditions{nullptr};
        if (join_predicate && join_predicate->expr) {
          conditions.reserve(join_predicate->expr->equijoin_conditions.size());
          for (Item_eq_base *cond : join_predicate->expr->equijoin_conditions) {
            conditions.emplace_back(cond, thd->mem_root);
          }
          extra_conditions = GetExtraHashJoinConditions(mem_root, thd->lex->using_hypergraph_optimizer(), conditions,
                                                        join_predicate->expr->join_conditions);
        } else {
          // Predicate-less hash joins are not eligible for the Rapid vectorized
          // iterator. Keep an empty condition set only for the native fallback
          // path, where an actual cartesian join is well-defined.
          extra_conditions = new (mem_root) Mem_root_array<Item *>(mem_root);
        }
        if (extra_conditions == nullptr) return nullptr;

        const bool probe_input_batch_mode = eligible_for_batch_mode && ShouldEnableBatchMode(param.outer);
        double estimated_build_rows = job.inner_rows;
        if (estimated_build_rows < 0.0) {
          // Not all access paths may propagate their costs properly.
          // Choose a fairly safe estimate (it's better to be too large
          // than too small).
          estimated_build_rows = 1048576.0;
        }
        JoinType join_type{JoinType::INNER};
        if (join_predicate && join_predicate->expr) {
          switch (join_predicate->expr->type) {
            case RelationalExpression::INNER_JOIN:
            case RelationalExpression::STRAIGHT_INNER_JOIN:
              join_type = JoinType::INNER;
              break;
            case RelationalExpression::LEFT_JOIN:
              join_type = job.existence_only ? JoinType::ANTI : JoinType::OUTER;
              break;
            case RelationalExpression::ANTIJOIN:
              join_type = JoinType::ANTI;
              break;
            case RelationalExpression::SEMIJOIN:
              join_type = param.rewrite_semi_to_inner ? JoinType::INNER : JoinType::SEMI;
              break;
            case RelationalExpression::TABLE:
            default:
              break;
          }
        }
        // See if we can allow the hash table to keep its contents across Init()
        // calls.
        //
        // The old optimizer will sometimes push join conditions referring
        // to outer tables (in the same query block) down in under the hash
        // operation, so without analysis of each filter and join condition, we
        // cannot say for sure, and thus have to turn it off. But the hypergraph
        // optimizer sets parameter_tables properly, so we're safe if we just
        // check that.
        //
        // Regardless of optimizer, we can push outer references down in under
        // the hash, but join->hash_table_generation will increase whenever we
        // need to recompute the query block (in JOIN::clear_hash_tables()).
        //
        // TODO(sgunders): The old optimizer had a concept of _when_ to clear
        // derived tables (invalidators), and this is somehow similar. If it
        // becomes a performance issue, consider reintroducing them.
        //
        // TODO(sgunders): Should this perhaps be set as a flag on the access
        // path instead of being computed here? We do make the same checks in
        // the cost model, so perhaps it should set the flag as well.
        uint64_t *hash_table_generation = (thd->lex->using_hypergraph_optimizer() && path->parameter_tables == 0)
                                              ? &join->hash_table_generation
                                              : nullptr;

        const auto first_row_cost = [](const AccessPath &p) {
          return p.init_cost() + p.cost() / std::max(p.num_output_rows(), 1.0);
        };

        // If the probe (outer) input is empty, the join result will be empty,
        // and we do not need to read the build input. For inner join and
        // semijoin, the converse is also true. To benefit from this, we want to
        // start with the input where the cost of reading the first row is
        // lowest. (We only do this for Hypergraph, as the cost data for the
        // traditional optimizer are incomplete, and since we are reluctant to
        // change existing behavior.) Note that we always try the probe input
        // first for left join and antijoin.
        const HashJoinInput first_input =
            (thd->lex->using_hypergraph_optimizer() && first_row_cost(*param.inner) > first_row_cost(*param.outer))
                ? HashJoinInput::kProbe
                : HashJoinInput::kBuild;

        bool preserve_probe_order{false};
        const ShannonBase::Optimizer::RapidHashJoinParameters *hash_params{nullptr};
        if (path->secondary_engine_data != nullptr) {
          hash_params = static_cast<const RapidHashJoinParameters *>(path->secondary_engine_data);
          preserve_probe_order = hash_params->preserves_probe_order;
        }
        if (use_vectorized_hash_join) {
          path->set_num_output_rows(ExecutionSizingRows(path));
          iterator = NewIterator<ShannonBase::Executor::VectorizedHashJoinIterator>(
              thd, mem_root, std::move(job.children[1]), build_tables, estimated_build_rows, std::move(job.children[0]),
              probe_tables, param.store_rowids, param.tables_to_get_rowid_for, Utils::hash_join_memory_budget(thd),
              std::move(conditions), param.allow_spill_to_disk, join_type, *extra_conditions, first_input,
              probe_input_batch_mode, hash_table_generation, job.outer_rows, path->num_output_rows(),
              preserve_probe_order, hash_params != nullptr ? hash_params->key_set : nullptr,
              hash_params != nullptr ? hash_params->key_set_capture_field : nullptr);
        } else {
          iterator = NewIterator<HashJoinIterator>(
              thd, mem_root, std::move(job.children[1]), build_tables, estimated_build_rows, std::move(job.children[0]),
              probe_tables, param.store_rowids, param.tables_to_get_rowid_for, thd->variables.join_buff_size,
              std::move(conditions), param.allow_spill_to_disk, join_type, *extra_conditions, first_input,
              probe_input_batch_mode, hash_table_generation);
        }
        path->secondary_engine_data = nullptr;
        break;
      }
      case AccessPath::FILTER: {
        const auto &param = path->filter();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          todo.back().existence_only = CanStreamAntiBuild(param.child, param.condition);
          continue;
        }
        if (FinalizeMaterializedSubqueries(thd, join, path)) {
          return nullptr;
        }
        // Keep a Rapid batch pipeline intact across residual FILTER nodes.
        // The iterator itself decides at Init() whether its child can deliver
        // batches; unsupported predicate layouts transparently use its row
        // fallback without changing FILTER semantics.
        if (path->vectorized) {
          iterator = NewIterator<ShannonBase::Executor::VectorizedFilterIterator>(
              thd, mem_root, std::move(job.children[0]), param.condition, path->num_output_rows());
        } else {
          iterator = NewIterator<FilterIterator>(thd, mem_root, std::move(job.children[0]), param.condition);
        }
        break;
      }
      case AccessPath::SORT: {
        const auto &param = path->sort();
        if (job.children.is_null()) {
          job.outer_rows = ExecutionSizingRows(param.child);
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        const ha_rows num_rows_estimate = job.outer_rows < 0.0 ? HA_POS_ERROR : lrint(job.outer_rows);
        Filesort *filesort = param.filesort;
        /*
         * A SORT AccessPath without Filesort is not executable.
         */
        if (filesort == nullptr) return nullptr;

        if (path->vectorized && ShannonBase::Executor::VectorizedSortIterator::CanVectorize(
                                    filesort, param.unwrap_rollup, param.tables_to_get_rowid_for)) {
          iterator = NewIterator<ShannonBase::Executor::VectorizedSortIterator>(
              thd, mem_root, filesort, std::move(job.children[0]),
              TableCollection(GetUsedTables(param.child, /*include_pruned_tables=*/true), /*store_rowids=*/false,
                              /*tables_to_get_rowid_for=*/0, GetNullableEqRefTables(param.child)),
              Utils::sort_memory_budget(thd), examined_rows);
          break;
        }

        iterator = NewIterator<SortingIterator>(thd, mem_root, filesort, std::move(job.children[0]), num_rows_estimate,
                                                param.tables_to_get_rowid_for, examined_rows);

        if (!filesort->tables.empty()) {
          binding_transaction.BindSort(filesort->tables[0], filesort->m_remove_duplicates,
                                       down_cast<SortingIterator *>(iterator->real_iterator()));
        }
        break;
      }
      case AccessPath::AGGREGATE: {
        const auto &param = path->aggregate();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        Prealloced_array<TABLE *, 4> tables = GetUsedTables(param.child, /*include_pruned_tables=*/true);

        if (join != nullptr && join->group_fields.is_empty() && join->query_block != nullptr &&
            join->query_block->group_list.first != nullptr) {
          if (make_group_fields(join, join)) return nullptr;
        }

        if (path->vectorized && path->secondary_engine_data != nullptr) {
          const auto *params = static_cast<const RapidAggregateParameters *>(path->secondary_engine_data);

          /*
           * AccessPath::vectorized selects the Rapid aggregate implementation.
           * Input transport details are executor-internal and are resolved by
           * VectorizedAggregateIterator itself without changing the requested
           * physical aggregation strategy.
           */
          RowIterator *distinct_input = nullptr;
          if (params->try_parallel_distinct && param.child->type == AccessPath::SORT) {
            const auto &sort = param.child->sort();
            if (!sort.remove_duplicates && sort.limit == HA_POS_ERROR && sort.child->vectorized &&
                (sort.child->type == AccessPath::TABLE_SCAN || sort.child->type == AccessPath::HASH_JOIN))
              distinct_input = sort.child->iterator;
          }
          iterator = NewIterator<ShannonBase::Executor::VectorizedAggregateIterator>(
              thd, mem_root, std::move(job.children[0]), join,
              TableCollection(tables, /*store_rowids=*/false,
                              /*tables_to_get_rowid_for=*/0, GetNullableEqRefTables(param.child)),
              param.olap == ROLLUP_TYPE, params->strategy, params->hash_output_order, path->num_output_rows(),
              Utils::hash_aggregate_memory_budget(
                  thd, ShannonBase::Executor::VectorizedAggregateIterator::kDefaultHashMemoryLimit),
              params->key_set, params->key_set_group_field, params->having, params->scalar_cache_rows, distinct_input);

          // RapidAggregateParameters is a destructor-free MEM_ROOT object owned by the transient
          // Plan IR (see TABLE_SCAN above for the same pattern). Consumed above; leave the
          // installed AccessPath with no dangling secondary metadata.
          path->secondary_engine_data = nullptr;
        } else {
          iterator = NewIterator<AggregateIterator>(
              thd, mem_root, std::move(job.children[0]), join,
              TableCollection(tables, /*store_rowids=*/false,
                              /*tables_to_get_rowid_for=*/0, GetNullableEqRefTables(param.child)),
              param.olap == ROLLUP_TYPE);
        }
        break;
      }
      case AccessPath::TEMPTABLE_AGGREGATE: {
        const auto &param = path->temptable_aggregate();
        if (job.children.is_null()) {
          job.AllocChildren(mem_root, 2);
          todo.push_back(job);
          todo.push_back({param.subquery_path,
                          join,
                          /*eligible_for_batch_mode=*/true,
                          &job.children[0],
                          {}});
          todo.push_back({param.table_path, join, eligible_for_batch_mode, &job.children[1], {}});
          continue;
        }

        if (path->vectorized && path->secondary_engine_data != nullptr) {
          // Rapid vectorized replacement: aggregate with the SIMD hash/stream
          // engine and bulk-write finished groups into the same temp table the
          // legacy optimizer already set up. The plan shape (and therefore the
          // downstream Item/Field bindings) is unchanged, so this behaves
          // identically under the legacy and hypergraph optimizers.
          const auto *params = static_cast<const RapidAggregateParameters *>(path->secondary_engine_data);
          Prealloced_array<TABLE *, 4> agg_tables = GetUsedTables(param.subquery_path, /*include_pruned_tables=*/true);

          if (join != nullptr && join->group_fields.is_empty() && join->query_block != nullptr &&
              join->query_block->group_list.first != nullptr) {
            if (make_group_fields(join, join)) return nullptr;
          }

          iterator = NewIterator<ShannonBase::Executor::VectorizedTemptableAggregateIterator>(
              thd, mem_root, std::move(job.children[0]), param.temp_table_param, param.table,
              std::move(job.children[1]), join, param.ref_slice,
              TableCollection(agg_tables, /*store_rowids=*/false, /*tables_to_get_rowid_for=*/0,
                              GetNullableEqRefTables(param.subquery_path)),
              /*rollup=*/false, params->strategy, params->hash_output_order, path->num_output_rows(),
              Utils::hash_aggregate_memory_budget(
                  thd, ShannonBase::Executor::VectorizedAggregateIterator::kDefaultHashMemoryLimit));

          path->secondary_engine_data = nullptr;
        } else {
          iterator = unique_ptr_destroy_only<RowIterator>(temptable_aggregate_iterator::CreateIterator(
              thd, std::move(job.children[0]), param.temp_table_param, param.table, std::move(job.children[1]), join,
              param.ref_slice));
        }
        break;
      }
      case AccessPath::LIMIT_OFFSET: {
        const auto &param = path->limit_offset();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        ha_rows *send_records{nullptr};
        if (param.send_records_override != nullptr) {
          send_records = param.send_records_override;
        } else if (join != nullptr) {
          send_records = &join->send_records;
        }
        const auto input_tables = GetUsedTables(param.child, true);
        if (path->vectorized && !param.count_all_rows && !param.reject_multiple_rows &&
            ShannonBase::Executor::VectorizedLimitIterator::CanVectorize(input_tables)) {
          iterator = NewIterator<ShannonBase::Executor::VectorizedLimitIterator>(
              thd, mem_root, std::move(job.children[0]), param.limit, param.offset, send_records, input_tables,
              transport_budget());
          break;
        }
        iterator =
            NewIterator<LimitOffsetIterator>(thd, mem_root, std::move(job.children[0]), param.limit, param.offset,
                                             param.count_all_rows, param.reject_multiple_rows, send_records);
        break;
      }
      case AccessPath::STREAM: {
        const auto &param = path->stream();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.child, param.join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        if (path->vectorized && ShannonBase::Executor::VectorizedStreamIterator::CanVectorize(
                                    param.temp_table_param, param.table, param.provide_rowid)) {
          iterator = NewIterator<ShannonBase::Executor::VectorizedStreamIterator>(
              thd, mem_root, std::move(job.children[0]), param.temp_table_param, param.table, param.provide_rowid,
              param.join, param.ref_slice, GetUsedTables(param.child, true), transport_budget());
          break;
        }
        iterator = NewIterator<StreamingIterator>(thd, mem_root, std::move(job.children[0]), param.temp_table_param,
                                                  param.table, param.provide_rowid, param.join, param.ref_slice);
        break;
      }
      case AccessPath::MATERIALIZE: {
        // The table access path should be a single iterator, not a tree.
        // (ALTERNATIVE counts as a single iterator in this regard.)
        assert(path->materialize().table_path->type == AccessPath::TABLE_SCAN ||
               path->materialize().table_path->type == AccessPath::LIMIT_OFFSET ||
               path->materialize().table_path->type == AccessPath::REF ||
               path->materialize().table_path->type == AccessPath::REF_OR_NULL ||
               path->materialize().table_path->type == AccessPath::EQ_REF ||
               path->materialize().table_path->type == AccessPath::ALTERNATIVE ||
               path->materialize().table_path->type == AccessPath::CONST_TABLE ||
               path->materialize().table_path->type == AccessPath::INDEX_SCAN ||
               path->materialize().table_path->type == AccessPath::INDEX_RANGE_SCAN ||
               path->materialize().table_path->type == AccessPath::DYNAMIC_INDEX_RANGE_SCAN);

        MaterializePathParameters *param = path->materialize().param;
        if (job.existence_only) {
          const auto &input = param->m_operands[0];
          AccessPath *source = input.subquery_path->sort().child;
          if (job.children.is_null()) {
            SetupJobsForChildren(mem_root, source, input.join, true, &job, &todo);
            continue;
          }
          // The hash table owns the surviving build records. Avoid both the
          // DISTINCT sorter and a second, rewindable copy of the input.
          if (ShannonBase::Executor::VectorizedStreamIterator::CanVectorize(input.temp_table_param, param->table,
                                                                            false))
            iterator = NewIterator<ShannonBase::Executor::VectorizedStreamIterator>(
                thd, mem_root, std::move(job.children[0]), input.temp_table_param, param->table, false, input.join,
                param->ref_slice, GetUsedTables(source, true), transport_budget());
          else
            iterator = NewIterator<StreamingIterator>(thd, mem_root, std::move(job.children[0]), input.temp_table_param,
                                                      param->table, false, input.join, param->ref_slice);
          break;
        }
        if (job.children.is_null()) {
          job.AllocChildren(mem_root, param->m_operands.size() + 1);
          todo.push_back(job);
          todo.push_back({path->materialize().table_path, join, eligible_for_batch_mode, &job.children[0], {}});
          for (size_t i = 0; i < param->m_operands.size(); ++i) {
            const MaterializePathParameters::Operand &from = param->m_operands[i];
            todo.push_back({from.subquery_path,
                            from.join,
                            /*eligible_for_batch_mode=*/true,
                            &job.children[i + 1],
                            {}});
          }
          continue;
        }
        if (CanUseDirectBatchMaterialize(path)) {
          const auto &input = param->m_operands[0];
          // A pure projection can populate the column store directly. No
          // SQL row copy or temporary-table handler is needed on this path.
          iterator = NewIterator<ShannonBase::Executor::VectorizedStreamIterator>(
              thd, mem_root, std::move(job.children[1]), input.temp_table_param, param->table, false, input.join,
              param->ref_slice, GetUsedTables(input.subquery_path, true), transport_budget());
          iterator = NewIterator<ShannonBase::Executor::VectorizedMaterializeIterator>(
              thd, mem_root, std::move(iterator), param->table, Utils::hash_join_memory_budget(thd), param->limit_rows);
          job.children[0].reset();
          break;
        }
        // A private, scan-only derived aggregate can feed its result records
        // straight into the rewindable column cache. StreamingIterator keeps
        // the SQL aggregate expression bindings and copy_funcs semantics.
        if (path->vectorized && param->m_operands.size() == 1 && !param->reject_multiple_rows &&
            ShannonBase::Executor::VectorizedMaterializeIterator::CanVectorize(path) &&
            !MaterializeIsDoingDeduplication(param->table)) {
          const auto &input = param->m_operands[0];
          if (param->unit && input.copy_items && input.join && input.temp_table_param && input.subquery_path &&
              input.subquery_path->type == AccessPath::AGGREGATE && input.subquery_path->vectorized &&
              param->ref_slice == -1 && !input.join->query_expression()->uncacheable) {
            if (ShannonBase::Executor::VectorizedStreamIterator::CanVectorize(input.temp_table_param, param->table,
                                                                              false)) {
              iterator = NewIterator<ShannonBase::Executor::VectorizedStreamIterator>(
                  thd, mem_root, std::move(job.children[1]), input.temp_table_param, param->table, false, input.join,
                  -1, GetUsedTables(input.subquery_path, true), shared_budget(Utils::hash_join_memory_budget(thd)));
            } else {
              iterator = NewIterator<StreamingIterator>(thd, mem_root, std::move(job.children[1]),
                                                        input.temp_table_param, param->table, false, input.join, -1);
            }
            iterator = NewIterator<ShannonBase::Executor::VectorizedMaterializeIterator>(
                thd, mem_root, std::move(iterator), param->table, Utils::hash_join_memory_budget(thd),
                param->limit_rows);
            job.children[0].reset();
            break;
          }
        }
        unique_ptr_destroy_only<RowIterator> table_iterator = std::move(job.children[0]);
        Mem_root_array<materialize_iterator::Operand> operands(thd->mem_root, param->m_operands.size());
        for (size_t i = 0; i < param->m_operands.size(); ++i) {
          const MaterializePathParameters::Operand &from = param->m_operands[i];
          materialize_iterator::Operand &to = operands[i];
          to.subquery_iterator = std::move(job.children[i + 1]);
          to.select_number = from.select_number;
          to.join = from.join;
          to.disable_deduplication_by_hash_field = from.disable_deduplication_by_hash_field;
          to.copy_items = from.copy_items;
          to.temp_table_param = from.temp_table_param;
          to.is_recursive_reference = from.is_recursive_reference;
          to.m_first_distinct = from.m_first_distinct;
          to.m_total_operands = from.m_total_operands;
          to.m_operand_idx = from.m_operand_idx;
          to.m_estimated_output_rows = from.subquery_path->num_output_rows();

          if (to.is_recursive_reference) {
            // Find the recursive reference to ourselves; there should be
            // exactly one, as per the standard.
            RowIterator *recursive_reader = FindSingleIteratorOfType(from.subquery_path, AccessPath::FOLLOW_TAIL);
            if (recursive_reader == nullptr) {
              // The recursive reference was optimized away, e.g. due to an
              // impossible WHERE condition, so we're not a recursive
              // reference after all.
              to.is_recursive_reference = false;
            } else {
              to.recursive_reader = down_cast<FollowTailIterator *>(recursive_reader);
            }
          }
        }
        JOIN *subjoin = param->ref_slice == -1 ? nullptr : operands[0].join;

        iterator = unique_ptr_destroy_only<RowIterator>(
            materialize_iterator::CreateIterator(thd, std::move(operands), param, std::move(table_iterator), subjoin));
        if (path->vectorized && ShannonBase::Executor::VectorizedMaterializeIterator::CanVectorize(path)) {
          iterator = NewIterator<ShannonBase::Executor::VectorizedMaterializeIterator>(
              thd, mem_root, std::move(iterator), param->table, Utils::hash_join_memory_budget(thd));
        }

        break;
      }
      case AccessPath::MATERIALIZE_INFORMATION_SCHEMA_TABLE: {
        const auto &param = path->materialize_information_schema_table();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.table_path, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        iterator = NewIterator<MaterializeInformationSchemaTableIterator>(thd, mem_root, std::move(job.children[0]),
                                                                          param.table_list, param.condition);
        break;
      }
      case AccessPath::APPEND: {
        const auto &param = path->append();
        if (job.children.is_null()) {
          job.AllocChildren(mem_root, param.children->size());
          todo.push_back(job);
          for (size_t child_idx = 0; child_idx < param.children->size(); ++child_idx) {
            const AppendPathParameters &child_param = (*param.children)[child_idx];
            todo.push_back({child_param.path,
                            child_param.join,
                            /*eligible_for_batch_mode=*/true,
                            &job.children[child_idx],
                            {}});
          }
          continue;
        }
        // TODO(sgunders): Consider just sending in the array here,
        // changing types in the constructor.
        std::vector<unique_ptr_destroy_only<RowIterator>> children;
        children.reserve(param.children->size());
        for (unique_ptr_destroy_only<RowIterator> &child : job.children) {
          children.push_back(std::move(child));
        }
        iterator = NewIterator<AppendIterator>(thd, mem_root, std::move(children));
        break;
      }
      case AccessPath::WINDOW: {
        const auto &param = path->window();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        if (param.needs_buffering) {
          // Rapid evaluates the running-frame subset of buffered windows with
          // columnar accumulators instead of MySQL's frame-buffer temp table.
          // CanVectorize() decides per window; everything else is untouched.
          if (path->vectorized &&
              ShannonBase::Executor::VectorizedWindowIterator::CanVectorize(param.temp_table_param)) {
            iterator = NewIterator<ShannonBase::Executor::VectorizedWindowIterator>(
                thd, mem_root, std::move(job.children[0]), param.temp_table_param, join, param.ref_slice);
          } else {
            iterator = NewIterator<BufferingWindowIterator>(thd, mem_root, std::move(job.children[0]),
                                                            param.temp_table_param, join, param.ref_slice);
          }
        } else {
          iterator = NewIterator<WindowIterator>(thd, mem_root, std::move(job.children[0]), param.temp_table_param,
                                                 join, param.ref_slice);
        }
        break;
      }
      case AccessPath::WEEDOUT: {
        const auto &param = path->weedout();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        iterator = NewIterator<WeedoutIterator>(thd, mem_root, std::move(job.children[0]), param.weedout_table,
                                                param.tables_to_get_rowid_for);
        break;
      }
      case AccessPath::REMOVE_DUPLICATES: {
        const auto &param = path->remove_duplicates();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        if (path->vectorized) {
          const auto tables = GetUsedTables(param.child, true);
          const size_t budget = shared_budget(std::min<size_t>(Utils::sort_memory_budget(thd), 2 * SHANNON_MB));
          auto input = NewIterator<ShannonBase::Executor::VectorizedRemoveDuplicatesIterator>(
              thd, mem_root, std::move(job.children[0]), tables,
              down_cast<Item_field *>(param.group_items[0]->real_item())->field, budget / 2,
              param.child->num_output_rows());
          iterator = NewIterator<ShannonBase::Executor::VectorizedRecordIterator>(
              thd, mem_root, std::move(input), tables, budget / 2, path->num_output_rows(), "remove_duplicates");
          break;
        }
        iterator = NewIterator<RemoveDuplicatesIterator>(thd, mem_root, std::move(job.children[0]), join,
                                                         param.group_items, param.group_items_size);
        break;
      }
      case AccessPath::REMOVE_DUPLICATES_ON_INDEX: {
        const auto &param = path->remove_duplicates_on_index();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        iterator = NewIterator<RemoveDuplicatesOnIndexIterator>(thd, mem_root, std::move(job.children[0]), param.table,
                                                                param.key, param.loosescan_key_len);
        break;
      }
      case AccessPath::ALTERNATIVE: {
        const auto &param = path->alternative();
        if (job.children.is_null()) {
          job.AllocChildren(mem_root, 2);
          todo.push_back(job);
          todo.push_back({param.child, join, eligible_for_batch_mode, &job.children[0], {}});
          todo.push_back({param.table_scan_path, join, eligible_for_batch_mode, &job.children[1], {}});
          continue;
        }
        iterator =
            NewIterator<AlternativeIterator>(thd, mem_root, param.table_scan_path->table_scan().table,
                                             std::move(job.children[0]), std::move(job.children[1]), param.used_ref);
        break;
      }
      case AccessPath::CACHE_INVALIDATOR: {
        const auto &param = path->cache_invalidator();
        if (job.children.is_null()) {
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        iterator = NewIterator<CacheInvalidatorIterator>(thd, mem_root, std::move(job.children[0]), param.name);
        break;
      }
      case AccessPath::DELETE_ROWS: {
        const auto &param = path->delete_rows();
        if (job.children.is_null()) {
          // Setting up tables for delete must be done before the child
          // iterators are created, as some of the child iterators need to see
          // the final read set when they are constructed, so doing it in
          // DeleteRowsIterator's constructor or Init() is too late.
          SetUpTablesForDelete(thd, join);
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        iterator = NewIterator<DeleteRowsIterator>(thd, mem_root, std::move(job.children[0]), join,
                                                   param.tables_to_delete_from, param.immediate_tables);
        break;
      }
      case AccessPath::UPDATE_ROWS: {
        const auto &param = path->update_rows();
        if (job.children.is_null()) {
          // Do the final setup for UPDATE before the child iterators are
          // created.
          if (FinalizeOptimizationForUpdate(join)) {
            return nullptr;
          }
          SetupJobsForChildren(mem_root, param.child, join, eligible_for_batch_mode, &job, &todo);
          continue;
        }
        iterator = CreateUpdateRowsIterator(thd, mem_root, join, std::move(job.children[0]));
        break;
      }
      case AccessPath::SAMPLE_SCAN: {
        // Rapid has no SampleScan implementation;
        return nullptr;
      }
    }

    if (iterator == nullptr) {
      return nullptr;
    }

    if (path->vectorized &&
        (path->type == AccessPath::REF || path->type == AccessPath::REF_OR_NULL || path->type == AccessPath::EQ_REF)) {
      iterator = ShannonBase::Executor::CreateVectorizedLookup(thd, std::move(iterator), path, examined_rows);
      iterator = NewIterator<ShannonBase::Executor::VectorizedRecordIterator>(
          thd, mem_root, std::move(iterator), GetUsedTables(path, true),
          std::min<size_t>(Utils::hash_join_memory_budget(thd), 2 * SHANNON_MB), path->num_output_rows(), "ref");
    }
    binding_transaction.BindPath(path, iterator.get());
    *job.destination = std::move(iterator);
  }

  binding_transaction.Commit();
  return ret;
}

unique_ptr_destroy_only<RowIterator> PathGenerator::CreateIteratorFromAccessPath(THD *thd, OptimizeContext *context,
                                                                                 AccessPath *path, JOIN *join,
                                                                                 bool eligible_for_batch_mode) {
  return PathGenerator::CreateIteratorFromAccessPath(thd, thd->mem_root, context, path, join, eligible_for_batch_mode);
}

}  // namespace Optimizer
}  // namespace ShannonBase
