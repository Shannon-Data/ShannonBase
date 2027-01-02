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

   The fundmental code for imcs optimizer.
*/
#ifndef __SHANNONBASE_COST_H__
#define __SHANNONBASE_COST_H__
#include <algorithm>
#include <cmath>
#include "storage/rapid_engine/include/rapid_types.h"

#include "include/my_base.h"
#include "sql/handler.h"  //Cost_estimator

#include "sql/opt_costconstants.h"
#include "sql/opt_costmodel.h"
#include "storage/rapid_engine/optimizer/query_plan.h"

class THD;
class Item;
class Item_cond;
class Item_func;
class JOIN;
class AccessPath;
struct JoinHypergraph;
struct RelationalExpression;

namespace ShannonBase {
class Rapid_execution_context;

namespace Imcs {
class RpdTable;
class Predicate;
class ColumnStatistics;
}  // namespace Imcs

namespace Optimizer {
/**
 * MySQL Cost Model Constants (for reference)
 *
 * These are the default values from MySQL's server_cost and engine_cost tables.
 * Query them with: SELECT * FROM mysql.server_cost;
 */
struct MySQLCostConstants {
  // Server costs (CPU operations)
  static constexpr double ROW_EVALUATE_COST{0.1};        // Cost to evaluate WHERE on a row
  static constexpr double KEY_COMPARE_COST{0.05};        // Cost to compare two keys
  static constexpr double MEMORY_TEMPTABLE_CREATE{1.0};  // Cost to create temp table in memory
  static constexpr double MEMORY_TEMPTABLE_ROW{0.1};     // Cost per row in memory temp table
  static constexpr double DISK_TEMPTABLE_CREATE{20.0};   // Cost to create temp table on disk
  static constexpr double DISK_TEMPTABLE_ROW{0.5};       // Cost per row in disk temp table

  // Engine costs (I/O operations)
  static constexpr double MEMORY_BLOCK_READ{0.25};  // Cost to read block from buffer pool
  static constexpr double IO_BLOCK_READ = 1.0;      // Cost to read block from disk (SSD)
  static constexpr double DISK_SEEK_COST{2.0};      // Cost of disk seek operation
};

struct RapidCostConstants {
  // IMCU memory read (DRAM ~50GB/s, each IMCU ~4MB)
  // vs MySQL IO_BLOCK_READ=1.0 (disk I/O)
  static constexpr double kImcuReadCost{0.01};

  // Vectorized CPU cost per row (AVX2, 8 doubles/cycle)
  // vs MySQL ROW_EVALUATE_COST=0.1
  static constexpr double kVectorCpuPerRow{0.002};

  // Columnar decompression cost per cell
  static constexpr double kVectorDecompCostPerCell{0.0005};

  // NULL bitmap check (SIMD bit operations)
  static constexpr double kNullBitmapCheckCost{0.0001};

  // Hash Build per row
  static constexpr double kHashBuildPerRow{0.003};

  // Hash Probe per row
  static constexpr double kHashProbePerRow{0.002};

  // Memory write (materialization)
  static constexpr double kMemoryWritePerRow{0.001};

  // Minimum rows for offload (small tables not worth offloading)
  static constexpr ha_rows kMinRowsForOffload{1000};

  // Placeholder row count used when a table has no row-count statistics yet (e.g. never
  // ANALYZEd). Distinct from kMinRowsForOffload above despite the same value today: this is a
  // fallback estimate for costing, not an offload-eligibility threshold.
  static constexpr ha_rows kDefaultRowsForMissingStats{1000};

  // Fraction of MySQL's per-row/per-block cost that a columnar read is assumed
  // to take, crediting cache locality: only the projected columns are touched
  // and each is contiguous. Applied to both the CPU and the memory factor.
  static constexpr double kColumnarEfficiency{0.7};

  // Fraction of the uncompressed I/O an IMCU read is assumed to cost, crediting
  // LZ4/ZSTD/dictionary compression for moving fewer bytes.
  static constexpr double kCompressionBenefit{0.5};

  // Selectivity assumed for a filter when no table under it produced a
  // selectivity below 1.0 -- including when the predicate fell back to
  // kUnknownPredicateSelectivity -- i.e. the value that stands in for "we have
  // no usable estimate at all". Deliberately looser than
  // kDefaultJoinSelectivity.
  static constexpr double kUnestimatedFilterSelectivity{0.3};

  // Discount for whole-query parallelism applied to the base factor. 1.0 --
  // none -- because parallelism is operator-specific and credited where it is
  // modelled: ModifyHashJoinCost() discounts build and probe work for
  // Executor::Parallel::MaxThreads() when the input is a batch-capable scan and
  // the hash table fits without spilling. ColumnChunk remains single-consumer
  // (executor/iterators/iterator.h), so workers own disjoint chunks and no
  // other operator gets a blanket discount. This used to be scaled by
  // sysconf(_SC_NPROCESSORS_ONLN), down to 0.5 on a 64-core box, which told the
  // hypergraph optimizer that Rapid would run every plan ~2x faster than it
  // can. Raise this only when an operator gains parallelism that is not
  // already priced at its call site.
  static constexpr double kParallelismFactor{1.0};

