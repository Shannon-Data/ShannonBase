<!--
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

Copyright (c) 2026, Shannon Data AI and/or its affiliates.
-->

## 1. Overview

Rapid's optimizer rewrites the rapid **Plan IR** (`PlanNode` trees built from
MySQL's access paths) before the plan is lowered back to an `AccessPath` for
execution. Each rewrite is a `Rule` ([rule.h](rule.h)):

```cpp
class Rule : public MemoryObject {
 public:
  virtual void apply(Plan &root) = 0;
  virtual std::string name() = 0;
  std::shared_ptr<CostEstimator> m_cost_estimator;
};
```

All rules:

- are no-ops on a null root; a null plan means "Rapid declines this statement".
- run in `Optimizer::Optimize()` in the fixed order registered by
  `Optimizer::AddDefaultRules()` ([../optimizer.cpp](../optimizer.cpp)).
- emit their decisions into `opt_trace` as objects with a `"decision"` key
  (`rapid_*`) inside `rapid_optimizer_rules.<rule>.decisions`.
- preserve the original `AccessPath` on nodes where possible so a declined or
  failed rewrite falls back to the native execution path.

### Rule order

```
PredicatePushDown  ->  StorageIndexPrune  ->  ProjectionPruning  ->  TopNPushDown
        ->  AggregationPushDown  ->  JoinReOrder  ->  JoinAccessSelection
        ->  CostRefinement
```

The order matters:

1. `PredicatePushDown` exposes single-table predicates.
2. `StorageIndexPrune` turns those predicates into IMCU pruning metadata.
3. `ProjectionPruning` narrows the column set now that predicates are known.
4. `TopNPushDown` absorbs LIMIT only after scan predicates are settled.
5. `AggregationPushDown` and `JoinReOrder` need the final join inputs.
6. `JoinAccessSelection` chooses the join execution strategy (lookup vs hash).
7. `CostRefinement` re-estimates rows after all structural rewrites.

---

## 2. PredicatePushDown

**Trace decision:** `rapid_predicate_pushdown`

Splits a `Filter` condition into conjuncts and pushes each conjunct as close to
a `ScanTable` as semantics allow.

### Behavior

- **Conjunct splitting** — `split_conjunctions()` flattens top-level `AND`
  trees. Each conjunct is moved independently.
- **Below joins** (`push_below_join()`):
  - For a provably **inner** join (`Utils::is_provably_inner_join`), conjuncts
    are partitioned by referenced tables into left-only, right-only, and
    cross-side. Left/right conjuncts are pushed into the respective subtree.
    Cross-side conjuncts are **kept above the join** as a `Filter` because
    moving them to `PlanNode::join_conditions` would drop them from the
    preserved `JoinPredicate`.
  - For **outer joins**, a pre-pass checks whether any pending conjunct is
    NULL-rejecting on the NULL-complemented side (`is_null_rejecting`,
    using `returns_null_on_complement`). If so, the `LEFT JOIN` is rewritten to
    an inner join on a copied `AccessPath`/`JoinPredicate`; the original path
    stays untouched for native fallback.
  - Single-input conjuncts still move through outer/semi joins only on the
    preserved side (and inner side of semi joins). Anti joins and the
    NULL-complemented side of outer joins are barriers.
  - Constant/correlated expressions (`RAND_TABLE_BIT`, `OUTER_REF_TABLE_BIT`)
    and subqueries are retained above.
- **Into scans** (`push_into_scan()`):
  - Only when `scan->vectorized` is true (the Rapid scan is the only iterator
    that evaluates `prune_predicate`).
  - Simple predicates convertible via `Optimizer::convert_item_to_predicate`
    and passing `safe_scan_comparisons()` are attached to
    `scan->prune_predicate` (IMCU skipping) and set `scan->use_storage_index`.
  - Duplicate predicates (including `BETWEEN`/range pairs) are dropped.
  - Complex or unsafe predicates (e.g. `ABS(id) = 5`) become a `Filter` node
    directly above the scan.
  - Selectivity estimates update `scan->estimated_rows` and `scan->cost`.
  - `DBUG_EXECUTE_IF("rapid_keep_like_filter")` forces LIKE filters to stay as
    residual `Filter` nodes for testing.
