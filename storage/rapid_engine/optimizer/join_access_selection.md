# Choosing between ART lookups and hash joins in Rapid

**Status** — Proposed design for the hypergraph optimizer, 29 December 2026.
The baseline is the release build at `02f5c5d51`. No execution changes are part of this document.

## Decision

Keep the SQL and the MySQL iterator interface unchanged. For eligible inner equijoins,
compare the existing indexed plan, a parallel Adaptive Radix Tree (ART) lookup, and
a vectorized scan with a hash join. Price each plan through the first parent where
its output order and batch behavior become equivalent to the alternatives.
Retain the current plan when eligibility, correctness or a cost advantage is uncertain.

Register **one new rule, `JoinAccessSelection`**, bringing the total from seven
to eight. Merge `PipelineCapability` and `OrderingOptimization` into shared
optimizer utilities. Both analyses run on demand so the selector can price a
possible batch fallback or replacement sort before changing the tree.

Keep the first change local to a single join. Do not rewrite SQL, add a new
iterator family, change public settings or force an access method by table name.

## Rule order and ownership

Keep the first six registrations in [AddDefaultRules](optimizer.cpp#L1081) in
their current order. Insert the selector between join reordering and final costing.

| Position | Rule | Responsibility |
|---|---|---|
| 1 | `PredicatePushDown` | Move eligible predicates toward scans. Keep residuals available for costing. |
| 2 | `StorageIndexPrune` | Use storage predicates to exclude IMCUs. |
| 3 | `ProjectionPruning` | Identify the fields needed above each operator. |
| 4 | `TopNPushDown` | Preserve the existing direct-scan limit and offset checks. |
| 5 | `AggregationPushDown` | Move aggregation only where join multiplicity permits it. |
| 6 | `JoinReOrder` | Choose the order of relations within eligible subtrees. |
| 7 | **`JoinAccessSelection` (new)** | Choose the access method and legal build orientation for the resulting join. |
| 8 | `CostRefinement` | Refresh estimates for the selected tree without reopening join selection. |

Keep join order and physical selection separate. A lookup may benefit from a
different implementation even when its input tree fails the star-join checks in
`JoinReOrder`. Folding the selector into that rule would exclude Q3 and Q10
unless those checks also changed.

### Shared analyses

Add the following proposed helpers to [utils.h](utils.h) and [utils.cpp](utils.cpp).
They consume the candidate's child properties and the parent's requirements.
Neither helper mutates the plan or runs a separate full-tree pass.

| Proposed helper | Existing logic to share | Result used by the selector |
|---|---|---|
| `AnalyzePipelineCapabilities` | [NestedLoopParallelCapable and BlockingReason](optimizer.cpp#L1125), plus the static checks used by `SelectVectorizedNestedLoop` | Eligibility for batch reads, parallel sources, lookup windows and gathering, with the first blocker and any required row conversion or materialization |
| `AnalyzeOrdering` | [Grouping sort recognition](optimizer.cpp#L391), [query ordering requirements](optimizer.cpp#L470) and the join's `preserves_probe_order` property | Required and delivered key sequences, whether the candidate satisfies them, and any sort that must be retained or added |

Represent ordering with expressions, direction and comparison semantics including
collation. A Boolean flag cannot prove that one order satisfies another. If the
proof fails, keep the sort. Reuse [DropRedundantGroupingSorts](optimizer.cpp#L499)
only after validating the winning candidate. The executor still checks live
cursor metadata, snapshot safety, memory grants and worker admission.

### Integration points

- Add `rules/join_access_selection.h` and `rules/join_access_selection.cpp`.
  List the source in [CMakeLists.txt](../CMakeLists.txt) and register it in
  [optimizer.cpp](optimizer.cpp#L1081).
- Extract read-only cardinality estimation from [CostRefinement](rules/cost_refinement.cpp#L40)
  for use before selection. Keep the mutating refinement pass last. Reuse the
  same cost comparison in enumeration, translation and selection.
- Carry the preferred lookup mode through [NestLoopJoin](query_plan.h#L247)
  and [ToAccessPath](query_plan.cpp#L322) into the existing iterator parameters.
  Preserve the current default when no preference was selected.

## Evidence and scope

The December 29 run used four Rapid workers and DuckDB 1.4.3 with four threads.
The main suite measured seven alternating rounds with result fetch. The following
SF 1.5 experiment used five timed rounds per Rapid alternative after warm-up.

| Query | Original Rapid plan | LINEITEM primary index excluded | What the experiment establishes |
|---|---:|---:|---|
| Q3 | 1,796 ms | 693 ms | A vectorized hash plan can win. Join order also changed. |
| Q10 | 1,428 ms | 5,911 ms | The alternative lost vectorized join and aggregate labels. Keep the original as a candidate. |

DuckDB kept its scan and hash joins after adding an ART index on L_ORDERKEY.
It used that index for a six-row point lookup. The useful comparison is the cost
of processing all candidate rows, including the columns fetched for residual filters.
Neither experiment isolates ART traversal or predicts the gain from a local rewrite.

At SF 1.5 the other 21 queries, excluding Q20, took 8.935 s in Rapid and 3.066 s
in DuckDB by sum of medians. Q3 and Q10 contributed 2.765 s of this 5.869 s gap.
The two queries are the first performance targets. Q20 requires independent work.

The local benchmark artifacts are in `storage/rapid_engine/tools/tpch/results/full_22_20261229/`.
That directory is Git-ignored. The numbers above are included so the design stands
on its own. The [query files](../tools/tpch/queries/) define the workload.

## Where decisions happen today

| Stage | Existing behavior | Design consequence |
|---|---|---|
| [Hypergraph costing](../cost/cost.cpp#L2614) | The lookup comparison in ModifyNestedLoopJoinCost passes build_outer=false. | A legal smaller outer build can be missed before translation. Share the orientation checks. |
| [Translation](optimizer.cpp#L1644) | The translator can prefer an outer build and widen a lookup before Rapid rules run. | Preserve the original alternative until the choice is validated. A late rule cannot recover a discarded access path. |
| [Grouping](optimizer.cpp#L811) | ChooseAggregateStrategy can remove grouping sorts. | Compute required order before granting a sort saving. |
| [Rule execution](optimizer.cpp#L1308) | Rules run over an already translated tree. [JoinReOrder](rules/join_reorder.cpp#L120) expects a local aggregate over a narrow star shape. | SF 1 Q3 and Q10 both report plan_shape_not_eligible. A selector must inspect eligible descendants. |
| [Access path generation](query_plan.cpp#L322) | NestLoopJoin checks row mode and batch consumption again. | Record the actual decision so an earlier batch estimate cannot silently survive a downgrade. |
| [Iterator construction](path/access_path.cpp#L880) and [initialization](../executor/iterators/nested_loop_iterator.cpp#L151) | The factory can choose a native iterator. A vectorized wrapper can also switch to native execution. | Trace both boundaries independently. |

SF 1 Q3 requested hash aggregation. Q10 reported streaming aggregation with
`can_hash=false`. At SF 1.5, 66.7% of Q3 CPU samples included
`NestedLoopIterator::Read`. These observations motivate instrumentation.
They do not identify which check prevented parallel lookup on a particular run.

## Implementation sequence

### 1. Observe the chosen and executed plans

First ship trace-only changes. Assign each eligible join a statement-local identifier
that survives translation and access path generation. Extend existing optimizer traces.
When tracing is disabled, avoid per-row counters and allocations. When enabled, emit
one summary per join, aggregating worker counters on the coordinator.

| Boundary | Proposed fields |
|---|---|
| Enumeration and translation | Candidate, orientation, estimated probes, fanout, projected bytes, cost components, rejection reason |
| Access path and iterator initialization | Requested batch output, selected iterator, actual row or batch mode, first failed eligibility check |
| Execution | Source or window path, workers requested and admitted, keys, candidate row IDs, gathered rows, cursor rows, fallback reason |

Distinguish an unsupported outer source, a non-batch sort, incompatible key metadata,
unsafe residual predicate, small window, unavailable workers and budget refusal.
Reuse [parallel lookup counters](../executor/iterators/record_iterator.cpp#L1901).
Collect the first failed check at the point of decision. Missing trace events alone
cannot establish a fallback, particularly when MySQL truncates optimizer traces.

**Exit criterion** — Explain the path from the Q3 and Q10 optimizer choices to the
actual iterator and worker count in the same execution, with unchanged plans and results.

### 2. Share eligibility and costs

Introduce a statement-local candidate description. It borrows immutable metadata
from the original access path and stores estimates, required fields, order properties,
build orientation and rejection reasons. It never owns cursors, workers or a second
copy of the plan tree. Unknown estimates remain distinct from zero.

Propagate required output columns, ordering and batch demand from parent to child.
Compute delivered order, projected width and supported execution modes from child
to parent. Use three eligibility states — supported, conditional on runtime checks,
and unsupported. Keep snapshot visibility, memory grants and worker admission in
the executor. A global worker limit is an upper bound.

Two parallel lookup mechanisms already exist.

- [Parallel join source](../executor/iterators/nested_loop_iterator.cpp#L885) requires
  a compatible outer source and worker-safe key, filter and projection bindings.
  Workers own their ART cursors and use a pinned snapshot.
- [Window prefetch](../executor/iterators/record_iterator.cpp#L1748) can probe a batch
  of keys in parallel. Gathering columns has stricter requirements than obtaining
  row IDs. Price any remaining cursor work. A small window may run locally.

Use the existing [key checks](../executor/iterators/record_iterator.cpp#L655).
A single integer probe can name a prefix of a composite index and return multiple
rows. Do not infer uniqueness from the primary index name. Never count the two
parallel mechanisms as independent speedups on the same work.

Start with existing fixed-width, non-null, compatible inner equality keys and
supported predicates. Preserve the baseline for unsupported shapes, including
dependent inputs, guarded or null-aware lookups, outer/semi/anti joins, explicit
ordering constraints that cannot be satisfied and conflicting hints.
Existing specialized paths such as Q13's partial count remain untouched.

### 3. Compare alternatives without changing the winner

Extract a shared comparison from [WideningLookupCost](../cost/cost.cpp#L2545).
Use it in enumeration and translation with the same build-side legality checks.
During enumeration, keep the ordinary MySQL path when final properties are unknown.
Do not reject a lookup based on a hypothetical hash plan that cannot yet be built.
Keep physical sizing estimates separate from MySQL's logical output cardinality.

Use existing Rapid cost units. Define K as the number of probe keys, F as expected
matching rows per key before residual filtering, M as K × F, and W as projected
bytes per candidate row. Include filter and join columns even when absent from
the final SELECT. Repeated keys count as repeated probes unless the executor
actually reuses their results.

| Alternative | Work to charge |
|---|---|
| Serial or batched ART | K key encodings and seeks, M visibility checks and gathers, M × W bytes touched, residual evaluation and output |
| Parallel ART | Serial preparation, dispatch per window, eligible worker work divided by effective parallelism, coordinator replay, ordering and merge |
| Scan and hash | Projected scan and filters, build allocation, key and payload copies, hash links, probes, output, synchronization and expected spill |
| Changed parents | Additional sort, row conversion, materialization and aggregate work until output properties match |

Subtract common work once. Audit the existing lookup and scan estimators before
adding incremental charges. Never charge the same gather or copy twice. Only
discount work the iterator can divide. Cap effective parallelism by useful windows,
available tasks and the worker limit. Price conditional paths with a serial fallback
estimate and record both costs. If the choice reverses under plausible fallback
and no admission data is available, retain the baseline.

Evaluate both legal hash orientations using projected build bytes, memory grants and
the existing spill estimator. Retain the spill guard. Give runtime filtering a cost
benefit only when placement is supported and selectivity is defensible.

Calibrate with matched Rapid runs varying key count, fanout, clustered versus
scattered keys, row width, worker count and memory pressure. Validate on held-out
queries and scales. Record predictions in trace without changing the selected plan
until the estimates distinguish selective lookups from broad scans.

### 4. Enable bounded physical selection

Initially reconsider only surviving lookup nodes with a valid original path.
Keep the translated lookup as the fallback and retain the original key bindings,
residuals and ordering requirements through rule execution. Leave joins already
widened by translation unchanged in this release. Reconsidering those joins later
requires saving their lookup alternative before translation discards it.

1. Visit eligible descendants of sort, stream and aggregate nodes. Carry parent
   requirements through these wrappers. Never move a join across a limit, window,
   deduplication, materialization or aggregation boundary.
2. Price the unchanged plan, supported lookup modes and legal hash orientations.
   Preserve the join order in this first version. Keep the baseline on ties,
   non-finite costs or unknown safety properties.
3. For lookup winners, pass the preferred mode through the internal nested-loop
   parameters. Recheck eligibility during initialization. Parallel refusal uses
   the existing serial path before consuming input. Once output starts, resume
   from a proven cursor position or propagate the error. Never restart emitted rows.
4. For a hash winner, reuse the translator's scan conversion and equality creation.
   Preserve residual filters exactly once, retain all key fields, and rebuild
   field bindings and multiplicity proofs after swapping children. Validate the
   prospective replacement before transferring ownership of the original children.
5. Recompute affected projections, ordering, batch demand and costs up to the
   parent. Commit only if all required properties still hold. Use existing
   ToAccessPath and iterator factories. Do not switch algorithms during a scan.

A grouping sort may be removed only if the aggregate can hash and no consumer
requires its order. Preserve final ORDER BY, ordered LIMIT, duplicate removal and
streaming group order. Reuse [grouping sort checks](optimizer.cpp#L439).
For Q10, reject a hash alternative that breaks required streaming order unless
the replacement explicitly restores that order and includes its cost.

### 5. Expand only where measurements justify it

If Q3 still loses because the local alternative has the wrong join order, extend
JoinReOrder to compare one adjacent inner-join exchange under safe wrappers.
Price the projected intermediate rows for both orders. Preserve dependencies,
hints, key bindings and join multiplicity. Avoid a second unrestricted join search.

If parallel ART spends most time gathering values, first prototype grouping row IDs
by IMCU within one bounded window. Carry the outer ordinal and duplicate position
through the gather. Restore required order before output. Include permutation
buffers in the grant. Defer scheduler changes until dispatch costs are measured.

## Independent reliability work

**Q20 takes priority over enabling new choices.** The first SF 1.5 attempt aborted
at the [aggregate memory transfer check](../executor/iterators/aggregate_iterator.cpp#L7138).
The retry took 18,172 ms versus 150 ms in DuckDB. A separate run recorded two
local spills and 66.3% inclusive CPU samples under FinalizeHashSpill.

Reproduce under constrained grants. Capture retained partial bytes, auxiliary share,
arena usage and granted bytes before and after growth. Check available capacity
before subtraction. If the transfer cannot fit, use a proven spill path or return
a controlled resource error. Keep the invariant and test cleanup after cancellation.
The trigger remains unconfirmed. Benchmark spill merging separately from join selection.

Q1 and Q6 provide execution controls. At SF 1.5 Q1 took 510 versus 208 ms and Q6
took 45 versus 39 ms. Profile expression reuse and column copying separately if Q1
remains slow. A join rule has no direct benefit for these scans.

## Verification and rollout

| Test | Required evidence |
|---|---|
| Rule integration | Verify the eight-rule order in `rapid_optimizer_rules`. Both analyses leave the input unchanged. A rejected candidate preserves the original plan and costs. |
| Capability and order | Cover a non-batch sort, runtime worker refusal, a compatible ordering prefix, mismatched direction or collation, and a streaming aggregate that requires its input sort. |
| [Join cost units](../../../unittest/gunit/secondary_engine/rapid_columnar_join_work-t.cc) | Both orientations, unknown statistics, ties, fanout, width, spill boundary, overflow, one worker and denied parallelism |
| [Nested-loop units](../../../unittest/gunit/secondary_engine/rapid_nested_loop-t.cc) | Repeated keys, misses, composite prefixes, residual filters, window resume, preserved order and no duplicate replay |
| [Secondary-engine MTR](../../../mysql-test/suite/secondary_engine/t/) | Extend shannon_batch_lookup_selection and shannon_parallel_ordered_probe. Run shannon_morsel_join_build, shannon_hash_join_spill, shannon_outer_join_pushdown and shannon_hash_aggregate_spill. |
| Differential SQL | Compare every candidate to the unchanged plan. Check values, duplicates, NULLs and required ordering, including ties and LIMIT. Test forced budget refusal, cancellation, concurrent updates and snapshot visibility. |
| Performance | Run all 22 queries at SF 0.5, 1 and 1.5 with one and four workers. Alternate baseline and candidate on the same host and data, one warm-up plus seven measured rounds including fetch. Save plans, actual strategies, grants, spills and all samples. |

**Proposed release criteria** — Require correct results, no assertion or hang, and
repeatable improvement on Q3 or Q10 with no repeatable regression above 5% on
the other query, Q9, Q13 or the sum of medians at each scale. Repeat borderline
comparisons in a second independent run. Report Q20 both separately and in the
full total. A crash fails the run. Report optimizer time separately for short queries.

Land diagnostics, shared costing, then selection in separate changes. Keep the old
choice available during comparison through test-only controls. If the selector
fails a gate, leave it observational and retain the working execution path.