  // Unit-of-work multipliers.
  // Each is a dimensionless fraction applied to one of the estimator's three
  // calibrated factors -- m_cpu_factor (MySQL ROW_EVALUATE_COST), m_memory_factor
  // (MEMORY_BLOCK_READ) or m_io_factor (IO_BLOCK_READ) -- to price one unit of
  // work: a row, a cell, an IMCU or a megabyte.  A value of 1.0 means "one unit
  // costs exactly what the corresponding MySQL operation costs".
  //
  // They are deliberately separate constants even where two share a value
  // today: they answer different questions, and collapsing them would couple
  // unrelated calibrations to each other.  The units are in the names --
  // PerRow/PerCell/PerImcu/PerMb says what the multiplier is multiplied by.

  // Materializing one row of a hash join's output.
  static constexpr double kHashJoinOutputPerRow{0.001};
  // Initial byte-work weights relative to calibrated memory/CPU costs. These
  // supplement per-row costs; they are not a measured bandwidth guarantee.
  static constexpr double kHashBuildCopyPerByte{0.00001};
  static constexpr double kHashKeyPerByte{0.00001};
  // Per-row CPU in the metadata-only scan estimate, which has no column detail
  // to work from (cost(Type::SCAN, CostInputs::Cards(rows, num_imcus))).
  static constexpr double kMetadataScanPerRow{0.001};
  // Evaluating a non-equijoin predicate against one row of join output.
  static constexpr double kJoinPredicatePerRow{0.005};
  // Probing a hash table for one row, in the string-dictionary path.
  static constexpr double kHashLookupPerRow{0.001};
  // Decoding one row through a string column's dictionary.
  static constexpr double kDictDecodePerRow{0.002};
  // Copying one byte of a decoded string out of the dictionary arena.
  static constexpr double kStringCopyPerByte{0.0001};
  // Testing one (row, nullable column) pair against a NULL bitmap.
  static constexpr double kNullCheckPerCell{0.0001};

  // Decompressing one megabyte of column data.
  static constexpr double kDecompressionPerMb{0.01};
  // Touching one megabyte of hash-table memory.
  static constexpr double kMemoryAccessPerMb{0.1};
  // Per-megabyte bookkeeping overhead of the hash table itself.
  static constexpr double kHashTableOverheadPerMb{0.01};

  // Reading one IMCU's header without reading its data.
  static constexpr double kImcuMetadataPerImcu{0.001};
  // Reading one IMCU that storage-index pruning could not skip.
  static constexpr double kPrunedImcuScanPerImcu{0.1};
  // Reading one IMCU when there is no storage index to prune with.
  static constexpr double kFullImcuScanPerImcu{0.2};
  // Discount on per-IMCU I/O when a storage index narrowed the read.
  static constexpr double kPrunedImcuIoDiscount{0.5};
  // Seeking from one column's data to the next in a multi-column scan.
  static constexpr double kColumnSeekPerColumn{0.01};

  // Storage-index pruning is approximate: min/max ranges overlap, so some IMCUs
  // are read and then discarded. Budget 10% more IMCUs than selectivity implies.
  static constexpr double kStorageIndexFalsePositiveFactor{1.1};
  // Assumed on-disk size of a column as a fraction of its unpacked width.
  static constexpr double kColumnCompressionRatio{0.3};

  // Selectivity used when a predicate cannot be analysed at all -- an unknown
  // function, a non-field argument, wrong arity, or an unrecognised node.
  // A predicate the analyzer does understand but lacks statistics for uses its
  // own fixed heuristics (PredicateAnalyzer::estimate_without_stats, and
  // SelectivityEstimator::estimate_selectivity_fallback when no Rapid table is
  // found) rather than this value. Distinct from kUnestimatedFilterSelectivity,
  // which applies when the predicate *was* understood but no table under it
  // produced a selectivity below 1.0.
  static constexpr double kUnknownPredicateSelectivity{0.5};