- **Barriers** — `LOCAL_AGGREGATE` is a semantic barrier: a predicate is only
  pushed across it after proving it references GROUP BY keys exclusively
  (HAVING may read representative values). `STREAM`, `LIMIT`, `TOP_N`,
  `MATERIALIZE_DERIVED`, and `MATERIALIZE_CTE` boundaries are respected;
  derived operands get their own filters pushed internally, never from
  outside.
- **HAVING fusion** — `push_into_ordered_aggregate()` (called during plan
  translation, not from `apply()`) fuses `Filter(SUM(x) > const)` into the
  aggregate's `RapidAggregateParameters::having` for streaming single-key
  DECIMAL SUM aggregates without ROLLUP.

### Example

```
Filter(a.id = b.id AND a.v > 10 AND b.name = 'x')
  HashJoin
    Scan(a)          Scan(b)

=> HashJoin (a.id = b.id)
     Filter(a.v > 10)   Filter(b.name = 'x')   [or scan predicates]
       Scan(a)            Scan(b)
```

---

## 3. StorageIndexPrune

**Trace decision:** `rapid_storage_index_prune`

Marks `ScanTable` nodes so the execution layer can skip whole IMCUs using
min/max-like storage-index metadata, and charges the savings in the cost model.

### Behavior

1. `collect_scan_predicates()` walks the plan and accumulates predicates
   flowing from ancestors into each `ScanTable`.
2. Each predicate is tested by `is_storage_index_candidate()` (simple column
   comparisons, ranges, IN/EQ, suitable column type/function).
3. Candidate predicates are converted with
   `Optimizer::convert_item_to_predicate()` and gated by
   `Utils::is_storage_index_predicate_safe()`, the same safety rule used by
   `PredicatePushDown`.
4. Accepted predicates are merged into `scan->prune_predicate` (ANDing with any
   existing scan predicate) and set `scan->use_storage_index = true`.
5. `estimate_pruning_benefit()` updates:
   - `scan->estimated_rows *= combined row selectivity`
   - `scan->cost` as `2% header scan + 68% IMCU data * (1 - skip_ratio) +
     30% row processing * row_selectivity`, with `skip_ratio` taken as the
     maximum IMCU skip ratio among predicates (conservative).
6. Trace records table, input/candidate predicate counts, and skip reasons
   (`no_imcs_table`, `no_predicates`, `no_storage_index_candidates`).

---

## 4. ProjectionPruning

**Trace decision:** `rapid_projection_pruning`

Sets each `ScanTable::projected_columns` to only the columns the query needs.

### Behavior

1. `collect_referenced_columns()` walks the whole plan and records every field
   referenced in filters, join conditions, aggregates, sort/limit expressions
   and output lists, keyed by `"db.table"`.
2. For each `ScanTable` with an `RpdTable`, the required set is the union of:
   - plan-level referenced columns, and
   - **`TABLE::read_set`** from the MySQL resolver/executor, which is the
     correctness floor for the final SELECT list and other server-side
     consumers. Plan analysis may add columns but never removes a column from
     this floor.
3. The sorted set becomes `scan->projected_columns`.
4. Cost update: `scan->cost *= required/total`; if no columns are required
   (`COUNT(*)`-style), projection stays empty and cost is multiplied by `0.1`
   so the storage layer can use its metadata/row-count fast path.

---

## 5. TopNPushDown

**Trace decision:** `rapid_topn_pushdown`

Absorbs `LIMIT`/`OFFSET` into a directly adjacent `ScanTable`.

### Behavior

- Currently `apply()` implements only the conservative base case: a `LIMIT`
  node whose single child is a `ScanTable` with no side effects
  (`count_all_rows`, `reject_multiple_rows`, `send_records_override` all clear).
- `LIMIT_OFFSET` stores an exclusive boundary; the rule normalizes it to
  `scan->limit` (rows to return after offset) and `scan->offset`.