  // Hash-join spill estimation (EstimateHashSpillBytes, cost.cpp).
  // Sizes and pass counts rather than fractions of the calibrated factors, so
  // they get their own section.
  // Bytes in one I/O block. MySQL's block-read costs are calibrated per block,
  // so spilled bytes are converted to blocks before multiplying by io_factor.
  static constexpr double kIoBlockBytes{16384.0};
  // An ordered spill writes each byte out once and reads it back once.
  static constexpr double kSpillWriteReadPasses{2.0};
  // Retained hash metadata per build row, on top of the record image.
  static constexpr double kHashEntryOverheadBytes{32.0};
  // Join key plus row-id/flag carried by each spilled output row.
  static constexpr double kSpillOutputRowExtraBytes{9.0};
  // Floor on the hash-join memory grant: a smaller SQL budget would otherwise
  // make every join look like it spills.
  static constexpr size_t kMinHashJoinMemoryGrant = 4 * 1024 * 1024;
  // The grant is split between the build side and the probe/partition side.
  static constexpr size_t kHashJoinGrantParts{2};
  // The executor gives the build three quarters of its grant; the spill
  // estimate has to price the build against the same share.
  static constexpr size_t kHashJoinBuildGrantDivisor{4};

  // Plan-tree node costs, used by cost(const Plan &) when a query is priced
  // from Rapid's own PlanNode tree rather than from a JOIN or an AccessPath.
  // Same convention as above: a fraction of one of the calibrated factors.
  static constexpr double kPlanScanPerRow{0.001};
  static constexpr double kPlanSortPrepPerRow{0.005};
  static constexpr double kPlanHashBuildPerRow{0.05};
  static constexpr double kPlanHashProbePerRow{0.01};
  static constexpr double kPlanFilterPerRow{0.005};
  static constexpr double kPlanAggregatePerRow{0.02};
  // Top-N and full sort are both charged per row per log2 of the rows kept.
  static constexpr double kPlanHeapSortPerRow{0.01};
  static constexpr double kPlanFullSortPerRow{0.02};
  // A LIMIT node truncates an already-produced stream; charge one row's CPU.
  static constexpr double kPlanLimitCost{0.001};
  // Fraction of a scan's cost left after storage-index pruning is applied to
  // the whole node, i.e. "assume SI keeps 20% of the work".
  static constexpr double kPlanStorageIndexDiscount{0.2};

  // ART index access. The per-cost constants here are absolute costs in Rapid
  // units, not fractions of a factor: the ART lives in memory and is priced
  // directly. The factors and thresholds in the same block are relative.
  // Fixed setup for positioning an ART range cursor, before any row is read.
  static constexpr double kArtRangeSetupCost{0.01};
  // Per-probe cost of a nested-loop index lookup as executed: iterator restart,
  // ART descent and row materialisation that a batch does not amortise.
  static constexpr double kIndexLookupFixedOverhead{0.01};
  // Walking one row of an ART range once the cursor is positioned.
  static constexpr double kArtRangePerRow{0.0001};
  // Walking one row of a full ART scan, which has no range to narrow it.
  static constexpr double kArtScanPerRow{0.0005};
  // Gathering the rows an ART walk identified out of the column store. Above
  // 1.0 because the row ids arrive in key order, so the fetch is scattered
  // across IMCUs rather than sequential.
  static constexpr double kArtBatchFetchFactor{1.5};
  // Ordered grouping over a secondary index walks row ids in secondary-key
  // order and gathers rows scattered across the column store. Charging that
  // gather as a multiple of the clustered ordered-scan rate keeps the hash
  // aggregate for secondary-key groupings.
  static constexpr double kArtSecondaryOrderedFactor{2.0};
  // Ceiling on the share of a table an equality lookup is assumed to return,
  // so a bad/absent NDV cannot make an index lookup look like a full scan.
  static constexpr double kIndexLookupMaxSelectivity{0.1};
  // Above this many outer rows, an INNER nested-loop index lookup is rejected
  // once the hash-join comparison also favours widening: per-row ART probes and
  // row materialization do not amortize once the loop runs into the thousands.
  // Rejection applies only to a direct lookup whose inner table is small and
  // when the query has no semi/anti join edge.
  static constexpr double kMaxNestedLoopIndexLookups{4096.0};
  // Outer-row ceiling for rejecting an ANTI (or a SEMI over a hash-join outer)
  // lookup, once hash-join widening wins or the inner table exceeds 16x the
  // outer rows.
  static constexpr double kMaxAntiJoinIndexLookups{1024.0};
  // Below this selectivity an index scan is assumed to beat a column scan.
  static constexpr double kArtScanSelectivityThreshold{0.5};
  // Storage-index skipping is less effective than raw selectivity suggests --
  // rows matching a range are clustered, not spread evenly over IMCUs -- so
  // damp the skip ratio before applying it.
  static constexpr double kIndexScanImcuSkipDamping{0.7};
};

/** Inputs for the unified metadata/operator cost estimator. */
struct CostInputs {
  // JOIN, HASH_JOIN, SCAN, TABLE_SCAN, INDEX_SCAN.
  ha_rows first_card{0};
  ha_rows second_card{0};

  // SORT: rows, retained_rows, per_row_cost.
  // LIMIT: rows, limit (end row), offset.
  // NESTED_LOOP_JOIN: rows (outer rows).
  double rows{0};
  double retained_rows{0};
  double limit{0};
  double offset{0};
  double per_row_cost{0};

  // Child/outer cost components for SORT, LIMIT, NESTED_LOOP_JOIN.
  double operand_startup{0};
  double operand_streaming{0};
  double operand_reusable{0};

  // Inner cost components for NESTED_LOOP_JOIN.
  double inner_startup{0};
  double inner_streaming{0};
  double inner_reusable{0};

  // MATERIALIZE: child total input cost, write cost, and rescan cost.
  double input_cost{0};
  double write_cost{0};
  double scan_cost{0};

  // LIMIT: count_all_rows. MATERIALIZE: rematerialize per scan.
  bool flag{false};

  static CostInputs Cards(ha_rows first, ha_rows second) {
    CostInputs inputs;
    inputs.first_card = first;
    inputs.second_card = second;
    return inputs;
  }
};

/**
 * Cost Estimator Base Class
 */
class CostEstimator : public MemoryObject {
 public:
  virtual ~CostEstimator() = default;

  enum class EngineType : uint8_t {
    MYSQL = 0,  // MySQL's own cost model (InnoDB statistics)
    RAPID,      // Rapid Engine cost model (IMCS statistics)
  };

  enum class Type : uint8_t {
    JOIN = 0,   // symmetric join cost (smaller input builds)
    HASH_JOIN,  // oriented build/probe hash join cost
    SCAN,       // metadata-only scan cost (rows, IMCUs)
    TABLE_SCAN,
    INDEX_SCAN,
    NESTED_LOOP_JOIN,
    FILTER,
    AGGREGATE,
    SORT,
    MATERIALIZE,
    LIMIT,
    REMOVE_DUPLICATES,
    UNION,
  };

  // to calc the cost of `query_plan`.
  virtual double cost(const Plan &query_plan) = 0;
  virtual double cost(const JOIN *join) = 0;

  /**
   * Unified metadata/operator cost estimate.
   *
   * Returns the total cost, or NaN when the inputs are invalid. Operators with
   * startup/rescan semantics also fill optional `startup` and `reusable`
   * components: LIMIT, MATERIALIZE, SORT, and NESTED_LOOP_JOIN. Metadata-only
   * kinds (JOIN, HASH_JOIN, SCAN, TABLE_SCAN, INDEX_SCAN) ignore them.
   */
  virtual double cost(Type type, const CostInputs &inputs, double *startup = nullptr, double *reusable = nullptr) = 0;

  // Full scan cost using table/access-path metadata.
  virtual double cost(const THD *, const Imcs::RpdTable *, const AccessPath *) = 0;

  virtual inline double cpu_factor() const { return m_cpu_factor; }

  virtual inline double memory_factor() const { return m_memory_factor; }

  virtual inline double io_factor() const { return m_io_factor; }

 protected:
  EngineType m_cost_estimator_type{EngineType::MYSQL};
  double m_cpu_factor{0.0};
  double m_memory_factor{0.0};
  double m_io_factor{0.0};
};

/**
 * Rapid Engine Cost Estimator
 *
 * Cost factors are calibrated relative to MySQL's cost model:
 * - cpu_factor: Relative to MySQL's ROW_EVALUATE_COST (0.1)
 * - memory_factor: Relative to MySQL's MEMORY_BLOCK_READ (0.25)
 * - io_factor: Relative to MySQL's IO_BLOCK_READ (1.0)
 */
class RpdCostEstimator : public CostEstimator {
 public:
  // Rapid-specific work models share this estimator namespace and cost units.
  // Byte counts supplement, rather than replace, the calibrated per-row costs.
  // Row estimates are the filtered AccessPath estimates, never base table sizes.
  struct ColumnarJoinCostEstimator {
    double build_copy_bytes{0};
    double key_bytes{0};
    double retained_bytes{0};

    double bucket_bytes{0};
    double parallel_build_bytes{0};

    static ColumnarJoinCostEstimator estimate(double build_rows, double probe_rows, double projected_width,
                                              double key_width, bool direct_key = false);
  };

  // Compare only transport/consumer work: scalar REF probing is common to both
  // alternatives. Rates are supplied by the engine cost model, not by a switch.
  struct NestedLoopBatchEstimator {
    // Batch workspace heuristic: two packed row-image copies (outer/inner or
    // materialization/resume), two columnar batch buffers, and rounded
    // per-row/per-column control overhead.
    static constexpr double kMaxBatchRows{1024.0};
    static constexpr double kRecordImageCopies{2.0};
    static constexpr double kColumnBufferCopies{2.0};
    static constexpr double kRowControlBytes{32.0};
    static constexpr double kColumnControlBytes{256.0};

    double scalar{0}, batches{0}, retained_bytes{0};
    bool valid{false};