- Updated `scan->estimated_rows` is `input_rows - offset`, capped by `limit`.
- An ordered scan (`has_required_order`) without an index (`index_no < 0`)
  cannot guarantee order after absorption and is declined.
- Scans, sorts, joins, aggregates and residual filters are conservative
  barriers. `push_limit_recursive()` and the TopN helpers remain in the file
  as a documented successor but are **not wired into `apply()`** yet; they
  require the same correctness proof as aggregation placement before use.

---

## 6. AggregationPushDown

**Trace decision:** `rapid_aggregation_placement`

Walks the plan to move aggregation closer to the data.

### Current wiring

- `apply()` traverses the tree via `push_aggregation_recursive()`.
- `can_apply_two_phase_aggregation()` always returns `false` (reserved for
  future MPP partial/final aggregation; `is_decomposable_aggregate()` and
  `create_two_phase_aggregation()` exist but are not reached).
- `handle_aggregation_node()` keeps the aggregate above a `HashJoin` today:
  each aggregate result is published on shared `Item_sum` state, and the hash
  join only carries joined table columns, so a parent join would observe the
  last row's aggregate cache. The join must first be able to carry aggregate
  result columns per row.

### Aggregate-below-join rewrite (implemented, unit-tested, not wired into `apply()`)

`try_push_below_join()` relocates the same `LocalAgg` node (not a copy) below
one `HashJoin` child and returns the join as the subtree root. It requires all
of the following proofs before estimating cost:

1. Aggregate is hash-grouped (`strategy == HASH`, non-empty `group_by`), no
   ROLLUP (`olap == UNSPECIFIED`), and no parent-dependent
   `hash_output_order`.
2. Join is provably `INNER`.
3. Every GROUP BY key and aggregate argument resolves exclusively to one side.
4. The other side has `child_multiplicity == kAtMostOne`
   (`Utils::prove_at_most_one`), so grouping cannot introduce duplicates that
   would need a second aggregation phase.
5. The pushed side is a bare `ScanTable` or `Filter` over one.
6. Every join-key column read from the pushed side is already a GROUP BY
   column (`group_by_covers_join_keys`).

Then `RpdCostEstimator::AggregatePlacementCost::estimate()` compares
join-first vs aggregate-first cost; unknown or non-finite estimates keep the
original plan. The rewrite is exposed to the gtest fixture
`RapidAggregatePlacementRule` via friendship.
`DBUG_EXECUTE_IF("rapid_aggregate_placement_legacy")` selects the legacy
estimate for A/B testing without bypassing correctness proofs.

---

## 7. JoinReOrder

**Trace decision:** `rapid_join_reorder` (plus `rapid_join_reorder_dp` /
`rapid_join_reorder_greedy` for the legacy helpers)

Reorders proven independent dimension joins after predicate pushdown.

### Behavior

- Declines (with a `cause` in trace) unless the shape is exactly:
  - root `LOCAL_AGGREGATE` over two stacked `HASH_JOIN`s,
  - each join is a simple one-condition inner hash join with a single-table
    build side proven `kAtMostOne`,
  - the deeper input is a `ScanTable` (or a single non-shared
    `MATERIALIZE_DERIVED`) acting as the fact/probe,
  - the other two inputs are plain vectorized `ScanTable` dimensions,
  - each join condition binds exactly the fact plus its dimension.
- Also declines when query hints (`JOIN_ORDER`, `JOIN_PREFIX`, `JOIN_SUFFIX`)
  or `SELECT_STRAIGHT_JOIN` fix the order, or when tables carry `straight` /
  `dep_tables` dependencies.
- Costs only the changed work: the first join's projected intermediate and
  next probe, using `projected_column_layout()` widths and
  `RapidCostConstants`. The rewrite is applied only if the reordered
  intermediate is at least `REORDER_BENEFIT_THRESHOLD` (20%) cheaper.
- Rewrites by copying the two `AccessPath`s on the mem_root, swapping their
  join predicates, children, condition vectors and recomputing multiplicity
  and `estimated_rows`. Original paths stay valid for fallback.