    bool choose_batches() const { return valid && batches < scalar; }

    static NestedLoopBatchEstimator estimate(double rows, double columns, double string_columns,
                                             double normalized_width, double record_width, double budget,
                                             double consumer_per_row, double cell_copy, double dictionary_lookup,
                                             double batch_setup, double byte_copy) {
      for (double value : {rows, columns, string_columns, normalized_width, record_width, budget, consumer_per_row,
                           cell_copy, dictionary_lookup, batch_setup, byte_copy})
        if (!std::isfinite(value) || value < 0) return {};
      if (rows == 0 || columns == 0 || string_columns > columns || consumer_per_row == 0) return {};

      const double capacity = std::min(kMaxBatchRows, std::max(1.0, std::ceil(rows)));
      const double retained = kRecordImageCopies * record_width + kColumnBufferCopies * capacity * normalized_width +
                              kRowControlBytes * capacity + columns * kColumnControlBytes;
      if (!std::isfinite(retained) || retained > budget) return {};

      const double common = rows * columns * cell_copy;
      // Row transport decodes dictionary strings one row at a time as well;
      // charge that work to both paths so batching is chosen on the saved
      // per-row call overhead and setup, not on whether the projection has
      // three or more dictionary columns.
      const double dictionary = rows * string_columns * dictionary_lookup;
      const double scalar = common + dictionary + rows * consumer_per_row;
      const double batch = common + dictionary +
                           std::ceil(rows / capacity) * (batch_setup + kRecordImageCopies * record_width * byte_copy);
      if (!std::isfinite(scalar) || !std::isfinite(batch)) return {};
      return {scalar, batch, retained, true};
    }
  };

  // Incremental work when choosing between an already ordered input and hash
  // aggregation of the same rows. Eligibility and proof of ordering belong to
  // the translator; this model cannot manufacture an ordering.
  struct AggregateOrderEstimator {
    double groups{0};
    double index_rows{0};
    double spill_bytes{0};
    bool valid{false};

    static AggregateOrderEstimator estimate(double rows, double groups, double spill_row_bytes, double group_bytes,
                                            double budget) {
      if (!std::isfinite(rows) || !std::isfinite(groups) || !std::isfinite(spill_row_bytes) ||
          !std::isfinite(group_bytes) || !std::isfinite(budget) || rows <= 0 || groups <= 0 || groups > rows ||
          spill_row_bytes < 0 || group_bytes <= 0 || budget < 0)
        return {};

      const double retained = groups * group_bytes;
      if (!std::isfinite(retained)) return {};

      const double resident = std::min(1.0, budget / retained);
      const double spill = (1.0 - resident) * rows * spill_row_bytes;

      if (!std::isfinite(spill)) return {};
      return {groups, rows, spill, true};
    }

    bool prefer_ordered(double group_init_cost, double index_row_cost, double spill_byte_cost) const {
      return valid && index_rows * index_row_cost < groups * group_init_cost + spill_bytes * spill_byte_cost;
    }
  };

  // Compare only work changed by moving an aggregate across a unique INNER join.
  // Scans and the unchanged join side cancel out. Semantic proof belongs to the rule.
  struct AggregatePlacementCost {
    double join_first{0};
    double aggregate_first{0};
    bool valid{false};
    double input_groups{0};
    bool assumes_uniform_matches{true};

    static constexpr double kRequiredCostRatio{0.8};

    bool push_aggregation() const { return valid && aggregate_first < join_first * kRequiredCostRatio; }

    static AggregatePlacementCost estimate(double input_rows, double joined_rows, double output_groups, bool build_side,
                                           double input_groups = -1) {
      if (!std::isfinite(input_rows) || !std::isfinite(joined_rows) || !std::isfinite(output_groups) ||
          input_rows <= 0 || joined_rows <= 0 || joined_rows > input_rows || output_groups <= 0 ||
          output_groups > joined_rows)
        return {};

      // The available group estimate is AFTER the join. Extrapolate with its match
      // fraction; using it unchanged would underprice pre-aggregation precisely
      // when a selective join removes most groups. This assumes uniform matches.
      const bool uniform = input_groups == -1;
      if (!uniform && (!std::isfinite(input_groups) || input_groups < output_groups || input_groups > input_rows))
        return {};

      const double groups = uniform ? std::min(input_rows, (output_groups / joined_rows) * input_rows) : input_groups;
      const double join_row = build_side ? RapidCostConstants::kHashBuildPerRow + RapidCostConstants::kMemoryWritePerRow
                                         : RapidCostConstants::kHashProbePerRow;
      const double agg_row = RapidCostConstants::kVectorCpuPerRow * 2.0;
      const double first = input_rows * join_row + joined_rows * agg_row;
      const double pushed = input_rows * agg_row + groups * join_row;
      if (!std::isfinite(first) || !std::isfinite(pushed)) return {};

      return {first, pushed, true, groups, uniform};
    }
  };

  static constexpr double VECTOR_CPU_FACTOR{0.001};  // vectorized CPU factor
  static constexpr double HASH_BUILD_FACTOR{0.02};   // Hash building cost factor
  static constexpr double HASH_PROBE_FACTOR{0.01};   // Hash probing cost factor
  // Cost per row fetched by an index lookup into a Rapid index, relative to
  // cpu_factor. Cheaper than InnoDB's eq_ref (no page fetch), but well above a
  // single row evaluation.
  static constexpr double INDEX_LOOKUP_FACTOR{1.0};
  // Per-row sort cost, relative to cpu_factor. The greedy optimizer charges a
  // flat one cost unit per sorted row (consider_plan(), sql/sql_planner.cc);
  // this is that same heuristic expressed in Rapid's CPU unit.
  static constexpr double SORT_FACTOR{1.0};

  RpdCostEstimator(double cpu_factor, double mem_factor, double io_factor) {
    m_cost_estimator_type = CostEstimator::EngineType::RAPID;
    m_cpu_factor = cpu_factor;
    m_memory_factor = mem_factor;
    m_io_factor = io_factor;  // IMCS in memory, IO factor is very low
  }

  /**
   * calc the cost of `query_plan`, the total query tree.
   */
  double cost(const Plan &query_plan) override;
  /**
   * calc the cost of `join`.
   */
  double cost(const JOIN *join) override;
  /**
   * Metadata-only cost estimate. The two cardinalities mean:
   * JOIN: left/right cards; HASH_JOIN: build/probe cards; SCAN: rows/IMCUs.
   */
  double cost(Type type, const CostInputs &inputs, double *startup = nullptr, double *reusable = nullptr) override;

  /** Full scan cost using table/access-path metadata. */
  double cost(const THD *, const Imcs::RpdTable *, const AccessPath *) override;

 private:
  Imcs::RpdTable *get_rapid_table(TABLE *table);
  double calculate_scan_cost_detailed(TABLE *table, ha_rows total_rows, double filter_selectivity,
                                      bool can_use_storage_index, JOIN_TAB *tab);
  double calculate_hash_join_cost_detailed(double probe_rows, double build_rows, JOIN_TAB *tab);

  /**
   * Calculate the cost of a vectorized scan operation on a columnar table
   *
   * @param table: MySQL TABLE structure
   * @param selectivity: Expected filter selectivity (0.0 - 1.0)
   * @param pruned: Whether storage index pruning can be applied
   * @return: Estimated total scan cost
   */
  double calculate_vectorized_scan_cost(TABLE *table, double selectivity, bool pruned);

  /**
   * Calculate IMCU-level I/O cost
   *
   * @param num_imcus: Number of IMCUs in the table
   * @param selectivity: Filter selectivity
   * @param pruned: Whether storage index pruning is enabled
   * @return: IMCU I/O cost
   */
  double calculate_imcu_io_cost(size_t num_imcus, double selectivity, bool pruned);

  /**
   * Calculate column scanning cost
   *
   * @param table: MySQL TABLE structure
   * @param rpd_table: Rapid table metadata (may be nullptr)
   * @param total_rows: Total number of rows
   * @param selectivity: Filter selectivity
   * @param pruned: Whether storage index pruning is enabled
   * @return: Column scan cost
   */
  double calculate_column_scan_cost(TABLE *table, Imcs::RpdTable *rpd_table, ha_rows total_rows, double selectivity,
                                    bool pruned);

  /**
   * Calculate decompression cost
   *
   * @param table: MySQL TABLE structure
   * @param rpd_table: Rapid table metadata (may be nullptr)
   * @param total_rows: Total number of rows
   * @param selectivity: Filter selectivity
   * @param pruned: Whether storage index pruning is enabled
   * @return: Decompression CPU cost
   */
  double calculate_decompression_cost(TABLE *table, Imcs::RpdTable *rpd_table, ha_rows total_rows, double selectivity,
                                      bool pruned);

  /**
   * Calculate dictionary decoding cost
   *
   * @param table: MySQL TABLE structure
   * @param rpd_table: Rapid table metadata (may be nullptr)
   * @param total_rows: Total number of rows
   * @param selectivity: Filter selectivity
   * @return: Dictionary decoding cost
   */
  double calculate_dictionary_decoding_cost(TABLE *table, Imcs::RpdTable *rpd_table, ha_rows total_rows,
                                            double selectivity);

  /**
   * Calculate NULL bitmap scanning cost
   *
   * @param table: MySQL TABLE structure
   * @param total_rows: Total number of rows
   * @param selectivity: Filter selectivity
   * @return: NULL bitmap check cost
   */
  double calculate_null_bitmap_cost(TABLE *table, ha_rows total_rows, double selectivity);