- `MAX_DP_TABLES` (8), the DP/greedy graph reordering (`reorder_with_dp`,
  `reorder_with_greedy`, `build_join_graph`), and their helpers exist but are
  not called by `apply()`; the active implementation is the two-dimension
  star swap above.

---

## 8. JoinAccessSelection

**Trace decision:** `rapid_join_access` (lookup substitution) and
`rapid_group_dependency` (group-key reduction on hashed pipelines)

Chooses the physical strategy for an inner lookup join feeding an aggregate,
and narrows GROUP BY keys when a key is functionally determined.

### Lookup / hash selection (`SelectLookup`)

Runs only under the hypergraph optimizer. Starts from the root, skipping
unary `SORT`, `TOP_N`, `STREAM`, `LIMIT`, `FILTER` wrappers, and requires a
`LOCAL_AGGREGATE` whose input is `NESTED_LOOP_JOIN`.

Eligible lookup shape:

- aggregate is a hash/streaming grouping (or a scalar global aggregate) with
  no materialized source, key set, output-order requirement, straight-join
  option or join-order hint;
- inner side is a `REF` or `EQ_REF` lookup keyed by a single parallel-probe
  field; partitioned, nullable, hash-keypart, reverse-scan and unknown-row-count
  cases decline;
- optional local residual filter, no required sort (or a sort whose order the
  aggregate can discard/restore);
- all three pipeline levels are batch-capable
  (`Utils::AnalyzePipelineCapabilities`).

Costs are computed with `WideningLookupCost()` for both build orientations
(outer as probe vs inner as build) using selectivity estimates from
`SelectivityEstimator` / scan pruning. Then:

- **Parallel lookup** is priced only when at least two workers are possible,
  fanout fits `IndexProbeWindow::kRangeRows`, and the ART range-positioning
  saving on probes exceeds dispatch overhead.
- **Hash join** is priced only when the original predicate itself supplies the
  lookup equality (`MatchesLookup`), the residual filter is local to the inner
  table, no spill is expected, and `force_index`/parameterized paths are
  absent. The newly exposed residual is charged as a full inner scan.
- For scalar aggregates, scattered range-gather bytes are added with
  serial/parallel per-byte coefficients when the layout is numeric-only.
- `Choose()` maps costs to `Keep` / `SerialLookup` / `ParallelLookup` / `Hash`;
  invalid or zero costs always `Keep`. Parallel candidates keep a serial
  fallback if the governor declines workers.
- A `Hash` decision replaces the lookup leaf with a `ScanTable` and the join
  with a `HashJoin`, recomputes `child_multiplicity`, and forces hash grouping
  for non-scalar aggregates.
- A lookup decision sets `loop.serial_lookup` and updates `loop.cost`.

### Group dependency reduction (`ReducedGroupKeys`)

For a multi-key GROUP BY over inner-join scans and a hash aggregate, a strict
subset of the group keys can be used if a complete NOT NULL unique key (primary
or unique, full key parts, matching comparison domain, no coercion) determines
the remaining key through field equalities in the same join graph. The
original `Item` pointers and output representative fields are preserved; only
`agg.group_by` is narrowed and `strategy` becomes `HASH`. Applied either in
`SelectLookup` or, for an already-hashed pipeline (no ROLLUP, no key set),
directly at `apply()` after optionally discarding a redundant grouping sort.
Trace records original/reduced key counts.

---

## 9. CostRefinement

**Trace decision:** `rapid_cost_refinement`

Bottom-up cardinality refinement after every structural rewrite. It does not
change plan shape; it corrects `estimated_rows` using improved inputs and
IMCS statistics (`PlanningStatistics`).

### Behavior

- Recurses into children and into `MATERIALIZE_DERIVED` /
  `MATERIALIZE_CTE` inner plans.
- **MATERIALIZE_DERIVED**: a single non-UNION inner plan with positive rows
  propagates its rows to the derived node.