  /**
   * Calculate filter evaluation cost
   *
   * @param table: MySQL TABLE structure
   * @param total_rows: Total number of rows
   * @param selectivity: Filter selectivity
   * @return: Filter evaluation cost
   */
  double calculate_filter_evaluation_cost(TABLE *table, ha_rows total_rows, double selectivity);

  /**
   * Calculate memory bandwidth cost
   *
   * @param table: MySQL TABLE structure
   * @param total_rows: Total number of rows
   * @param selectivity: Filter selectivity
   * @return: Memory bandwidth cost
   */
  double calculate_memory_bandwidth_cost(TABLE *table, ha_rows total_rows, double selectivity);

  /**
   * Get vectorization efficiency factor
   *
   * Returns a discount factor based on SIMD capabilities
   * @return: Efficiency factor (< 1.0 means speedup)
   */
  double get_vectorization_efficiency_factor();
};

/**
 * Helper class for predicate analysis
 */
class PredicateAnalyzer {
 public:
  PredicateAnalyzer(const TABLE *table, Imcs::RpdTable *rpd_table) : m_table(table), m_rpd_table(rpd_table) {}

  virtual ~PredicateAnalyzer() = default;
  /**
   * Analyze the predicate condition to estimate selectivity and whether
   * storage index can be used for pruning.
   *
   * @param condition The predicate condition to analyze.
   * @param can_use_si Output parameter indicating if storage index can be used.
   * @return Estimated selectivity of the predicate (between 0.0 and 1.0).
   */
  double analyze(const Item *condition, bool *can_use_si);

 private:
  double analyze_recursive(const Item *item, bool *can_prune);
  double analyze_function(const Item_func *func, bool *can_prune);
  double analyze_condition(const Item_cond *cond, bool *can_prune);
  double estimate_without_stats(const Item_func *func);
  double extract_numeric_value(const Item *item);

  const TABLE *m_table;
  Imcs::RpdTable *m_rpd_table;
};

class SelectivityEstimator : public MemoryObject {
 public:
  /**
   * Estimate selectivity of a predicate condition on a table, using column statistics if available.
   * This is used to adjust cost estimates based on expected output size.
   * @param table: TABLE being accessed
   * @param condition: Predicate condition (WHERE clause) to estimate selectivity for
   * @return: Estimated selectivity (0.0 - 1.0)
   */
  static double estimate_selectivity(const TABLE *table, const Item *condition);

  /**
   * Estimate selectivity of an access path, including filter, join, and aggregate selectivity, etc.
   * This is used to adjust cost estimates based on expected output size.
   * @param graph: Join hypergraph containing table and join information
   * @param path: AccessPath for which to estimate selectivity
   * @return: Estimated selectivity (0.0 - 1.0)
   */
  static double estimate_selectivity(const JoinHypergraph &graph, AccessPath *path);

  /**
   * Estimate and update the row count of `path` in place before costing a
   * candidate in Rapid's secondary engine hook.
   * @param thd: Thread context used for statistics lookups
   * @param graph: Join hypergraph containing table and join information
   * @param path: AccessPath whose row estimate is updated in place
   */
  static void estimate_path_rows(THD *thd, const JoinHypergraph &graph, AccessPath *path);

  /**
   * Estimate output rows for `path`, carrying composite unique-key corrections
   * through subsequent joins. Leaves stored AccessPath cardinalities unchanged.
   */
  static double estimate_output_rows(THD *thd, const AccessPath *path);

  /**
   * Estimate the probe count for a unique lookup after the hypergraph has chosen its plan.
   */
  static double estimate_unique_lookup_rows(THD *thd, const AccessPath *lookup, double input_rows, double current_rows);

  /**
   * Estimate the output rows for a hash join after the hypergraph has chosen its plan.
   */
  static double estimate_hash_join_rows(THD *thd, const AccessPath *path);

  /**
   * Refine the physical row estimate of an unindexed inner hash join using
   * IMCS distinct counts without changing the logical hypergraph cardinality.
   */
  static double UnindexedHashRows(THD *thd, const AccessPath *path, double rows);

  /**
   * Estimate selectivity of an equijoin condition between two columns, using column statistics if available.
   * This is used to adjust join cost estimates based on expected output size.
   * @param left_field: Left column in the equijoin condition
   * @param right_field: Right column in the equijoin condition
   * @return: Estimated selectivity (0.0 - 1.0)
   */
  static double estimate_join_selectivity(const Item_field *left_field, const Item_field *right_field);
  static double estimate_join_selectivity(const std::vector<Item *> &join_conditions);
  static constexpr double kDefaultJoinSelectivity{0.1};

 private:
  static double estimate_composite_join_rows(THD *thd, const RelationalExpression *expr, const AccessPath *outer,
                                             const AccessPath *inner, double current_rows);