- **STREAM**: copies child rows.
- **SORT**:
  - with `remove_duplicates` (DISTINCT): uses `PlanningStatistics::Groups` on
    ORDER keys, clamped to child rows and rounded up;
  - otherwise: `min(child_rows, sort->limit)`.
- **LOCAL_AGGREGATE**:
  - no GROUP BY -> 1 row (`implicit_global_group`);
  - GROUP BY -> `PlanningStatistics::Groups` (IMCS single-column NDV or NDV
    product), skipped for ROLLUP/other OLAP types and non-finite/overflowing
    results;
  - trace records source, previous groups, input rows, estimated groups, cost.
- Returns whether anything changed; unknown estimates (`HA_POS_ERROR`, NaN,
  negative) leave the node unchanged.

---

## 10. Debugging

- `opt_trace`: every rule's records live under
  `rapid_optimizer_rules.<rule>.decisions`; each decision object has a
  `"decision"` name and, when declined, a `"cause"` / `"kept"` string.
- DBUG switches:
  - `rapid_disable_join_access_selection` / `rapid_force_vectorized_nlj`
    disable `JoinAccessSelection`;
  - `rapid_aggregate_placement_legacy` selects the legacy placement estimate;
  - `rapid_keep_like_filter` keeps LIKE predicates as residual filters.
- Per-rule timing is logged under `DBUG_PRINT("optimizer", "Rule %s took %s")`.

### Enabling the trace

```sql
SET optimizer_trace = 'enabled=on,format=json';
-- run the query, then:
SELECT TRACE FROM INFORMATION_SCHEMA.OPTIMIZER_TRACE\G
SET optimizer_trace = 'enabled=off';
```

The Rapid rules appear as one entry per rule in `rapid_optimizer_rules`,
each with its `decisions` array. The outer wrapper looks like:

```json
{
  "rapid_optimizer_rules": [
    { "rule": "PredicatePushDown", "decisions": [ /* ... */ ] },
    { "rule": "StorageIndexPrune", "decisions": [ /* ... */ ] },
    { "rule": "ProjectionPruning", "decisions": [ /* ... */ ] },
    { "rule": "TopNPushDown",     "decisions": [ /* ... */ ] },
    { "rule": "AggregationPushDown","decisions": [ /* ... */ ] },
    { "rule": "JoinReOrder",      "decisions": [ /* ... */ ] },
    { "rule": "JoinAccessSelection","decisions": [ /* ... */ ] },
    { "rule": "CostRefinement",   "decisions": [ /* ... */ ] }
  ]
}
```

### Example decision records

Values below are illustrative. Field names match the source exactly.

**PredicatePushDown — predicates pushed into a scan:**

```json
{
  "decision": "rapid_predicate_pushdown",
  "table": "orders",
  "input_predicates": 2,
  "scan_can_enforce_predicates": true,
  "pushed_predicates": 1,
  "already_enforced_predicates": 1,
  "unsafe_predicates": 0,
  "residual_predicates": 0,
  "external_predicates": 0,
  "input_rows": 1500000,
  "scan_rows": 30000
}
```

**PredicatePushDown — outer join simplified because the WHERE clause null-rejects:**

```json
{
  "decision": "rapid_predicate_pushdown",
  "cause": "null_rejecting_outer_join_to_inner",
  "null_side_predicates": 1,
  "null_rejecting_predicates": 1,
  "simplified": true
}
```

**PredicatePushDown — declined through a non-inner join:**

```json
{
  "decision": "rapid_predicate_pushdown",
  "cause": "non_inner_join",
  "retained_predicates": 2
}
```

**StorageIndexPrune — pruning enabled:**

```json
{
  "decision": "rapid_storage_index_prune",
  "table": "orders",
  "input_predicates": 1,
  "candidate_predicates": 1,
  "safe_predicates": 1,
  "pruning_enabled": true,
  "input_rows": 1500000,
  "estimated_rows": 30000,
  "input_cost": 120000.0,
  "estimated_cost": 28200.0
}
```

**StorageIndexPrune — no applicable predicate:**

```json
{
  "decision": "rapid_storage_index_prune",
  "table": "orders",
  "cause": "no_storage_index_candidates"
}
```