  static double estimate_predicate_selectivity_internal(const TABLE *table, const Item *condition,
                                                        bool *can_use_storage_index);
  static double estimate_selectivity_fallback(const Item *condition);

  static double estimate_filter_selectivity(const JoinHypergraph &graph, AccessPath *path);

  static double estimate_aggregate_selectivity(const JoinHypergraph &graph, AccessPath *path);

  static double estimate_join_selectivity(const JoinHypergraph &graph, AccessPath *path);

  static double estimate_join_item_selectivity(const Item *condition);

  static std::vector<TABLE *> get_tables_from_tablemap(table_map tmap, const JoinHypergraph &graph);

  static uint64_t estimate_singlecolumnNDV(TABLE *table, Item *group_item, double input_rows);
  static uint64_t estimate_multicolumnNDV(const std::vector<uint64_t> &column_ndvs, double input_rows);

  static Imcs::ColumnStatistics *get_column_statistics(TABLE *table, uint32_t col_idx);

  static constexpr double kMinJoinSelectivity{0.001};
  static constexpr double kMaxJoinSelectivity{1.0};
  friend class RpdCostEstimator;
  friend bool ModifyNestedLoopJoinCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                                       Rapid_execution_context *rapid_ctx);
};

/**
 * Cost Model Server Singleton
 */
class CostModelServer : public Cost_model_server {
 public:
  CostModelServer() = default;

  /* get a costEstimator instance.
   * @param type: Engine type of cost estimator
   * @return: Cost estimator instance (cached singleton)
   */
  static CostEstimator *Instance(CostEstimator::EngineType type);

  static void Cleanup() {
    std::lock_guard<std::mutex> lock(instance_mutex_);
    for (auto &pair : instances_) {
      delete pair.second;
    }
    instances_.clear();
  }

 private:
  static constexpr double MIN_CPU_FACTOR{0.01};  // At least 1/10th of MySQL's cost
  static constexpr double MIN_MEM_FACTOR{0.05};  // At least 1/5th of MySQL's cost
  static constexpr double MIN_IO_FACTOR{0.05};   // At least 1/20th of MySQL's cost

  static std::unordered_map<CostEstimator::EngineType, CostEstimator *> instances_;
  static std::mutex instance_mutex_;
};

/**
 * Per-AccessPath-type cost model, one function per AccessPath::Type. Each replaces MySQL's
 * InnoDB-statistics-based cost for that node type with Rapid's IMCS-based cost.
 * @return false = accept path (path->cost()/num_output_rows() may have been modified),
 *         true = reject path (permanently removed from the candidate set)
 */
bool ModifyTableScanCost(const THD *thd, const JoinHypergraph &graph, const AccessPath *path,
                         const Rapid_execution_context *rapid_exec_ctx);
bool ModifyIndexScanCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                         Rapid_execution_context *rapid_exec_ctx);
bool ModifyFilterCost(THD *thd, const JoinHypergraph &graph, AccessPath *path, Rapid_execution_context *rapid_ctx);
bool ModifyHashJoinCost(THD *thd, const JoinHypergraph &graph, AccessPath *path, Rapid_execution_context *rapid_ctx);
bool ModifyNestedLoopJoinCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                              Rapid_execution_context *rapid_ctx);
bool ModifyAggregateCost(THD *thd, const JoinHypergraph &graph, AccessPath *path, Rapid_execution_context *rapid_ctx);
bool ModifySortCost(THD *thd, const JoinHypergraph &graph, AccessPath *path, Rapid_execution_context *rapid_ctx);
bool ModifyRemoveDuplicatesCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                                Rapid_execution_context *rapid_ctx);
bool ModifyLimitCost(THD *thd, const JoinHypergraph &graph, AccessPath *path, Rapid_execution_context *rapid_ctx);
bool ModifyMaterializeCost(THD *thd, const JoinHypergraph &graph, AccessPath *path, Rapid_execution_context *rapid_ctx);

struct LookupCosts {
  double lookup{0};
  double hash{0};
  double spill{0};
  double table_rows{0};
};

/**
 * Whether a nested loop's REF/EQ_REF inner is cheaper widened into a full scan
 * hash-joined against the outer than probed once per outer row, priced from the
 * current row estimates. The translator's call; the plan is charged the lookup loop.
 */
bool WideningLookupCost(THD *thd, const AccessPath *lookup, double outer_rows, bool build_outer = false,
                        AccessPath *outer = nullptr, LookupCosts *costs = nullptr);
}  // namespace Optimizer

// Process-wide Rapid cost-estimator singleton, configured by the handler.
Optimizer::CostEstimator *rapid_cost_estimator() noexcept;
void set_rapid_cost_estimator(Optimizer::CostEstimator *estimator) noexcept;

}  // namespace ShannonBase
#endif  //__SHANNONBASE_COST_H__