**ProjectionPruning — narrow projection:**

```json
{
  "decision": "rapid_projection_pruning",
  "table": "orders",
  "total_columns": 16,
  "required_columns": 3,
  "includes_mysql_read_set": true,
  "input_cost": 28200.0,
  "estimated_cost": 5287.5,
  "chosen": "required_columns"
}
```

**TopNPushDown — LIMIT absorbed into the scan:**

```json
{
  "decision": "rapid_topn_pushdown",
  "limit_end": 110,
  "offset": 10,
  "pushed": true,
  "required_order": false,
  "scan_limit": 100,
  "input_rows": 30000,
  "output_rows": 100
}
```

**TopNPushDown — declined:**

```json
{
  "decision": "rapid_topn_pushdown",
  "limit_end": 110,
  "offset": 10,
  "pushed": false,
  "cause": "semantic_barrier_or_limit_side_effects"
}
```

**AggregationPushDown — placed before join (unit-test / future wiring path):**

```json
{
  "decision": "rapid_aggregation_placement",
  "grouped": true,
  "requires_order": false,
  "exclusive_group_side": 0,
  "unique_other_side": true,
  "estimates_valid": true,
  "groups_from_imcs": true,
  "input_groups_from_imcs": true,
  "input_groups": 25.0,
  "assumes_uniform_matches": false,
  "join_first_cost": 152000.0,
  "aggregate_first_cost": 41000.0,
  "push_aggregation": true,
  "chosen": "aggregate_before_join",
  "selected_subtree_cost": 119000.0
}
```

**AggregationPushDown — declined for correctness:**

```json
{
  "decision": "rapid_aggregation_placement",
  "grouped": true,
  "requires_order": false,
  "exclusive_group_side": 0,
  "unique_other_side": false,
  "cause": "other_side_not_proven_unique"
}
```

**JoinReOrder — declined:**

```json
{
  "decision": "rapid_join_reorder",
  "applied": false,
  "cause": "join_order_fixed_by_hint_or_straight_join"
}
```

**JoinReOrder — star dimensions swapped:**

```json
{
  "decision": "rapid_join_reorder",
  "applied": true,
  "first_dimension": "date_dim",
  "derived_probe": false,
  "probe_width": 24,
  "original_intermediate_cost": 84000.0,
  "reordered_intermediate_cost": 31000.0,
  "previous_fraction": 0.25,
  "first_fraction": 0.03
}
```

**JoinAccessSelection — parallel lookup selected:**

```json
{
  "decision": "rapid_join_access",
  "estimates": [ /* one anonymous object per WideningLookupCost call */ ],
  "table": "customer",
  "probes": 30000,
  "fanout": 1.0,
  "sort_saving": 0.0,
  "serial": 42000.0,
  "parallel": 18500.0,
  "hash": 61000.0,
  "build_outer": false,
  "selected": "parallel_lookup"
}
```

**JoinAccessSelection — hash join chosen, group keys reduced:**

```json
{
  "decision": "rapid_join_access",
  "table": "customer",
  "probes": 30000,
  "fanout": 4.0,
  "sort_saving": 0.0,
  "serial": 120000.0,
  "parallel": 0.0,
  "hash": 48000.0,
  "build_outer": true,
  "original_group_keys": 3,
  "reduced_group_keys": 1,
  "selected": "hash"
}
```

**JoinAccessSelection — kept as-is:**

```json
{
  "decision": "rapid_join_access",
  "kept": "no_saving"
}
```

**JoinAccessSelection — group dependency reduction on a hashed pipeline:**

```json
{
  "decision": "rapid_group_dependency",
  "original_group_keys": 3,
  "reduced_group_keys": 2
}
```

**CostRefinement — aggregate rows refined from IMCS NDV:**

```json
{
  "decision": "rapid_cost_refinement",
  "source": "imcs_single_column_ndv",
  "previous_groups": 1000,
  "input_rows": 30000,
  "estimated_groups": 64.0,
  "cost": 4520.0
}
```
