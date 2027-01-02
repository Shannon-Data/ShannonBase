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
#include "storage/rapid_engine/cost/cost.h"

#include <unistd.h>
#include <limits>
#include <mutex>
#include <unordered_map>

#include "sql/item.h"          //Item
#include "sql/item_cmpfunc.h"  //Item_cmpfunc
#include "sql/item_func.h"     //Item_func
#include "sql/item_sum.h"
#include "sql/join_optimizer/access_path.h"           //AccessPath
#include "sql/join_optimizer/make_join_hypergraph.h"  //HyperGraph
#include "sql/join_optimizer/walk_access_paths.h"
#include "sql/opt_trace.h"
#include "sql/range_optimizer/range_optimizer.h"  //KEY_PART
#include "sql/sql_optimizer.h"                    //JOIN
#include "sql/table.h"                            //TABLE

#include "storage/rapid_engine/cost/planning_statistics.h"
#include "storage/rapid_engine/executor/executor.h"
#include "storage/rapid_engine/executor/iterators/aggregate_iterator.h"
#include "storage/rapid_engine/executor/iterators/hash_join_iterator.h"
#include "storage/rapid_engine/executor/iterators/record_iterator.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/col0stats.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/imcs/predicate.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/optimizer/optimizer.h"
#include "storage/rapid_engine/optimizer/rules/join_reorder.h"
#include "storage/rapid_engine/optimizer/utils.h"
#include "storage/rapid_engine/utils/SIMD.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Optimizer {
namespace {
constexpr double kInvalidCost = std::numeric_limits<double>::quiet_NaN();

struct PathCostParts {
  double total{0};
  double startup{0};
  double reusable{0};

  double streaming() const { return total - startup; }
  double rescan() const { return total - reusable; }
};

bool ValidCostParts(double startup, double streaming, double reusable) {
  return std::isfinite(startup) && std::isfinite(streaming) && std::isfinite(reusable) && startup >= 0 &&
         streaming >= 0 && reusable >= 0 && reusable <= startup && std::isfinite(startup + streaming);
}

std::optional<PathCostParts> PathCost(const AccessPath *path) {
  if (!path) return std::nullopt;

  const double total = path->cost();
  const double startup = path->init_cost();
  const double reusable = path->init_once_cost();
  if (!ValidCostParts(startup, total - startup, reusable)) return std::nullopt;

  return PathCostParts{total, startup, reusable};
}

void SetPathCost(AccessPath *path, double total, double startup, double reusable) {
  assert(ValidCostParts(startup, total - startup, reusable));
  path->set_cost(total);
  path->set_cost_before_filter(total);
  path->set_init_cost(startup);
  path->set_init_once_cost(reusable);
}

CostEstimator *RapidCostEstimator() {
  if (ShannonBase::rapid_cost_estimator()) return ShannonBase::rapid_cost_estimator();
  return CostModelServer::Instance(CostEstimator::EngineType::RAPID);
}

double FinishCost(double startup, double streaming, double reusable, double *startup_out, double *reusable_out) {
  if (!ValidCostParts(startup, streaming, reusable)) return kInvalidCost;
  if (startup_out != nullptr) *startup_out = startup;
  if (reusable_out != nullptr) *reusable_out = reusable;
  return startup + streaming;
}

// Multiplier applied to the calibrated CPU factor (1.0 = no vector gain).
// rapid_arch_inf.h decides which ISA kernels this build carries;
// SIMD::simd_support() reports the tier the running CPU can actually dispatch to,
// the same routing the executor's kernels use. Do not probe CPU features
// independently here: a build without AVX2 kernels cannot earn an AVX2 price.
double VectorizationFactor() {
  using ShannonBase::Utils::SIMD::SIMDType;
  switch (ShannonBase::Utils::SIMD::simd_support()) {
    case SIMDType::AVX2:
      return 0.4;  // 2.5x
    case SIMDType::AVX:
      return 0.5;  // 2x width over 128-bit
    case SIMDType::NEON:
      return 0.5;  // 2x (4 floats / 2 doubles per vector)
    case SIMDType::SSE4_2:
    case SIMDType::SSE4_1:
      return 0.6;  // 1.67x
    default:
      return 0.9;  // no dispatched SIMD kernel
  }
}
}  // namespace

/**
 * for fast estimation under without tree structure (only metadata) situations.
 */
double RpdCostEstimator::cost(Type type, const CostInputs &inputs, double *startup_out, double *reusable_out) {
  switch (type) {
    case Type::HASH_JOIN: {
      const double build_rows = static_cast<double>(inputs.first_card);
      const double probe_rows = static_cast<double>(inputs.second_card);

      // Retaining a row costs more than probing with one, so a plan that builds on
      // the larger input has to come out dearer -- that asymmetry is the whole
      // point of this entry point.
      const double build_cost = build_rows * m_memory_factor * HASH_BUILD_FACTOR;
      const double probe_cost = probe_rows * m_cpu_factor * HASH_PROBE_FACTOR;
      const double output_rows = std::min((build_rows * probe_rows) * SelectivityEstimator::kDefaultJoinSelectivity,
                                          std::max(build_rows, probe_rows));
      const double output_cost = output_rows * m_cpu_factor * RapidCostConstants::kHashJoinOutputPerRow;

      if (startup_out != nullptr) *startup_out = 0.0;

      if (reusable_out != nullptr) *reusable_out = 0.0;

      return build_cost + probe_cost + output_cost;
    }

    case Type::JOIN: {
      // Assume the smaller input is built and the larger input is probed.
      const double build_rows =
          std::min(static_cast<double>(inputs.first_card), static_cast<double>(inputs.second_card));
      const double probe_rows =
          std::max(static_cast<double>(inputs.first_card), static_cast<double>(inputs.second_card));

      const double build_cost = build_rows * m_memory_factor * HASH_BUILD_FACTOR;
      const double probe_cost = probe_rows * m_cpu_factor * HASH_PROBE_FACTOR;
      const double output_rows = std::min((build_rows * probe_rows) * SelectivityEstimator::kDefaultJoinSelectivity,
                                          std::max(build_rows, probe_rows));
      const double output_cost = output_rows * m_cpu_factor * RapidCostConstants::kHashJoinOutputPerRow;

      if (startup_out != nullptr) *startup_out = 0.0;

      if (reusable_out != nullptr) *reusable_out = 0.0;

      return build_cost + probe_cost + output_cost;
    }

    case Type::SCAN:
    case Type::TABLE_SCAN:
    case Type::INDEX_SCAN: {
      // Consider IO overhead from IMCU count and CPU overhead from row processing.
      const double rows = static_cast<double>(inputs.first_card);
      const double imcus = static_cast<double>(inputs.second_card);

      if (startup_out != nullptr) *startup_out = 0.0;

      if (reusable_out != nullptr) *reusable_out = 0.0;

      return (imcus * m_io_factor) + (rows * m_cpu_factor * RapidCostConstants::kMetadataScanPerRow);
    }

    case Type::FILTER: {
      if (!std::isfinite(inputs.rows) || inputs.rows < 0 || !std::isfinite(inputs.per_row_cost) ||
          inputs.per_row_cost < 0)
        return kInvalidCost;

      if (startup_out != nullptr) *startup_out = 0.0;

      if (reusable_out != nullptr) *reusable_out = 0.0;

      return inputs.rows * inputs.per_row_cost;
    }

    case Type::AGGREGATE: {
      if (!std::isfinite(inputs.rows) || inputs.rows < 0 || !std::isfinite(inputs.per_row_cost) ||
          inputs.per_row_cost < 0)
        return kInvalidCost;

      if (startup_out != nullptr) *startup_out = 0.0;

      if (reusable_out != nullptr) *reusable_out = 0.0;

      return inputs.rows * inputs.per_row_cost * 2.0;
    }

    case Type::SORT: {
      if (!ValidCostParts(inputs.operand_startup, inputs.operand_streaming, inputs.operand_reusable) ||
          !std::isfinite(inputs.rows) || !std::isfinite(inputs.retained_rows) || inputs.rows < 0 ||
          inputs.retained_rows < 0 || !std::isfinite(inputs.per_row_cost) || inputs.per_row_cost < 0)
        return kInvalidCost;

      double sort_cost{0};
      if (inputs.rows != 0 && inputs.retained_rows != 0) {
        sort_cost = inputs.rows * (1 + std::log2(std::max(1.0, std::min(inputs.rows, inputs.retained_rows)))) *
                    inputs.per_row_cost;
      }

      if (!std::isfinite(sort_cost)) return kInvalidCost;

      const double total = inputs.operand_startup + inputs.operand_streaming + sort_cost;
      return FinishCost(total, 0.0, inputs.operand_reusable, startup_out, reusable_out);
    }

    case Type::LIMIT: {
      if (!ValidCostParts(inputs.operand_startup, inputs.operand_streaming, inputs.operand_reusable) ||
          !std::isfinite(inputs.rows) || inputs.rows < 0 || !std::isfinite(inputs.limit) || inputs.limit < 0 ||
          !std::isfinite(inputs.offset) || inputs.offset < 0)
        return kInvalidCost;

      const double child_total = inputs.operand_startup + inputs.operand_streaming;
      const double start_fraction = inputs.rows > 0 ? std::min(inputs.rows, inputs.offset) / inputs.rows : 0;
      const double end_fraction = inputs.rows > 0 ? std::min(inputs.rows, inputs.limit) / inputs.rows : 0;
      double startup = inputs.operand_startup + start_fraction * inputs.operand_streaming;
      const double total = inputs.flag ? child_total : inputs.operand_startup + end_fraction * inputs.operand_streaming;
      startup = std::min(startup, total);

      return FinishCost(startup, total - startup, inputs.operand_reusable, startup_out, reusable_out);
    }

    case Type::MATERIALIZE: {
      if (!std::isfinite(inputs.input_cost) || !std::isfinite(inputs.write_cost) || !std::isfinite(inputs.scan_cost) ||
          inputs.input_cost < 0 || inputs.write_cost < 0 || inputs.scan_cost < 0)
        return kInvalidCost;

      const double build = inputs.input_cost + inputs.write_cost;
      if (!std::isfinite(build)) return kInvalidCost;

      return FinishCost(build, inputs.scan_cost, inputs.flag ? 0.0 : build, startup_out, reusable_out);
    }

    case Type::NESTED_LOOP_JOIN: {
      if (!ValidCostParts(inputs.operand_startup, inputs.operand_streaming, inputs.operand_reusable) ||
          !ValidCostParts(inputs.inner_startup, inputs.inner_streaming, inputs.inner_reusable) ||
          !std::isfinite(inputs.rows) || inputs.rows < 0)
        return kInvalidCost;

      const double outer_total = inputs.operand_startup + inputs.operand_streaming;
      if (inputs.rows == 0)
        return FinishCost(inputs.operand_startup, inputs.operand_streaming, inputs.operand_reusable, startup_out,
                          reusable_out);

      const double inner_total = inputs.inner_startup + inputs.inner_streaming;
      const double inner_rescan = inner_total - inputs.inner_reusable;
      const double total = outer_total + inner_total + std::max(0.0, inputs.rows - 1) * inner_rescan;
      const double startup = inputs.operand_startup + inputs.inner_startup;
      const double reusable = inputs.operand_reusable + inputs.inner_reusable;
      return FinishCost(startup, total - startup, reusable, startup_out, reusable_out);
    }

    default:
      return kInvalidCost;
  }
}

namespace {
/**
 * How many columns a scan actually decompresses.
 *
 * The whole point of a column store is that a query touching two columns of a
 * sixty-column table pays for two. Charging decompression for every column in
 * the table -- which this used to do -- erases that advantage from the cost
 * model precisely where it is largest, so a wide table looked as expensive to
 * scan in Rapid as it does in InnoDB. TABLE::read_set is the column set the
 * server has already narrowed for this query (the same set ProjectionPruning
 * hands to the scan iterator), so count that.
 *
 * Falls back to the full column count whenever the underlying TABLE cannot be
 * reached or the bitmap looks implausible -- overcharging is the safe side.
 */
size_t projected_column_count(const AccessPath *path, const Imcs::RpdTable *rpd_table) {
  const size_t all_columns = const_cast<Imcs::RpdTable *>(rpd_table)->meta().fields.size();

  const TABLE *table{nullptr};
  for (const AccessPath *p = path; p != nullptr && table == nullptr;) {
    switch (p->type) {
      case AccessPath::TABLE_SCAN:
        table = p->table_scan().table;
        break;
      case AccessPath::INDEX_SCAN:
        table = p->index_scan().table;
        break;
      case AccessPath::REF:
        table = p->ref().table;
        break;
      case AccessPath::EQ_REF:
        table = p->eq_ref().table;
        break;
      case AccessPath::INDEX_RANGE_SCAN:
        if (p->index_range_scan().used_key_part && p->index_range_scan().used_key_part[0].field)
          table = p->index_range_scan().used_key_part[0].field->table;
        break;
      case AccessPath::FILTER:
        p = p->filter().child;
        continue;
      case AccessPath::SORT:
        p = p->sort().child;
        continue;
      default:
        p = nullptr;
        continue;
    }
  }

  if (table == nullptr || table->read_set == nullptr) return all_columns;

  const size_t read_columns = bitmap_bits_set(table->read_set);
  if (read_columns == 0 || read_columns > all_columns) return all_columns;
  return read_columns;
}
}  // namespace

double RpdCostEstimator::cost(const THD *thd, const Imcs::RpdTable *rpd_table, const AccessPath *path) {
  auto *table = const_cast<Imcs::RpdTable *>(rpd_table);
  ha_rows total_rows = table->meta().total_rows.load(std::memory_order_relaxed);
  size_t total_imcus = table->meta().total_imcus.load(std::memory_order_relaxed);

  double imcu_skip_ratio{0.0};
  double row_selectivity{1.0};

  Item *filter_cond{nullptr};
  if (path->type == AccessPath::FILTER) {
    filter_cond = path->filter().condition;
  }

  if (filter_cond) {
    ShannonBase::Imcs::ImcuPruningAnalyzer analyzer(table);
    imcu_skip_ratio = analyzer.estimate_skip_ratio(filter_cond);
    row_selectivity = analyzer.estimate_row_selectivity(filter_cond);
  }

  size_t effective_imcus = static_cast<size_t>(total_imcus * (1.0 - imcu_skip_ratio));
  ha_rows effective_rows = static_cast<ha_rows>(total_rows * row_selectivity);

  double imcu_read_cost = effective_imcus * RapidCostConstants::kImcuReadCost;
  size_t projected_cols = projected_column_count(path, rpd_table);
  double decomp_cost = effective_rows * projected_cols * RapidCostConstants::kVectorDecompCostPerCell;

  double filter_cost = filter_cond ? effective_rows * RpdCostEstimator::VECTOR_CPU_FACTOR : 0.0;

  double null_check_cost = effective_rows * RapidCostConstants::kNullBitmapCheckCost;

  double total_cost = imcu_read_cost + decomp_cost + filter_cost + null_check_cost;

  return total_cost;
}

/**
 * Calculate the cost of executing a JOIN using the Rapid engine
 *
 * Walks join->positions[], which only the legacy (greedy) optimizer fills in,
 * so this looks unreachable from the hypergraph path -- and it is. It is not
 * dead code, though: RapidEstimateJoinCostHGO() calls it from the `else` arm
 * of the hypergraph check in SecondaryEngineOptimize (ha_shannon_rapid.cc),
 * i.e. this is how a join is costed whenever the hypergraph optimizer is off.
 * Under hypergraph, ModifyAccessPathCost has already priced the plan and the
 * root AccessPath's cost is used instead.
 *
 * @param join: MySQL JOIN structure containing join order and predicates
 * @return: Estimated total cost of executing the join
 */
double RpdCostEstimator::cost(const JOIN *join) {
  if (!join || join->tables == 0) return 0.0;

  double total_cost{0.0}, cumulative_cardinality{1.0};
  // Traverse the join order determined by MySQL optimizer
  for (uint i = 0; i < join->tables; ++i) {
    POSITION *pos = &join->positions[i];
    JOIN_TAB *tab = pos->table;
    TABLE *table = tab->table();
    if (!table || !table->file) continue;

    // Get table statistics
    ha_rows base_rows = table->file->stats.records;
    if (base_rows == 0) base_rows = RapidCostConstants::kDefaultRowsForMissingStats;

    // Get WHERE clause predicates pushed down to this table
    Item *table_condition = tab->condition();
    double selectivity{1.0};
    bool can_use_storage_index{false};
    if (table_condition) {
      selectivity =
          SelectivityEstimator::estimate_predicate_selectivity_internal(table, table_condition, &can_use_storage_index);
      selectivity = std::max(0.001, std::min(1.0, selectivity));
    }
    // pos->key is non-null exactly when the optimizer resolved this table by
    // [eq_]ref access. Such a table is never scanned and never built into a
    // hash table: it is probed once per row combination the prefix produces.
    // Pricing it as a full scan plus a hash build -- which is what this did for
    // every inner table regardless of access path -- makes the cost depend only
    // on which side is smaller, so the smaller table always wins the build side
    // and the larger one is made to drive the join. That is right for a hash
    // join and backwards for the nested loop the optimizer actually chose.
    if (i > 0 && pos->key != nullptr) {
      const double lookups = std::max(1.0, cumulative_cardinality);
      const double rows_per_lookup = std::max(1.0, pos->rows_fetched);
      total_cost += lookups * rows_per_lookup * m_cpu_factor * INDEX_LOOKUP_FACTOR;

      cumulative_cardinality = std::max(1.0, pos->prefix_rowcount);
      continue;
    }

    double scan_cost = calculate_scan_cost_detailed(table, base_rows, selectivity, can_use_storage_index, tab);
    double join_cost{0.0};
    if (i > 0) {
      // Determine join type and algorithm
      double probe_rows = cumulative_cardinality;   // Left side (probe)
      double build_rows = base_rows * selectivity;  // Right side (build)

      // Check if this is a hash join, nested loop, etc.
      // For Rapid engine, we prefer hash joins
      join_cost = calculate_hash_join_cost_detailed(probe_rows, build_rows, tab);
    }

    total_cost += scan_cost + join_cost;

    // Update cumulative cardinality for next iteration
    cumulative_cardinality = (i == 0) ? (base_rows * selectivity)
                                      : (std::max(1.0, cumulative_cardinality * base_rows * selectivity *
                                                           SelectivityEstimator::kDefaultJoinSelectivity));
  }

  if (join->sort_by_table != nullptr && join->const_tables < join->tables &&
      join->positions[join->const_tables].table != nullptr &&
      join->sort_by_table != join->positions[join->const_tables].table->table()) {
    const double sorted_rows = std::max(1.0, join->positions[join->tables - 1].prefix_rowcount);
    total_cost += sorted_rows * m_cpu_factor * SORT_FACTOR;
  }

  return total_cost;
}

/**
 * detailed scan cost calculation.
  consider:
    - IMCU-level I/O cost with storage index pruning
    - Column projection cost based on read_set
    - Filter evaluation cost (vectorized)
    - Dictionary decoding cost for string columns
 */
double RpdCostEstimator::calculate_scan_cost_detailed(TABLE *table, ha_rows total_rows, double filter_selectivity,
                                                      bool can_use_storage_index, JOIN_TAB *tab) {
  double cost{0.0};
  // Get Rapid table metadata, Fallback to basic calculation if Rapid metadata unavailable
  auto rpd_table = get_rapid_table(table);  // Helper function to get RpdTable
  if (!rpd_table) return calculate_vectorized_scan_cost(table, filter_selectivity, can_use_storage_index);

  const auto &metadata = rpd_table->meta();
  size_t num_imcus = metadata.total_imcus.load();
  double imcu_cost{0.0};
  if (can_use_storage_index) {
    // Storage index (min/max pruning) can skip IMCUs
    // Assume we can skip (1 - filter_selectivity) of IMCUs
    double imcus_to_scan = num_imcus * filter_selectivity;
    imcu_cost = imcus_to_scan * m_io_factor * RapidCostConstants::kPrunedImcuIoDiscount;
  } else {
    // Must scan all IMCUs
    imcu_cost = num_imcus * m_io_factor;
  }

  cost += imcu_cost;

  double column_cost{0.0};
  size_t columns_to_read{0}, total_column_bytes{0};
  for (uint col_idx = 0; col_idx < table->s->fields; ++col_idx) {
    if (bitmap_is_set(table->read_set, col_idx)) {
      columns_to_read++;
      size_t col_bytes = table->field[col_idx]->pack_length() * total_rows;
      double compression_ratio{RapidCostConstants::kColumnCompressionRatio};
      col_bytes = static_cast<size_t>(col_bytes * compression_ratio);
      total_column_bytes += col_bytes;
    }
  }

  // Column scan cost = bytes to read * I/O factor + decompression CPU cost
  column_cost = (total_column_bytes / (1024.0 * 1024.0)) * m_io_factor +  // MB to read
                (total_column_bytes / (1024.0 * 1024.0)) * m_cpu_factor * RapidCostConstants::kDecompressionPerMb;
  cost += column_cost;

  if (filter_selectivity < 1.0) {
    // CPU cost to evaluate predicates (vectorized)
    double filter_cost = total_rows * m_cpu_factor * VECTOR_CPU_FACTOR * columns_to_read;
    cost += filter_cost;
  }

  // Check if any string columns need dictionary decoding
  for (uint col_idx = 0; col_idx < table->s->fields; ++col_idx) {
    if (bitmap_is_set(table->read_set, col_idx)) {
      Field *field = table->field[col_idx];
      if (field->real_type() == MYSQL_TYPE_VARCHAR || field->real_type() == MYSQL_TYPE_STRING) {
        // Add dictionary lookup cost
        double decode_cost = total_rows * filter_selectivity * m_cpu_factor * RapidCostConstants::kDictDecodePerRow;
        cost += decode_cost;
      }
    }
  }
  return cost;
}

double RpdCostEstimator::calculate_vectorized_scan_cost(TABLE *table, double selectivity, bool pruned) {
  if (!table || !table->file) return 0.0;

  // Get table statistics
  ha_rows total_rows = table->file->stats.records;
  if (total_rows == 0) total_rows = RapidCostConstants::kDefaultRowsForMissingStats;

  selectivity = std::max(0.0001, std::min(1.0, selectivity));
  size_t num_imcus{0}, rows_per_imcu{SHANNON_ROWS_IN_CHUNK};
  auto rpd_table = get_rapid_table(table);
  if (rpd_table) {
    const auto &metadata = rpd_table->meta();
    num_imcus = metadata.total_imcus.load(std::memory_order_relaxed);
    rows_per_imcu = metadata.rows_per_imcu;
  }

  if (num_imcus == 0) {
    num_imcus = (total_rows + rows_per_imcu - 1) / rows_per_imcu;
    if (num_imcus == 0) num_imcus = 1;
  }

  double total_cost{0.0};
  total_cost += calculate_imcu_io_cost(num_imcus, selectivity, pruned);
  total_cost += calculate_column_scan_cost(table, rpd_table, total_rows, selectivity, pruned);
  total_cost += calculate_decompression_cost(table, rpd_table, total_rows, selectivity, pruned);
  total_cost += calculate_dictionary_decoding_cost(table, rpd_table, total_rows, selectivity);
  total_cost += calculate_null_bitmap_cost(table, total_rows, selectivity);

  if (selectivity < 1.0) total_cost += calculate_filter_evaluation_cost(table, total_rows, selectivity);

  total_cost += calculate_memory_bandwidth_cost(table, total_rows, selectivity);
  return total_cost;
}

/**
 * Calculate IMCU-level I/O cost
 *
 * Cost to read IMCU metadata and determine which IMCUs to scan
 */
double RpdCostEstimator::calculate_imcu_io_cost(size_t num_imcus, double selectivity, bool pruned) {
  double cost{0.0};
  if (pruned) {
    // With storage index pruning (min/max filtering):
    // - Read all IMCU metadata (cheap): num_imcus * small_overhead
    // - Only scan IMCUs that might contain matching rows

    double metadata_read_cost = num_imcus * m_io_factor * RapidCostConstants::kImcuMetadataPerImcu;

    // Assume storage index can skip (1 - selectivity) of IMCUs
    // Add some overhead for false positives (10%)
    double imcus_to_scan = num_imcus * selectivity * RapidCostConstants::kStorageIndexFalsePositiveFactor;
    double imcu_scan_cost = imcus_to_scan * m_io_factor * RapidCostConstants::kPrunedImcuScanPerImcu;
    cost = metadata_read_cost + imcu_scan_cost;
  } else {
    // Without pruning: must scan all IMCUs; each IMCU read has I/O overhead.
    cost = num_imcus * m_io_factor * RapidCostConstants::kFullImcuScanPerImcu;
  }
  return cost;
}

/**
 * Calculate column scanning cost
 *
 * Cost to read the actual column data from selected columns
 */
double RpdCostEstimator::calculate_column_scan_cost(TABLE *table, Imcs::RpdTable *rpd_table, ha_rows total_rows,
                                                    double selectivity, bool pruned) {
  double cost{0.0};
  // Count columns to read and estimate data volume
  size_t num_columns_to_read{0}, total_uncompressed_bytes{0};
  for (uint col_idx = 0; col_idx < table->s->fields; ++col_idx) {
    if (!bitmap_is_set(table->read_set, col_idx)) continue;  // Column not needed

    num_columns_to_read++;
    Field *field = table->field[col_idx];
    // Get column metadata if available
    double avg_row_size = field->pack_length();
    if (rpd_table && col_idx < rpd_table->meta().fields.size()) {
      const auto &field_meta = rpd_table->meta().fields[col_idx];
      if (field_meta.statistics) {  // Use actual statistics if available
        // For variable-length fields, use average length
        if (field->type() == MYSQL_TYPE_VARCHAR || field->type() == MYSQL_TYPE_STRING ||
            field->type() == MYSQL_TYPE_BLOB) {
          auto string_stats = field_meta.statistics->get_string_stats();
          if (string_stats) avg_row_size = string_stats->avg_length;
        }
      }
    }

    // Calculate uncompressed data volume for this column
    size_t column_bytes = static_cast<size_t>(avg_row_size * total_rows);
    total_uncompressed_bytes += column_bytes;
  }

  // Apply compression ratio
  // Typical columnar compression: 20-40% of original size
  double compression_ratio{0.3};  // Assume 30% after compression
  size_t compressed_bytes = static_cast<size_t>(total_uncompressed_bytes * compression_ratio);
  double compressed_mb = compressed_bytes / (1024.0 * 1024.0);

  // I/O cost: reading compressed column data
  // With storage index pruning, we read fewer rows
  double effective_mb = compressed_mb;
  if (pruned) effective_mb *= selectivity;

  cost = effective_mb * m_io_factor;
  // Add cost for seeking between columns (if not sequential)
  // Columnar layout may require multiple seeks
  if (num_columns_to_read > 1) {
    double seek_cost = num_columns_to_read * m_io_factor * RapidCostConstants::kColumnSeekPerColumn;
    cost += seek_cost;
  }
  return cost;
}

/**
 * Calculate decompression cost
 *
 * CPU cost to decompress columnar data
 */
double RpdCostEstimator::calculate_decompression_cost(TABLE *table, Imcs::RpdTable *rpd_table, ha_rows total_rows,
                                                      double selectivity, bool pruned) {
  double cost{0.0};
  for (uint col_idx = 0; col_idx < table->s->fields; ++col_idx) {
    if (!bitmap_is_set(table->read_set, col_idx)) continue;

    // Determine compression algorithm if metadata available
    Compress::COMPRESS_LEVEL comp_level{Compress::COMPRESS_LEVEL::DEFAULT};
    if (rpd_table && col_idx < rpd_table->meta().fields.size()) {
      comp_level = rpd_table->meta().fields[col_idx].compression_level;
    }

    // Calculate decompression CPU cost based on compression level
    double decompress_cpu_factor{0.01};  // Default
    switch (comp_level) {
      case Compress::COMPRESS_LEVEL::NONE:
        decompress_cpu_factor = 0.0;  // No decompression needed
        break;
      case Compress::COMPRESS_LEVEL::LZ4:
        decompress_cpu_factor = 0.005;  // LZ4-like: very fast
        break;
      case Compress::COMPRESS_LEVEL::DEFAULT:
        decompress_cpu_factor = 0.01;  // Balanced
        break;
      case Compress::COMPRESS_LEVEL::ZSTD:
        decompress_cpu_factor = 0.02;  // ZSTD/Snappy: more CPU
        break;
      default:
        decompress_cpu_factor = 0.01;
        break;
    }
    // Rows to decompress
    double rows_to_decompress = total_rows;
    if (pruned) {
      rows_to_decompress *= selectivity;
    }
    // Decompression cost = rows * CPU factor
    cost += rows_to_decompress * m_cpu_factor * decompress_cpu_factor;
  }
  return cost;
}

/**
 * Calculate dictionary decoding cost
 *
 * Cost to decode dictionary-encoded string columns
 */
double RpdCostEstimator::calculate_dictionary_decoding_cost(TABLE *table, Imcs::RpdTable *rpd_table, ha_rows total_rows,
                                                            double selectivity) {
  double cost{0.0};
  for (uint col_idx = 0; col_idx < table->s->fields; ++col_idx) {
    if (!bitmap_is_set(table->read_set, col_idx)) continue;

    Field *field = table->field[col_idx];
    // Check if column is dictionary-encoded
    bool is_dictionary_encoded{false};
    if (rpd_table && col_idx < rpd_table->meta().fields.size()) {
      const auto &field_meta = rpd_table->meta().fields[col_idx];
      // Dictionary encoding is typically used for strings (except ENUM, Set, etc.)
      if (field_meta.dictionary && field->real_type() != MYSQL_TYPE_ENUM && field->real_type() != MYSQL_TYPE_SET) {
        is_dictionary_encoded = true;
      }
    } else {
      // Heuristic: assume VARCHAR/STRING columns are dictionary-encoded
      if (field->real_type() == MYSQL_TYPE_VARCHAR || field->real_type() == MYSQL_TYPE_STRING) {
        is_dictionary_encoded = true;
      }
    }
    if (!is_dictionary_encoded) continue;

    // Dictionary decoding cost:
    // 1. Read dictionary ID (4 bytes)
    // 2. Lookup in dictionary (hash table or array)
    // 3. Copy string to output buffer

    double rows_to_decode = total_rows * selectivity;
    // Dictionary lookup is typically O(1) but has overhead
    // Cost depends on average string length
    double avg_string_length{20.0};  // Default estimate
    if (rpd_table && col_idx < rpd_table->meta().fields.size()) {
      const auto &field_meta = rpd_table->meta().fields[col_idx];
      if (field_meta.statistics) {
        auto string_stats = field_meta.statistics->get_string_stats();
        if (string_stats) {
          avg_string_length = string_stats->avg_length;
        }
      }
    }

    // Decoding cost = (lookup + memcpy) * rows
    double lookup_cost_per_row = m_cpu_factor * RapidCostConstants::kHashLookupPerRow;
    double memcpy_cost_per_row = m_cpu_factor * RapidCostConstants::kStringCopyPerByte * avg_string_length;
    cost += rows_to_decode * (lookup_cost_per_row + memcpy_cost_per_row);
  }
  return cost;
}

/**
 * Calculate NULL bitmap scanning cost
 *
 * Cost to check NULL bitmaps for each column
 */
double RpdCostEstimator::calculate_null_bitmap_cost(TABLE *table, ha_rows total_rows, double selectivity) {
  double cost{0.0};
  size_t nullable_columns{0};
  for (uint col_idx = 0; col_idx < table->s->fields; ++col_idx) {
    if (!bitmap_is_set(table->read_set, col_idx)) continue;

    Field *field = table->field[col_idx];
    if (field->is_nullable()) {
      nullable_columns++;
    }
  }

  if (nullable_columns == 0) {
    return 0.0;
  }

  // NULL bitmap checking is very fast (bitwise operations)
  // Cost = rows * columns * bit_check_cost
  double rows_to_check = total_rows * selectivity;
  // Vectorized NULL checking is extremely efficient
  cost = rows_to_check * nullable_columns * m_cpu_factor * RapidCostConstants::kNullCheckPerCell;
  return cost;
}

/**
 * Calculate filter evaluation cost
 *
 * Cost to evaluate predicates in vectorized fashion
 */
double RpdCostEstimator::calculate_filter_evaluation_cost(TABLE *table, ha_rows total_rows, double selectivity) {
  // Filter evaluation cost depends on:
  // 1. Number of columns involved in predicates
  // 2. Complexity of predicates
  // 3. Vectorization efficiency

  // Count columns in read_set as proxy for predicate complexity
  size_t columns_in_predicates{0};
  for (uint col_idx = 0; col_idx < table->s->fields; ++col_idx) {
    if (bitmap_is_set(table->read_set, col_idx)) {
      columns_in_predicates++;
    }
  }

  // Vectorized predicate evaluation is very efficient
  // Process in batches (e.g., 1024 rows at a time)
  double cost = total_rows * columns_in_predicates * m_cpu_factor * VECTOR_CPU_FACTOR;
  return cost;
}

/**
 * Calculate memory bandwidth cost
 *
 * Cost for memory access patterns in columnar scans
 */
double RpdCostEstimator::calculate_memory_bandwidth_cost(TABLE *table, ha_rows total_rows, double selectivity) {
  // Columnar access has good cache locality
  // Memory bandwidth cost is lower than row-based access

  size_t total_bytes_accessed{0};
  for (uint col_idx = 0; col_idx < table->s->fields; ++col_idx) {
    if (!bitmap_is_set(table->read_set, col_idx)) continue;

    Field *field = table->field[col_idx];
    size_t bytes_per_row = field->pack_length();
    total_bytes_accessed += bytes_per_row * total_rows;
  }

  // Apply selectivity
  total_bytes_accessed = static_cast<size_t>(total_bytes_accessed * selectivity);
  // Memory bandwidth cost depends on access patterns
  // Columnar: sequential access = good cache performance
  double mb_accessed = total_bytes_accessed / (1024.0 * 1024.0);
  // Lower memory factor for sequential columnar access
  double memory_cost = mb_accessed * m_memory_factor * RapidCostConstants::kMemoryAccessPerMb;
  return memory_cost;
}

/**
 * Get vectorization efficiency factor
 *
 * Returns a discount factor based on SIMD capabilities
 */
double RpdCostEstimator::get_vectorization_efficiency_factor() { return VectorizationFactor(); }

/**
 * Detailed hash join cost calculation
 */
double RpdCostEstimator::calculate_hash_join_cost_detailed(double probe_rows, double build_rows, JOIN_TAB *tab) {
  // A. Hash table build cost
  // Cost to build hash table from smaller relation
  // Includes: hashing + memory allocation + insertion
  double build_cost = build_rows * m_memory_factor * HASH_BUILD_FACTOR;

  // Hash table memory overhead
  double hash_table_memory = build_rows * 16;  // ~16 bytes per entry
  double memory_overhead_cost =
      (hash_table_memory / (1024.0 * 1024.0)) * m_memory_factor * RapidCostConstants::kHashTableOverheadPerMb;

  build_cost += memory_overhead_cost;

  // B. Hash probe cost
  // Cost to probe hash table with larger relation
  // Includes: hashing + lookups + output materialization
  double probe_cost = probe_rows * m_cpu_factor * HASH_PROBE_FACTOR;

  // C. Output materialization cost
  double output_rows = probe_rows * build_rows * SelectivityEstimator::kDefaultJoinSelectivity;
  double output_cost = output_rows * m_cpu_factor * RapidCostConstants::kHashJoinOutputPerRow;

  // D. Join condition evaluation cost
  // If there are non-equijoin conditions, add evaluation cost
  Item *join_cond = tab->join_cond();
  if (join_cond) {
    // Additional CPU cost for complex join predicates
    double join_pred_cost = output_rows * m_cpu_factor * RapidCostConstants::kJoinPredicatePerRow;
    probe_cost += join_pred_cost;
  }
  return build_cost + probe_cost + output_cost;
}

/**
 * Helper function to get RpdTable from TABLE
 */
Imcs::RpdTable *RpdCostEstimator::get_rapid_table(TABLE *table) {
  if (!table || !table->file) return nullptr;

  auto share = ShannonBase::loaded_tables()->get(table->s->db.str, table->s->table_name.str);
  if (!share) return nullptr;

  return ShannonBase::Imcs::Imcs::instance()->get_rpd_table(share->m_tableid);
}

/**
 * calc the cost of `query_plan`, the total query tree.
 */
double RpdCostEstimator::cost(const Plan &plan) {
  if (!plan) return 0.0;

  double total_cost{0.0};
  for (const auto &child : plan->children) {
    total_cost += cost(child);
  }

  double node_self_cost{0.0};
  switch (plan->type()) {
    case PlanNode::Type::SCAN: {
      auto *scan = static_cast<const ScanTable *>(plan.get());
      size_t num_imcus = scan->rpd_table ? scan->rpd_table->meta().total_imcus.load() : 0;
      // Base cost = (IMCU count * IO factor) + (estimated rows * CPU factor)
      node_self_cost =
          (num_imcus * m_io_factor) + (scan->estimated_rows * m_cpu_factor * RapidCostConstants::kPlanScanPerRow);

      // If Storage Index pruning is enabled (set in prune.cpp)
      // Assume only a small portion of IMCUs need to be scanned
      if (scan->use_storage_index) {
        node_self_cost *= RapidCostConstants::kPlanStorageIndexDiscount;
      }

      if (scan->limit || scan->order) {
        // more a bit of  CPU cost and heap management cost
        node_self_cost += scan->estimated_rows * m_cpu_factor * RapidCostConstants::kPlanSortPrepPerRow;
      }
    } break;
    case PlanNode::Type::HASH_JOIN: {
      // Costs of left and right subtrees are already included in total_cost
      // Calculate the matching cost of Hash Join itself here
      double probe_rows = plan->children[0]->estimated_rows;
      double build_rows = plan->children[1]->estimated_rows;

      // Hash build cost (usually on the right) + hash probe cost (left)
      double build_cost = build_rows * m_memory_factor * RapidCostConstants::kPlanHashBuildPerRow;
      double probe_cost = probe_rows * m_cpu_factor * RapidCostConstants::kPlanHashProbePerRow;
      node_self_cost = build_cost + probe_cost;
    } break;
    case PlanNode::Type::FILTER: {
      // CPU consumption of vectorized Filter is very low
      node_self_cost = plan->children[0]->estimated_rows * m_cpu_factor * RapidCostConstants::kPlanFilterPerRow;
    } break;
    case PlanNode::Type::LOCAL_AGGREGATE:
    case PlanNode::Type::GLOBAL_AGGREGATE: {
      // Aggregation overhead: depends on input row count
      node_self_cost = plan->children[0]->estimated_rows * m_cpu_factor * RapidCostConstants::kPlanAggregatePerRow;
    } break;
    case PlanNode::Type::TOP_N: {
      if (plan->children.empty() || !plan->children[0]) {
        node_self_cost = 0.0;
        break;
      }

      auto *top_n = static_cast<const TopN *>(plan.get());
      double input_rows = plan->children[0]->estimated_rows;
      double limit_rows = static_cast<double>(top_n->limit);
      if (input_rows <= 0) {
        node_self_cost = 0.0;
        break;
      }

      if (limit_rows > 0 && limit_rows < input_rows) {
        // case A: heap sort (Top-K) - O(N log K)
        node_self_cost =
            input_rows * std::log2(limit_rows + 1) * m_cpu_factor * RapidCostConstants::kPlanHeapSortPerRow;
      } else {
        // case B: full sort - O(N log N)
        node_self_cost =
            input_rows * std::log2(input_rows + 1) * m_cpu_factor * RapidCostConstants::kPlanFullSortPerRow;
      }
    } break;
    case PlanNode::Type::LIMIT: {
      // Mainly sorting or truncation of result sets
      node_self_cost = m_cpu_factor * RapidCostConstants::kPlanLimitCost;
    } break;
    case PlanNode::Type::MYSQL_NATIVE: {
      auto *mysql = static_cast<const MySQLNative *>(plan.get());
      // fallback to MySQL, then using MySQL original cost. That cost is expressed in MySQL's
      // own units (calibrated around ROW_EVALUATE_COST); convert it into Rapid units with the
      // same ratio used to derive m_cpu_factor from ROW_EVALUATE_COST, so hybrid plans don't sum
      // InnoDB-scale and Rapid-scale numbers directly.
      double native_to_rapid_ratio = m_cpu_factor / MySQLCostConstants::ROW_EVALUATE_COST;
      node_self_cost = mysql->original_path->cost() * native_to_rapid_ratio;
    } break;
    default:
      node_self_cost = m_cpu_factor;
      break;
  }
  return total_cost + node_self_cost;
}

double PredicateAnalyzer::analyze(const Item *condition, bool *can_use_si) {
  if (!condition) return 1.0;

  bool can_prune{false};
  double selectivity = analyze_recursive(condition, &can_prune);
  if (can_use_si) {
    *can_use_si = can_prune;
  }

  return selectivity;
}

double PredicateAnalyzer::analyze_recursive(const Item *item, bool *can_prune) {
  if (!item) return 1.0;
  switch (item->type()) {
    case Item::FUNC_ITEM:
      return analyze_function(static_cast<const Item_func *>(item), can_prune);
    case Item::COND_ITEM:
      return analyze_condition(static_cast<const Item_cond *>(item), can_prune);
    default:
      return RapidCostConstants::kUnknownPredicateSelectivity;
  }
}

double PredicateAnalyzer::analyze_function(const Item_func *func, bool *can_prune) {
  Item_func *mutable_func = const_cast<Item_func *>(func);

  // LIKE needs no column statistics and does not fit the field/constant shape
  // below (an ESCAPE clause gives it a third argument), so answer it here
  // rather than letting it fall through to the default guess.
  if (func->functype() == Item_func::LIKE_FUNC) {
    *can_prune = false;
    const Field *field{nullptr};
    std::string prefix;
    if (THD *thd = current_thd;
        thd != nullptr && PlanningStatistics::ExtractLikePrefix(mutable_func, &field, &prefix)) {
      double selectivity{0.0};
      if (PlanningStatistics::LikeSelectivity(thd, field, prefix, &selectivity) && selectivity > 0.0 &&
          selectivity <= 1.0)
        return selectivity;
    }
    return Utils::like_pattern_selectivity(func);
  }

  // Check if this is a simple predicate on a single column. BETWEEN carries
  // three arguments (col, lo, hi); every other comparison handled here is
  // binary, and a single argument_count() test would send BETWEEN to the
  // default guess and leave its case below unreachable.
  const bool is_between = (func->functype() == Item_func::BETWEEN);
  auto comparison = func->functype();
  Item_field *field_item{nullptr};
  Item *value_item{nullptr};

  if (is_between) {
    if (func->argument_count() != 3) return RapidCostConstants::kUnknownPredicateSelectivity;

    Item *col = mutable_func->arguments()[0];
    if (col->type() != Item::FIELD_ITEM || !mutable_func->arguments()[1]->const_item() ||
        !mutable_func->arguments()[2]->const_item())
      return RapidCostConstants::kUnknownPredicateSelectivity;

    field_item = static_cast<Item_field *>(col);
  } else {
    if (func->argument_count() != 2) return RapidCostConstants::kUnknownPredicateSelectivity;

    Item *left = mutable_func->arguments()[0];
    Item *right = mutable_func->arguments()[1];
    // Check if one side is a field and the other is a constant
    if (left->type() == Item::FIELD_ITEM && right->const_item()) {
      field_item = static_cast<Item_field *>(left);
      value_item = right;
    } else if (right->type() == Item::FIELD_ITEM && left->const_item()) {
      field_item = static_cast<Item_field *>(right);
      value_item = left;
      if (func->have_rev_func()) comparison = down_cast<const Item_bool_func2 *>(func)->rev_functype();
    }
  }

  if (!field_item || !field_item->field || field_item->field->table != m_table)
    return RapidCostConstants::kUnknownPredicateSelectivity;

  // Get field index
  uint field_idx = field_item->field->field_index();
  // Get column statistics
  const auto &metadata = m_rpd_table->meta();
  if (field_idx >= metadata.fields.size()) return RapidCostConstants::kUnknownPredicateSelectivity;

  auto &field_meta = metadata.fields[field_idx];
  auto stats = field_meta.statistics.get();
  if (!stats) {
    // No statistics available
    *can_prune = false;
    return estimate_without_stats(func);
  }

  // Non-numeric constants cannot be passed to numeric histograms as zero.
  // Equality can still use the uniform NDV estimate without decoding a bound.
  bool numeric_bounds = !value_item || value_item->result_type() == INT_RESULT ||
                        value_item->result_type() == REAL_RESULT || value_item->result_type() == DECIMAL_RESULT;
  if (is_between) {
    for (uint i = 1; i < 3; ++i) {
      const auto type = mutable_func->arguments()[i]->result_type();
      numeric_bounds &= type == INT_RESULT || type == REAL_RESULT || type == DECIMAL_RESULT;
    }
  }

  if (!numeric_bounds) {
    const auto ndv = stats->get_basic_stats().distinct_count.load(std::memory_order_acquire);
    if (comparison == Item_func::EQ_FUNC && ndv > 0)
      return (1.0 - stats->get_basic_stats().null_fraction.load(std::memory_order_acquire)) / ndv;

    return estimate_without_stats(func);
  }

  // Extract value (BETWEEN reads its two bounds in the case below)
  double value = value_item ? extract_numeric_value(value_item) : 0.0;
  const double col_min = stats->get_basic_stats().min_value.load(std::memory_order_acquire);
  const double col_max = stats->get_basic_stats().max_value.load(std::memory_order_acquire);

  // Estimate selectivity based on operator and statistics
  double selectivity{RapidCostConstants::kUnknownPredicateSelectivity};
  switch (comparison) {
    case Item_func::EQ_FUNC:
      selectivity = stats->estimate_equality_selectivity(value);
      *can_prune = true;
      break;
    case Item_func::LT_FUNC: {
      // Exclude the boundary: nudge upper bound one ULP below value.
      const double upper_excl = std::nextafter(value, -std::numeric_limits<double>::infinity());
      selectivity = stats->estimate_range_selectivity(col_min, upper_excl);
      *can_prune = true;
    } break;

    case Item_func::LE_FUNC:
      // Inclusive upper bound: pass value as-is.
      selectivity = stats->estimate_range_selectivity(col_min, value);
      *can_prune = true;
      break;

    // col > value  → open lower bound  (value, col_max]
    // col >= value → closed lower bound [value, col_max]
    case Item_func::GT_FUNC: {
      const double lower_excl = std::nextafter(value, std::numeric_limits<double>::infinity());
      selectivity = stats->estimate_range_selectivity(lower_excl, col_max);
      *can_prune = true;
    } break;

    case Item_func::GE_FUNC:
      selectivity = stats->estimate_range_selectivity(value, col_max);
      *can_prune = true;
      break;
    case Item_func::BETWEEN: {
      // BETWEEN is always inclusive on both ends: col BETWEEN lo AND hi
      const double lower = extract_numeric_value(mutable_func->arguments()[1]);
      const double upper = extract_numeric_value(mutable_func->arguments()[2]);
      selectivity = stats->estimate_range_selectivity(lower, upper);
      if (static_cast<const Item_func_between *>(func)->negated) {
        // NOT BETWEEN keeps the rows outside the range, and its two open ends
        // leave nothing for a min/max zone map to skip.
        selectivity = 1.0 - selectivity;
        *can_prune = false;
      } else {
        *can_prune = true;
      }
    } break;
    default:
      *can_prune = false;
      selectivity = RapidCostConstants::kUnknownPredicateSelectivity;
  }
  return selectivity;
}

double PredicateAnalyzer::analyze_condition(const Item_cond *cond, bool *can_prune) {
  Item_cond *mutable_cond = const_cast<Item_cond *>(cond);
  List_iterator<Item> li(*mutable_cond->argument_list());
  if (cond->functype() == Item_func::COND_AND_FUNC) {
    // AND: multiply selectivities
    double sel{1.0};
    bool any_can_prune{false};  // AND: can be purned, just has anyone item can be purned.
    Item *arg;
    while ((arg = li++)) {
      bool child_can_prune{false};
      sel *= analyze_recursive(arg, &child_can_prune);
      any_can_prune |= child_can_prune;
    }

    *can_prune = any_can_prune;
    return sel;
  } else if (cond->functype() == Item_func::COND_OR_FUNC) {
    // OR: 1 - product of (1 - selectivity)
    double prob_none{1.0};
    Item *arg;
    while ((arg = li++)) {
      bool child_can_prune{false};
      double child_sel = analyze_recursive(arg, &child_can_prune);
      prob_none *= (1.0 - child_sel);
    }

    *can_prune = false;  // OR predicates typically can't use storage index
    return 1.0 - prob_none;
  }
  return RapidCostConstants::kUnknownPredicateSelectivity;
}

double PredicateAnalyzer::estimate_without_stats(const Item_func *func) {
  switch (func->functype()) {
    case Item_func::EQ_FUNC:
      return 0.1;
    case Item_func::LT_FUNC:
    case Item_func::LE_FUNC:
    case Item_func::GT_FUNC:
    case Item_func::GE_FUNC:
      return 0.33;
    case Item_func::BETWEEN:
      return 0.25;
    case Item_func::LIKE_FUNC:
      return Utils::like_pattern_selectivity(func);
    default:
      return RapidCostConstants::kUnknownPredicateSelectivity;
  }
}

double PredicateAnalyzer::extract_numeric_value(const Item *item) {
  if (!item || !item->const_item()) return 0.0;
  switch (item->result_type()) {
    case INT_RESULT:
      return static_cast<double>(const_cast<Item *>(item)->val_int());
    case REAL_RESULT:
      return const_cast<Item *>(item)->val_real();
    case DECIMAL_RESULT:
      return const_cast<Item *>(item)->val_real();
    default:
      return 0.0;
  }
}

double SelectivityEstimator::estimate_selectivity(const TABLE *table, const Item *condition) {
  bool dummy{false};
  return SelectivityEstimator::estimate_predicate_selectivity_internal(table, condition, &dummy);
}

double SelectivityEstimator::estimate_selectivity(const JoinHypergraph &graph, AccessPath *path) {
  if (!path) return 1.0;

  switch (path->type) {
    case AccessPath::FILTER:
      return estimate_filter_selectivity(graph, path);
    case AccessPath::AGGREGATE:
      return estimate_aggregate_selectivity(graph, path);
    case AccessPath::HASH_JOIN:
    case AccessPath::NESTED_LOOP_JOIN:
      return estimate_join_selectivity(graph, path);
    default:
      return 1.0;
  }

  return 1.0;
}

double SelectivityEstimator::estimate_join_selectivity(const Item_field *left_field, const Item_field *right_field) {
  if (!left_field || !left_field->field || !left_field->field->table || !right_field || !right_field->field ||
      !right_field->field->table)
    return SelectivityEstimator::kDefaultJoinSelectivity;

  Imcs::RpdTable *left_rpd = Utils::rpd_lookup_func()(left_field->field->table);
  Imcs::RpdTable *right_rpd = Utils::rpd_lookup_func()(right_field->field->table);

  if (!left_rpd || !right_rpd) return SelectivityEstimator::kDefaultJoinSelectivity;

  //  using NDV
  uint32_t left_col_idx = left_field->field->field_index();
  uint32_t right_col_idx = right_field->field->field_index();

  size_t left_ndv{0};
  size_t right_ndv{0};
  if (auto *left_stats = left_rpd->get_column_stats(left_col_idx))
    left_ndv = static_cast<size_t>(left_stats->planning_snapshot(*left_rpd).ndv);

  if (auto *right_stats = right_rpd->get_column_stats(right_col_idx))
    right_ndv = static_cast<size_t>(right_stats->planning_snapshot(*right_rpd).ndv);

  if (left_ndv == 0 || right_ndv == 0) return SelectivityEstimator::kDefaultJoinSelectivity;

  // calc: 1 / max(NDV_L, NDV_R)
  double sel = 1.0 / static_cast<double>(std::max(left_ndv, right_ndv));
  return std::max(SelectivityEstimator::kMinJoinSelectivity, std::min(SelectivityEstimator::kMaxJoinSelectivity, sel));
}

double SelectivityEstimator::estimate_join_selectivity(const std::vector<Item *> &join_conditions) {
  if (join_conditions.empty()) return SelectivityEstimator::kDefaultJoinSelectivity;

  double combined{1.0};
  int eq_count{0};

  for (const Item *cond : join_conditions) {
    if (!cond) continue;

    double sel = estimate_join_item_selectivity(cond);
    if (sel < SelectivityEstimator::kDefaultJoinSelectivity + 1e-9 &&
        sel > SelectivityEstimator::kDefaultJoinSelectivity - 1e-9) {
      if (!cond || cond->type() != Item::FUNC_ITEM) continue;

      const auto *f = static_cast<const Item_func *>(cond);
      if (f->functype() != Item_func::EQ_FUNC) continue;
      if (f->argument_count() != 2) continue;
    }

    combined *= sel;
    ++eq_count;
  }
  if (eq_count == 0) return SelectivityEstimator::kDefaultJoinSelectivity;

  return std::max(SelectivityEstimator::kMinJoinSelectivity,
                  std::min(SelectivityEstimator::kMaxJoinSelectivity, combined));
}

double SelectivityEstimator::estimate_join_item_selectivity(const Item *condition) {
  if (!condition || condition->type() != Item::FUNC_ITEM) return SelectivityEstimator::kDefaultJoinSelectivity;

  const auto *func = static_cast<const Item_func *>(condition);

  // only deal with `EQ_FUNC ( t1.a = t2.b )`
  if (func->functype() != Item_func::EQ_FUNC || func->argument_count() != 2)
    return SelectivityEstimator::kDefaultJoinSelectivity;

  const Item *lhs = func->arguments()[0];
  const Item *rhs = func->arguments()[1];

  if (lhs->type() != Item::FIELD_ITEM || rhs->type() != Item::FIELD_ITEM)
    return SelectivityEstimator::kDefaultJoinSelectivity;

  return SelectivityEstimator::estimate_join_selectivity(static_cast<const Item_field *>(lhs),
                                                         static_cast<const Item_field *>(rhs));
}

double SelectivityEstimator::estimate_filter_selectivity(const JoinHypergraph &graph, AccessPath *path) {
  if (path->type != AccessPath::FILTER) return 1.0;

  auto &f = path->filter();
  if (!f.condition) return 1.0;

  table_map covered_tables = Utils::get_tablescovered(f.child);
  std::vector<TABLE *> tables = get_tables_from_tablemap(covered_tables, graph);
  if (tables.empty()) return 1.0;

  double combined_selectivity{1.0};
  bool has_any_estimate{false};

  auto *est = CostModelServer::Instance(CostEstimator::EngineType::RAPID);
  if (!est) return RapidCostConstants::kUnknownPredicateSelectivity;

  for (TABLE *table : tables) {
    double table_selectivity = SelectivityEstimator::estimate_selectivity(table, f.condition);
    if (table_selectivity < 1.0) {
      combined_selectivity *= table_selectivity;
      has_any_estimate = true;
    }
  }

  if (!has_any_estimate) combined_selectivity = RapidCostConstants::kUnestimatedFilterSelectivity;
  return std::max(0.0001, std::min(1.0, combined_selectivity));
}

double SelectivityEstimator::estimate_aggregate_selectivity(const JoinHypergraph &graph, AccessPath *path) {
  if (path->type != AccessPath::AGGREGATE) return 1.0;

  auto &agg = path->aggregate();
  if (!agg.child) return 1.0;

  double input_rows = agg.child->num_output_rows();
  if (input_rows <= 1.0) return 1.0;

  table_map covered = ShannonBase::Optimizer::Utils::get_tablescovered(path);
  std::vector<TABLE *> tables = get_tables_from_tablemap(covered, graph);

  if (tables.empty()) return std::sqrt(input_rows) / input_rows;

  TABLE *primary_table = tables[0];
  auto *rpd_table = Utils::rpd_lookup_func()(primary_table);

  if (!rpd_table) return std::sqrt(input_rows) / input_rows;

  const auto &table_meta = rpd_table->meta();
  std::vector<uint64_t> ndv_values;
  for (const auto &field : table_meta.fields) {
    if (field.statistics) {
      const uint64_t ndv = field.statistics->get_basic_stats().distinct_count.load(std::memory_order_acquire);
      if (ndv > 0) {
        ndv_values.push_back(ndv);
      }
    }
  }

  if (ndv_values.empty()) return std::sqrt(input_rows) / input_rows;

  std::sort(ndv_values.begin(), ndv_values.end(), std::greater<uint64_t>());

  uint64_t estimated_ndv{0};
  if (ndv_values.size() == 1) {
    estimated_ndv = ndv_values[0];
  } else {
    estimated_ndv = estimate_multicolumnNDV(ndv_values, input_rows);
  }

  double output_rows = std::min(static_cast<double>(estimated_ndv), input_rows);
  output_rows = std::max(output_rows, std::sqrt(input_rows));
  return output_rows / input_rows;
}

double SelectivityEstimator::estimate_join_selectivity(const JoinHypergraph &graph, AccessPath *path) {
  if (!path) return kDefaultJoinSelectivity;

  // Collect the join conditions from the access path node.
  std::vector<Item *> join_conds;

  if (path->type == AccessPath::HASH_JOIN) {
    const auto &hj = path->hash_join();
    // hj.join_predicate is a vector of Item pointers pushed down from the
    // optimizer; each element may be a compound Item_cond or a leaf func.
    for (const Item_eq_base *eq : hj.join_predicate->expr->equijoin_conditions)
      join_conds.push_back(const_cast<Item_eq_base *>(eq));
    for (Item *extra : hj.join_predicate->expr->join_conditions) join_conds.push_back(extra);
  } else if (path->type == AccessPath::NESTED_LOOP_JOIN) {
    const auto &nlj = path->nested_loop_join();
    for (const Item_eq_base *eq : nlj.join_predicate->expr->equijoin_conditions)
      join_conds.push_back(const_cast<Item_eq_base *>(eq));
    for (Item *extra : nlj.join_predicate->expr->join_conditions) join_conds.push_back(extra);
  }

  if (join_conds.empty()) return kDefaultJoinSelectivity;

  double combined{1.0};
  int matched{0};

  for (const Item *cond : join_conds) {
    if (!cond) continue;
    double sel = estimate_join_item_selectivity(cond);
    // estimate_join_item_selectivity returns kDefaultJoinSelectivity (0.1)
    // when it cannot resolve statistics.  Only fold in estimates that are
    // genuinely stat-derived (i.e. not exactly the fallback magic number).
    const bool is_fallback = (std::fabs(sel - kDefaultJoinSelectivity) < 1e-9);
    combined *= sel;
    if (!is_fallback) ++matched;
  }

  if (matched == 0) return kDefaultJoinSelectivity;

  return std::max(kMinJoinSelectivity, std::min(kMaxJoinSelectivity, combined));
}

std::vector<TABLE *> SelectivityEstimator::get_tables_from_tablemap(table_map tmap, const JoinHypergraph &graph) {
  std::vector<TABLE *> tables;

  for (size_t node_idx = 0; node_idx < graph.nodes.size(); ++node_idx) {
    TABLE *table = graph.nodes[node_idx].table();
    if (!table) continue;

    table_map table_bit = table->pos_in_table_list->map();
    if (tmap & table_bit) {
      tables.push_back(table);
    }
  }

  return tables;
}

uint64_t SelectivityEstimator::estimate_singlecolumnNDV(TABLE *table, Item *group_item, double input_rows) {
  if (!table || !group_item) return 0;

  if (group_item->type() != Item::FIELD_ITEM) return static_cast<uint64_t>(std::sqrt(input_rows));

  auto *field_item = static_cast<Item_field *>(group_item);
  if (field_item->field->table != table) return 0;

  uint32_t col_idx = field_item->field->field_index();
  auto *col_stats = SelectivityEstimator::get_column_statistics(table, col_idx);

  if (!col_stats) return static_cast<uint64_t>(std::sqrt(input_rows));

  const auto &basic = col_stats->get_basic_stats();
  uint64_t ndv = basic.distinct_count;
  return std::min(ndv, static_cast<uint64_t>(input_rows));
}

uint64_t SelectivityEstimator::estimate_multicolumnNDV(const std::vector<uint64_t> &column_ndvs, double input_rows) {
  if (column_ndvs.empty()) return 0;
  if (column_ndvs.size() == 1) return column_ndvs[0];

  uint64_t ndv1 = column_ndvs[0];
  uint64_t ndv2 = column_ndvs[1];

  double geometric_mean = std::sqrt(static_cast<double>(ndv1) * static_cast<double>(ndv2));

  constexpr double correlation_factor{1.5};
  uint64_t combined_ndv = static_cast<uint64_t>(geometric_mean * correlation_factor);

  if (column_ndvs.size() > 2) {
    for (size_t i = 2; i < column_ndvs.size(); ++i) {
      double growth_factor = 1.0 + 0.5 / i;
      combined_ndv = static_cast<uint64_t>(combined_ndv * growth_factor);
    }
  }

  combined_ndv = std::min(combined_ndv, static_cast<uint64_t>(input_rows));
  combined_ndv = std::max(combined_ndv, ndv1);

  return combined_ndv;
}

Imcs::ColumnStatistics *SelectivityEstimator::get_column_statistics(TABLE *table, uint32_t col_idx) {
  if (!table) return nullptr;

  auto *rpd_table = Utils::rpd_lookup_func()(table);
  if (!rpd_table) return nullptr;

  const auto &table_meta = rpd_table->meta();
  if (col_idx >= table_meta.fields.size()) return nullptr;

  return table_meta.fields[col_idx].statistics.get();
}

double SelectivityEstimator::estimate_predicate_selectivity_internal(const TABLE *table, const Item *condition,
                                                                     bool *can_use_storage_index) {
  if (!condition) return 1.0;
  *can_use_storage_index = false;
  auto get_rapid_table = [&](const TABLE *table) -> Imcs::RpdTable * {
    if (!table || !table->file) return nullptr;
    auto share = ShannonBase::loaded_tables()->get(table->s->db.str, table->s->table_name.str);
    if (!share) return nullptr;
    return ShannonBase::Imcs::Imcs::instance()->get_rpd_table(share->m_tableid);
  };

  // Get Rapid table for statistics
  auto *rpd_table = get_rapid_table(table);
  if (!rpd_table) {
    return SelectivityEstimator::estimate_selectivity_fallback(condition);
  }

  // Parse Item tree to extract predicates
  PredicateAnalyzer analyzer(table, rpd_table);
  double selectivity = analyzer.analyze(condition, can_use_storage_index);
  return selectivity;
}

double SelectivityEstimator::estimate_selectivity_fallback(const Item *condition) {
  if (!condition) return 1.0;

  // Simple heuristics based on Item type
  switch (condition->type()) {
    case Item::FUNC_ITEM: {
      Item_func *func = static_cast<Item_func *>(const_cast<Item *>(condition));
      switch (func->functype()) {
        case Item_func::EQ_FUNC:
          return 0.1;  // Equality: 10%
        case Item_func::LT_FUNC:
        case Item_func::LE_FUNC:
        case Item_func::GT_FUNC:
        case Item_func::GE_FUNC:
          return 0.33;  // Range: 33%
        case Item_func::BETWEEN:
          return 0.25;  // Between: 25%
        case Item_func::IN_FUNC:
          return 0.2;  // IN: 20%
        default:
          return RapidCostConstants::kUnknownPredicateSelectivity;  // Unknown: 50%
      }
    } break;
    case Item::COND_ITEM: {
      Item_cond *cond = static_cast<Item_cond *>(const_cast<Item *>(condition));
      if (cond->functype() == Item_func::COND_AND_FUNC) {
        // AND: multiply selectivities
        double sel{1.0};
        List_iterator<Item> li(*cond->argument_list());
        Item *arg;
        while ((arg = li++)) {
          sel *= SelectivityEstimator::estimate_selectivity_fallback(arg);
        }
        return sel;
      } else if (cond->functype() == Item_func::COND_OR_FUNC) {
        // OR: 1 - product of (1 - selectivity)
        double prob_none{1.0};
        List_iterator<Item> li(*cond->argument_list());
        Item *arg;
        while ((arg = li++)) {
          double s = SelectivityEstimator::estimate_selectivity_fallback(arg);
          prob_none *= (1.0 - s);
        }
        return 1.0 - prob_none;
      }
      return RapidCostConstants::kUnknownPredicateSelectivity;
    } break;
    default:
      return RapidCostConstants::kUnknownPredicateSelectivity;  // Unknown: 50%
  }
}

std::unordered_map<CostEstimator::EngineType, CostEstimator *> CostModelServer::instances_;
std::mutex CostModelServer::instance_mutex_;

/**
 *   MySQL Cost Model Reference:
 * - Row evaluation cost: 0.1 (CPU cost per row)
 * - Key comparison cost: 0.05 (CPU cost per key comparison)
 * - Memory block read cost: 0.25 (reading a block from memory)
 * - Disk block read cost: 1.0 (reading a block from disk)
 * - Disk seek cost: 2.0 (seek operation cost)
 */
CostEstimator *CostModelServer::Instance(CostEstimator::EngineType type) {
  std::lock_guard<std::mutex> lock(instance_mutex_);
  auto it = instances_.find(type);
  if (it != instances_.end()) return it->second;

  if (type == CostEstimator::EngineType::RAPID) {
    double cpu_factor{MySQLCostConstants::ROW_EVALUATE_COST}, mem_factor{MySQLCostConstants::MEMORY_BLOCK_READ},
        io_factor{MySQLCostConstants::IO_BLOCK_READ};
    const double columnar_efficiency{RapidCostConstants::kColumnarEfficiency};
    const double compression_benefit{RapidCostConstants::kCompressionBenefit};
    // No whole-query parallelism discount: see kParallelismFactor. Operator
    // parallelism is credited in ModifyHashJoinCost(). This used to scale the
    // CPU factor down by core count (0.5 at 64 cores), promising the hypergraph
    // optimizer a speedup the executor could not deliver across the board.
    const double parallelism_factor{RapidCostConstants::kParallelismFactor};
    // CPU factor: MySQL baseline * columnar * vectorization * parallelism
    cpu_factor =
        MySQLCostConstants::ROW_EVALUATE_COST * columnar_efficiency * VectorizationFactor() * parallelism_factor;

    // Memory factor: MySQL baseline * columnar efficiency
    // (Columnar access has better cache locality)
    mem_factor = MySQLCostConstants::MEMORY_BLOCK_READ * columnar_efficiency;

    // I/O factor: MySQL baseline * compression benefit
    // (Compression significantly reduces I/O)
    // Note: Rapid is in-memory, so I/O is actually memory access
    io_factor = MySQLCostConstants::MEMORY_BLOCK_READ * compression_benefit;

    cpu_factor = std::max(cpu_factor, MIN_CPU_FACTOR);
    mem_factor = std::max(mem_factor, MIN_MEM_FACTOR);
    io_factor = std::max(io_factor, MIN_IO_FACTOR);
    auto *estimator = new RpdCostEstimator(cpu_factor, mem_factor, io_factor);
    instances_[type] = estimator;
    return estimator;
  }

  // EngineType has no other member with an estimator behind it: RAPID is
  // the only engine Rapid costs, and MYSQL exists to spell "no Rapid
  // estimator". Every caller null-checks the result, so returning nullptr is
  // the contract rather than a gap to fill.
  return nullptr;
}

// GROUP BY and both implementations of DISTINCT must agree on cardinality.
// Use resolved keys, including fields introduced by subquery decorrelation.
// An ART index alone does not imply records-per-key statistics.
static void RefineGroupRows(THD *thd, const JoinHypergraph &graph, AccessPath *path) {
  if (!thd || !path) return;

  std::vector<Item *> keys;
  AccessPath *child{nullptr};
  if (path->type == AccessPath::AGGREGATE) {
    if (graph.join() == nullptr || path->aggregate().olap != UNSPECIFIED_OLAP_TYPE) return;

    for (const Cached_item &cached : graph.join()->group_fields) {
      if (Item *item = cached.get_item()) keys.push_back(item);
    }

    child = path->aggregate().child;
  } else if (path->type == AccessPath::SORT && path->sort().remove_duplicates) {
    const auto &sort = path->sort();
    if (!sort.order || sort.limit != HA_POS_ERROR) return;

    for (ORDER *order = sort.order; order != nullptr; order = order->next) {
      if (order->item == nullptr || *order->item == nullptr) return;
      keys.push_back(*order->item);
    }

    child = sort.child;
  } else if (path->type == AccessPath::REMOVE_DUPLICATES && graph.join() != nullptr && graph.join()->select_distinct) {
    const auto &dedup = path->remove_duplicates();
    for (int i = 0; i < dedup.group_items_size; ++i) {
      if (dedup.group_items[i] == nullptr) return;
      keys.push_back(dedup.group_items[i]);
    }

    child = dedup.child;
  }

  if (keys.empty() || !child || child->num_output_rows() <= 0) return;

  double groups{0.0};
  if (!PlanningStatistics::Groups(thd, keys, child->num_output_rows(), &groups)) return;
  if (!std::isfinite(groups)) return;

  groups = std::min(groups, child->num_output_rows());
  path->set_num_output_rows(groups);
  if (thd->opt_trace.is_started()) {
    Opt_trace_object trace(&thd->opt_trace);
    trace.add_alnum("decision", "rapid_group").add("ndv_groups", groups);
  }
}

namespace {
double RapidTableRowCount(const TABLE *table) {
  if (table == nullptr || table->s == nullptr) return 0.0;
  auto *rpd = Utils::rpd_lookup_func()(const_cast<TABLE *>(table));
  if (rpd != nullptr && rpd->count_total_rows() > 0) return static_cast<double>(rpd->count_total_rows());

  if (table->file != nullptr && table->file->stats.records != HA_POS_ERROR && table->file->stats.records > 0)
    return static_cast<double>(table->file->stats.records);

  return 0.0;
}

bool AddJoinField(TABLE *table, Field *field, std::unordered_map<TABLE *, std::vector<Field *>> *fields) {
  if (table == nullptr || field == nullptr || field->table != table) return false;

  auto &list = (*fields)[table];
  if (std::find(list.begin(), list.end(), field) == list.end()) list.push_back(field);

  return true;
}

double CorrectUniqueKeySelectivity(THD *thd, const std::unordered_map<TABLE *, std::vector<Field *>> &table_fields,
                                   double current_rows, double left_rows, double right_rows, const TABLE *left_table,
                                   const TABLE *right_table) {
  double best_ratio{1.0};
  double upper_bound = std::numeric_limits<double>::infinity();
  const char *best_key{nullptr};
  for (auto &entry : table_fields) {
    TABLE *table = entry.first;
    auto &matched_fields = entry.second;
    if (table == nullptr || table->s == nullptr || matched_fields.size() < 2) continue;
    // A unique base key can be duplicated by a join below this edge.
    // Only a direct scan (possibly filtered) proves uniqueness here.
    if (table != left_table && table != right_table) continue;

    for (uint key_idx = 0; key_idx < table->s->keys; ++key_idx) {
      const KEY &key = table->key_info[key_idx];
      if (!(key.flags & HA_NOSAME) || key.actual_key_parts < 2) continue;

      const double table_rows = RapidTableRowCount(table);
      if (table_rows <= 0.0) continue;

      bool all_parts_matched{true};
      uint matched_parts{0};
      double old_selectivity{1.0};
      for (uint part = 0; part < key.actual_key_parts; ++part) {
        Field *field = key.key_part[part].field;
        if (field == nullptr || field->is_nullable() ||
            std::find(matched_fields.begin(), matched_fields.end(), field) == matched_fields.end()) {
          all_parts_matched = false;
          continue;
        }
        ++matched_parts;
        ColumnEstimate column;
        if (!PlanningStatistics::Column(thd, field, &column) || column.non_null_distinct_values < 1.0) {
          all_parts_matched = false;
          continue;
        }
        old_selectivity *= 1.0 / std::max(1.0, column.distinct_groups(field->table->is_nullable()));
      }
      if (!all_parts_matched && matched_parts > 0 && thd->opt_trace.is_started()) {
        Opt_trace_object trace(&thd->opt_trace);
        trace.add_alnum("decision", "rapid_composite_partial")
            .add_utf8("table", table->s->table_name.str)
            .add_alnum("key", key.name)
            .add("matched_parts", matched_parts)
            .add("key_parts", key.actual_key_parts)
            .add("left_rows", left_rows)
            .add("right_rows", right_rows)
            .add("current_rows", current_rows);
      }
      if (!all_parts_matched || old_selectivity <= 0.0) continue;

      // A fully matched unique key yields at most one match per outer row.
      upper_bound = std::min(upper_bound, table == left_table ? right_rows : left_rows);
      if (!best_key) best_key = key.name;

      const double new_selectivity = 1.0 / table_rows;
      if (new_selectivity <= old_selectivity) continue;

      const double ratio = new_selectivity / old_selectivity;
      if (ratio > best_ratio) {
        best_ratio = ratio;
        best_key = key.name;
      }
    }
  }

  if (!best_key) return current_rows;
  const double refined = std::min(current_rows * best_ratio, upper_bound);
  if (!std::isfinite(refined) || refined == current_rows) return current_rows;

  if (thd->opt_trace.is_started()) {
    Opt_trace_object trace(&thd->opt_trace);
    trace.add_alnum("decision", "rapid_composite_key_join")
        .add("rows_before", current_rows)
        .add("rows_after", refined)
        .add_alnum("key", best_key);
  }
  return refined;
}

}  // namespace

// Refine inner-join rows when the equijoin binds all parts of a composite unique key.
double SelectivityEstimator::estimate_composite_join_rows(THD *thd, const RelationalExpression *expr,
                                                          const AccessPath *outer, const AccessPath *inner,
                                                          double current_rows) {
  const double left_rows = outer->num_output_rows();
  const double right_rows = inner->num_output_rows();
  if (thd == nullptr || expr == nullptr || !std::isfinite(current_rows) || current_rows <= 0.0 ||
      !std::isfinite(left_rows) || !std::isfinite(right_rows) || left_rows <= 0.0 || right_rows <= 0.0)
    return current_rows;

  if (expr->type != RelationalExpression::INNER_JOIN && expr->type != RelationalExpression::STRAIGHT_INNER_JOIN &&
      expr->type != RelationalExpression::MULTI_INNER_JOIN)
    return current_rows;

  std::unordered_map<TABLE *, std::vector<Field *>> table_fields;
  for (Item_eq_base *condition : expr->equijoin_conditions) {
    if (condition == nullptr) continue;

    Item *left = condition->get_arg(0) ? condition->get_arg(0)->real_item() : nullptr;
    Item *right = condition->get_arg(1) ? condition->get_arg(1)->real_item() : nullptr;
    if (left == nullptr || right == nullptr || left->type() != Item::FIELD_ITEM || right->type() != Item::FIELD_ITEM)
      continue;

    Field *left_field = down_cast<Item_field *>(left)->field;
    Field *right_field = down_cast<Item_field *>(right)->field;
    if (left_field == nullptr || right_field == nullptr || left_field->table == right_field->table) continue;

    // A coercion can make distinct key values compare equal.
    if (!left_field->eq_def(right_field)) continue;

    AddJoinField(left_field->table, left_field, &table_fields);
    AddJoinField(right_field->table, right_field, &table_fields);
  }

  if (table_fields.empty()) return current_rows;
  while (outer->type == AccessPath::FILTER) outer = outer->filter().child;
  while (inner->type == AccessPath::FILTER) inner = inner->filter().child;
  return CorrectUniqueKeySelectivity(thd, table_fields, current_rows, left_rows, right_rows, GetBasicTable(outer),
                                     GetBasicTable(inner));
}

double SelectivityEstimator::estimate_hash_join_rows(THD *thd, const AccessPath *path) {
  const auto &join = path->hash_join();
  const auto *expr = join.join_predicate ? join.join_predicate->expr : nullptr;
  return estimate_composite_join_rows(thd, expr, join.outer, join.inner, path->num_output_rows());
}

double SelectivityEstimator::estimate_unique_lookup_rows(THD *thd, const AccessPath *lookup, double input_rows,
                                                         double current_rows) {
  if (!lookup || lookup->type != AccessPath::EQ_REF || !(current_rows > 0 && input_rows > current_rows))
    return current_rows;

  const auto &eq = lookup->eq_ref();
  if (!eq.table || !eq.ref || eq.ref->key_parts < 2 || eq.ref->key < 0 ||
      static_cast<uint>(eq.ref->key) >= eq.table->s->keys)
    return current_rows;

  const KEY &key = eq.table->key_info[eq.ref->key];
  if (!(key.flags & HA_NOSAME) || eq.ref->key_parts != key.user_defined_key_parts) return current_rows;

  // Finalization may have removed the equalities already consumed by
  // EQ_REF. The lookup descriptor still identifies every bound key part.
  std::unordered_map<TABLE *, std::vector<Field *>> fields;
  for (uint i = 0; i < eq.ref->key_parts; ++i) {
    if (!eq.ref->items[i] || eq.ref->items[i]->real_item()->type() != Item::FIELD_ITEM) return current_rows;
    AddJoinField(eq.table, key.key_part[i].field, &fields);
  }
  return CorrectUniqueKeySelectivity(thd, fields, current_rows, input_rows, 1.0, nullptr, eq.table);
}

namespace {
// Only a base scan can prove uniqueness from its primary key. A join below
// the build side could already have duplicated that key.
bool BindsBuildPrimaryKey(const AccessPath *path) {
  const auto &join = path->hash_join();
  const auto *expr = join.join_predicate ? join.join_predicate->expr : nullptr;
  if (!expr ||
      (expr->type != RelationalExpression::INNER_JOIN && expr->type != RelationalExpression::STRAIGHT_INNER_JOIN &&
       expr->type != RelationalExpression::MULTI_INNER_JOIN) ||
      !join.inner || join.inner->type != AccessPath::TABLE_SCAN || !join.outer)
    return false;
  const TABLE *table = join.inner->table_scan().table;
  if (!table || !table->s || table->s->primary_key >= table->s->keys) return false;
  const KEY &pk = table->key_info[table->s->primary_key];
  for (uint i = 0; i < pk.user_defined_key_parts; ++i) {
    const auto &part = pk.key_part[i];
    if (!part.field || part.key_part_flag & HA_PART_KEY_SEG) return false;
    const auto bound = [&](Item_eq_base *eq) {
      if (!Utils::is_simple_equijoin(eq)) return false;
      Field *a = down_cast<Item_field *>(eq->get_arg(0)->real_item())->field;
      Field *b = down_cast<Item_field *>(eq->get_arg(1)->real_item())->field;
      if (b == part.field) std::swap(a, b);
      return a == part.field && b && b->table != table && a->eq_def(b) && a->result_type() == eq->compare_type() &&
             (eq->compare_type() != STRING_RESULT || eq->compare_collation() == a->charset());
    };
    if (std::none_of(expr->equijoin_conditions.begin(), expr->equijoin_conditions.end(), bound)) return false;
  }
  return pk.user_defined_key_parts != 0;
}
}  // namespace

double SelectivityEstimator::estimate_output_rows(THD *thd, const AccessPath *input) {
  const double rows = input->num_output_rows();
  if (!(rows > 0.0)) return rows;

  // A composite EQ_REF can be priced as independent equalities by MySQL.
  // Carry the correction through subsequent unique lookups only. A filter,
  // fan-out or outer join breaks that relationship.
  const AccessPath *path = input;
  while (path->type == AccessPath::NESTED_LOOP_JOIN || path->type == AccessPath::HASH_JOIN) {
    if (path->type == AccessPath::HASH_JOIN) {
      const double before = path->num_output_rows();
      if (!(before > 0.0)) break;
      const double corrected = estimate_hash_join_rows(thd, path);
      if (corrected > before) return rows * (corrected / before);
      if (!BindsBuildPrimaryKey(path) || before > path->hash_join().outer->num_output_rows()) break;
      path = path->hash_join().outer;
      continue;
    }
    const auto &edge = path->nested_loop_join();
    if (edge.join_type != JoinType::INNER || !edge.inner || !edge.outer || edge.inner->type != AccessPath::EQ_REF ||
        !edge.inner->eq_ref().ref)
      break;

    if (edge.inner->eq_ref().ref->key_parts > 1) {
      const double before = path->num_output_rows();
      const double outer = edge.outer->num_output_rows();
      if (!(before > 0.0 && outer > before)) break;

      const double corrected = SelectivityEstimator::estimate_unique_lookup_rows(thd, edge.inner, outer, before);
      if (corrected > before) return rows * (corrected / before);
      break;
    }
    path = edge.outer;
  }
  return rows;
}

// Composite-key join refinement is applied to cost estimates by the callers
// below. It must not rewrite AccessPath::num_output_rows during hypergraph
// enumeration: candidate paths for the same subgraph may have different join
// splits (and therefore different predicate subsets), and the optimizer asserts
// that all of them report the same row count.

// Estimate residual equality rows on base accesses.
void SelectivityEstimator::estimate_path_rows(THD *thd, const JoinHypergraph &graph, AccessPath *path) {
  // HAVING is proposed after grouping, before the outer query enumerates
  // joins against the materialized result. Use the same estimate for
  // every physical alternative. Joins and rollup can repeat input values.
  if (path->type == AccessPath::FILTER && graph.nodes.size() == 1 && graph.join() &&
      graph.join()->having_cond == path->filter().condition && graph.join()->group_fields.elements &&
      graph.join()->rollup_state == JOIN::RollupState::NONE && path->num_output_rows() > 1) {
    const double rows = PlanningStatistics::HavingRows(thd, graph.nodes[0].table(), path->filter().condition,
                                                       path->filter().child->num_output_rows());
    if (rows > 0 && rows < path->num_output_rows()) {
      if (thd->opt_trace.is_started()) {
        Opt_trace_object trace(&thd->opt_trace);
        trace.add_alnum("decision", "rapid_having_sum")
            .add("groups", path->filter().child->num_output_rows())
            .add("rows", rows);
      }
      path->set_num_output_rows(rows);
      path->num_output_rows_before_filter = rows;
    }
    return;
  }

  if (path->type == AccessPath::AGGREGATE || path->type == AccessPath::SORT ||
      path->type == AccessPath::REMOVE_DUPLICATES)
    return RefineGroupRows(thd, graph, path);

  // Join cardinality refinement is applied to the cost estimate inside
  // ModifyHashJoinCost()/ModifyNestedLoopJoinCost() instead of mutating the
  // AccessPath here: the hypergraph optimizer asserts that every candidate
  // path for the same subgraph reports the same row count, and a per-split
  // refinement of the stored cardinality breaks that invariant.

  if (IsEmpty(path->filter_predicates) || !GetBasicTable(path)) return;

  if (path->num_output_rows() <= 0 || path->num_output_rows_before_filter <= 0 ||
      Overlaps(path->filter_predicates, graph.materializable_predicates))
    return;

  const double original_rows = path->num_output_rows();
  const double original_before_filter = path->num_output_rows_before_filter;
  double rows = original_rows;
  bool changed{false};
  for (int index : BitsSetIn(path->filter_predicates)) {
    if (static_cast<unsigned>(index) >= graph.num_where_predicates) break;

    const auto &predicate = graph.predicates[index];
    if (predicate.selectivity <= 0 || !is_function_of_type(predicate.condition, Item_func::EQ_FUNC)) continue;

    auto *eq = down_cast<Item_func_eq *>(predicate.condition);
    Item *field_item = eq->arguments()[0]->real_item();
    Item *literal = eq->arguments()[1]->real_item();

    if (field_item->basic_const_item()) std::swap(field_item, literal);
    if (field_item->type() != Item::FIELD_ITEM || !literal->basic_const_item() ||
        literal->result_type() != field_item->result_type())
      continue;

    Field *field = down_cast<Item_field *>(field_item)->field;
    if (!field->table->file || !field->table->file->ha_get_primary_handler() || field->is_nullable() ||
        field->table->is_nullable() || !field->part_of_key.is_clear_all() ||
        field->table->find_histogram(field->field_index()) ||
        (field->result_type() == STRING_RESULT && eq->compare_collation() != field->charset()))
      continue;

    ColumnEstimate column;
    if (!PlanningStatistics::Column(thd, field, &column) || column.non_null_distinct_values < 1) continue;

    const double selectivity = 1.0 / column.non_null_distinct_values;
    rows *= selectivity / predicate.selectivity;
    changed = true;
    if (thd->opt_trace.is_started()) {
      Opt_trace_object trace(&thd->opt_trace);
      trace.add_alnum("decision", "rapid_equality").add("ndv_selectivity", selectivity);
    }
  }

  if (!changed) return;
  // Ignore a stale before-filter estimate that sits below the current rows.
  if (original_before_filter > 0 && original_before_filter >= original_rows)
    rows = std::min(rows, original_before_filter);
  path->set_num_output_rows(rows);
}

bool ModifyTableScanCost(const THD *thd, const JoinHypergraph &graph, const AccessPath *path,
                         const ShannonBase::Rapid_execution_context *rapid_exec_ctx) {
  TABLE *table = path->table_scan().table;
  if (!table) return false;

  auto *mutable_thd = const_cast<THD *>(thd);
  auto *mutable_path = const_cast<AccessPath *>(path);
  // Refine residual field/literal equalities using IMCS NDV, preserving all other factors.
  if (mutable_thd != nullptr && GetBasicTable(path) != nullptr && !IsEmpty(path->filter_predicates) &&
      path->num_output_rows() > 0 && path->num_output_rows_before_filter > 0 &&
      !Overlaps(path->filter_predicates, graph.materializable_predicates)) {
    const double original_rows = path->num_output_rows();
    const double original_before_filter = path->num_output_rows_before_filter;
    double rows = original_rows;
    bool changed{false};
    for (int index : BitsSetIn(path->filter_predicates)) {
      if (static_cast<unsigned>(index) >= graph.num_where_predicates) break;

      const auto &predicate = graph.predicates[index];
      if (predicate.selectivity <= 0 || !is_function_of_type(predicate.condition, Item_func::EQ_FUNC)) continue;

      auto *eq = down_cast<Item_func_eq *>(predicate.condition);
      Item *field_item = eq->arguments()[0]->real_item();
      Item *literal = eq->arguments()[1]->real_item();
      if (field_item->basic_const_item()) std::swap(field_item, literal);
      if (field_item->type() != Item::FIELD_ITEM || !literal->basic_const_item() ||
          literal->result_type() != field_item->result_type())
        continue;

      Field *field = down_cast<Item_field *>(field_item)->field;
      if (!field->table->file || !field->table->file->ha_get_primary_handler() || field->is_nullable() ||
          field->table->is_nullable() || !field->part_of_key.is_clear_all() ||
          field->table->find_histogram(field->field_index()) ||
          (field->result_type() == STRING_RESULT && eq->compare_collation() != field->charset()))
        continue;

      ColumnEstimate column;
      if (!PlanningStatistics::Column(mutable_thd, field, &column) || column.non_null_distinct_values < 1) continue;

      const double selectivity = 1.0 / column.non_null_distinct_values;
      rows *= selectivity / predicate.selectivity;
      changed = true;
      if (mutable_thd->opt_trace.is_started()) {
        Opt_trace_object trace(&mutable_thd->opt_trace);
        trace.add_alnum("decision", "rapid_equality").add("ndv_selectivity", selectivity);
      }
    }

    if (changed) {
      // Ignore a stale before-filter estimate that sits below the current rows.
      if (original_before_filter > 0 && original_before_filter >= original_rows)
        rows = std::min(rows, original_before_filter);
      mutable_path->set_num_output_rows(rows);
    }
  }
  if (mutable_thd != nullptr && mutable_thd->is_error()) return true;

  // An internal temporary table -- a materialised UNION or derived result --
  // is not a user table and can never be loaded in IMCS, so the check below
  // would reject the whole plan for it. Hypergraph materialises UNION into
  // one, which refused a UNION over two loaded tables while the identical
  // query ran fine on the legacy optimizer.
  if (table->s != nullptr && table->s->tmp_table != NO_TMP_TABLE) return false;

  auto get_rpd_table = [&](TABLE *table) -> ShannonBase::Imcs::RpdTable * {
    auto share = ShannonBase::loaded_tables()->get(table->s->db.str, table->s->table_name.str);
    if (!share) return nullptr;
    return ShannonBase::Imcs::Imcs::instance()->get_rpd_table(share->m_tableid);
  };

  auto *rpd_table = get_rpd_table(table);
  if (!rpd_table) {
    ::SetSecondaryEngineOffloadFailedReason(thd, "Table not loaded in IMCS", false);
    return true;  // refuse to offload
  }

  ha_rows total_rows{0};
  size_t total_imcus{0};
  bool is_part_table = (rpd_table->type() == ShannonBase::Imcs::RpdTable::TYPE::PARTTABLE);
  if (is_part_table) {
    auto *part_table = down_cast<ShannonBase::Imcs::PartTable *>(rpd_table);
    total_rows = part_table->count_total_rows();
    total_imcus = part_table->count_total_imcus();
  } else {
    total_rows = rpd_table->count_total_rows();
    total_imcus = rpd_table->meta().total_imcus.load(std::memory_order_relaxed);
  }

  if (total_rows == 0) {
    auto *mutable_path = const_cast<AccessPath *>(path);
    mutable_path->set_num_output_rows(0.0);
    mutable_path->num_output_rows_before_filter = 0.0;
    mutable_path->set_cost(0.0);
    mutable_path->set_cost_before_filter(0.0);
    mutable_path->set_init_cost(0.0);
    mutable_path->set_init_once_cost(0.0);
    return false;
  }

  hypergraph::NodeMap node_bit{0};
  for (size_t i = 0; i < graph.nodes.size(); ++i) {
    if (graph.nodes[i].table() == table) {
      node_bit = TableBitmap(i);
      break;
    }
  }
  std::vector<Item *> applicable_predicates;

  for (size_t i = 0; i < graph.predicates.size(); ++i) {
    const auto &pred = graph.predicates[i];
    // Extract only single-table predicates (can be pushed down to scan)
    if (node_bit != 0 && pred.total_eligibility_set != 0 && (pred.total_eligibility_set & ~node_bit) == 0) {
      applicable_predicates.push_back(pred.condition);
    }
  }

  // using PredicateAnalyzer estimate selectivity and Storage Index
  bool can_use_si{false};
  double row_selectivity{1.0};
  if (!applicable_predicates.empty()) {
    Item *combined = Utils::combine_with_and(applicable_predicates, thd);
    PredicateAnalyzer analyzer(table, rpd_table);
    row_selectivity = analyzer.analyze(combined, &can_use_si);
  }

  double imcu_skip_ratio{0.0};
  if (can_use_si && total_imcus > 0 && !applicable_predicates.empty()) {
    std::vector<std::unique_ptr<ShannonBase::Imcs::Predicate>> imcs_predicates;
    for (Item *item : applicable_predicates) {
      auto pred = Optimizer::convert_item_to_predicate(thd, item);
      if (pred) imcs_predicates.push_back(std::move(pred));
    }

    size_t skippable_imcus{0};
    for (size_t imcu_idx = 0; imcu_idx < total_imcus; ++imcu_idx) {
      auto imcu = rpd_table->locate_imcu(imcu_idx);
      if (!imcu) continue;

      const auto *si = imcu->get_storage_index();
      if (!si) continue;

      if (si->can_skip_imcu(imcs_predicates)) skippable_imcus++;
    }

    imcu_skip_ratio = static_cast<double>(skippable_imcus) / total_imcus;
  }

  double effective_rows = total_rows * row_selectivity;
  double effective_imcus [[maybe_unused]] = total_imcus * (1.0 - imcu_skip_ratio);

  double scan_cost = ShannonBase::rapid_cost_estimator()->cost(thd, rpd_table, path);
  if (imcu_skip_ratio > 0) scan_cost *= (1.0 - imcu_skip_ratio);

  const_cast<AccessPath *>(path)->set_cost(scan_cost);
  const_cast<AccessPath *>(path)->set_cost_before_filter(scan_cost);
  const_cast<AccessPath *>(path)->set_init_cost(0.0);
  const_cast<AccessPath *>(path)->set_init_once_cost(0.0);

  const_cast<ShannonBase::Rapid_execution_context *>(rapid_exec_ctx)
      ->RegisterTableImcsCost(table, scan_cost, effective_rows, imcu_skip_ratio, can_use_si);
  return false;
}

bool ModifyIndexScanCost(THD *thd, const JoinHypergraph &graph [[maybe_unused]], AccessPath *path,
                         ShannonBase::Rapid_execution_context *rapid_exec_ctx) {
  TABLE *table{nullptr};
  KEY *key_info{nullptr};
  uint key_idx{MAX_KEY};

  // get index info.
  switch (path->type) {
    case AccessPath::INDEX_SCAN: {
      auto &idx = path->index_scan();
      table = idx.table;
      key_idx = idx.idx;
      if (table && key_idx < table->s->keys) {
        key_info = &table->key_info[key_idx];
      }
      break;
    }
    case AccessPath::REF: {
      auto &ref = path->ref();
      table = ref.table;
      key_idx = ref.ref->key;
      if (table && key_idx < table->s->keys) {
        key_info = &table->key_info[key_idx];
      }
      break;
    }
    case AccessPath::EQ_REF: {
      auto &eq_ref = path->eq_ref();
      table = eq_ref.table;
      key_idx = eq_ref.ref->key;
      if (table && key_idx < table->s->keys) {
        key_info = &table->key_info[key_idx];
      }
      break;
    }
    case AccessPath::INDEX_RANGE_SCAN: {
      auto &range = path->index_range_scan();
      if (range.used_key_part == nullptr || range.used_key_part[0].field == nullptr) break;

      table = range.used_key_part[0].field->table;
      key_idx = range.index;
      if (table != nullptr && key_idx < table->s->keys) {
        key_info = &table->key_info[key_idx];
      }
      break;
    }
    default:
      return false;
  }
  if (!table) return false;

  // Refine residual field/literal equalities using IMCS NDV before pricing the lookup.
  if (thd != nullptr && GetBasicTable(path) != nullptr && !IsEmpty(path->filter_predicates) &&
      path->num_output_rows() > 0 && path->num_output_rows_before_filter > 0 &&
      !Overlaps(path->filter_predicates, graph.materializable_predicates)) {
    const double original_rows = path->num_output_rows();
    const double original_before_filter = path->num_output_rows_before_filter;
    double rows = original_rows;
    bool changed{false};
    for (int index : BitsSetIn(path->filter_predicates)) {
      if (static_cast<unsigned>(index) >= graph.num_where_predicates) break;

      const auto &predicate = graph.predicates[index];
      if (predicate.selectivity <= 0 || !is_function_of_type(predicate.condition, Item_func::EQ_FUNC)) continue;

      auto *eq = down_cast<Item_func_eq *>(predicate.condition);
      Item *field_item = eq->arguments()[0]->real_item();
      Item *literal = eq->arguments()[1]->real_item();
      if (field_item->basic_const_item()) std::swap(field_item, literal);
      if (field_item->type() != Item::FIELD_ITEM || !literal->basic_const_item() ||
          literal->result_type() != field_item->result_type())
        continue;

      Field *field = down_cast<Item_field *>(field_item)->field;
      if (!field->table->file || !field->table->file->ha_get_primary_handler() || field->is_nullable() ||
          field->table->is_nullable() || !field->part_of_key.is_clear_all() ||
          field->table->find_histogram(field->field_index()) ||
          (field->result_type() == STRING_RESULT && eq->compare_collation() != field->charset()))
        continue;

      ColumnEstimate column;
      if (!PlanningStatistics::Column(thd, field, &column) || column.non_null_distinct_values < 1) continue;

      const double selectivity = 1.0 / column.non_null_distinct_values;
      rows *= selectivity / predicate.selectivity;
      changed = true;
      if (thd->opt_trace.is_started()) {
        Opt_trace_object trace(&thd->opt_trace);
        trace.add_alnum("decision", "rapid_equality").add("ndv_selectivity", selectivity);
      }
    }
    if (changed) {
      // Ignore a stale before-filter estimate that sits below the current rows.
      if (original_before_filter > 0 && original_before_filter >= original_rows)
        rows = std::min(rows, original_before_filter);
      path->set_num_output_rows(rows);
    }
  }
  if (thd != nullptr && thd->is_error()) return true;

  auto get_rpd_table = [&](TABLE *table) -> ShannonBase::Imcs::RpdTable * {
    auto share = ShannonBase::loaded_tables()->get(table->s->db.str, table->s->table_name.str);
    if (!share) return nullptr;
    return ShannonBase::Imcs::Imcs::instance()->get_rpd_table(share->m_tableid);
  };
  auto *rpd_table = get_rpd_table(table);
  if (!rpd_table) {
    ::SetSecondaryEngineOffloadFailedReason(thd, "Table not loaded in Rapid", false);
    return true;
  }

  ShannonBase::Imcs::Index::Index<uchar, row_id_t> *index{nullptr};
  if (key_info) index = rpd_table->get_index(key_info->name);

  ha_rows total_rows;
  size_t total_imcus;
  std::shared_ptr<ShannonBase::Imcs::RpdTable> representative_partition;
  const ShannonBase::Imcs::TableMetadata *table_meta{nullptr};
  bool is_part_table = (rpd_table->type() == ShannonBase::Imcs::RpdTable::TYPE::PARTTABLE);
  if (is_part_table) {
    auto *part_table = down_cast<ShannonBase::Imcs::PartTable *>(rpd_table);
    total_rows = part_table->count_total_rows();
    total_imcus = part_table->count_total_imcus();
    // Use first partition's metadata as approximation for column statistics.
    representative_partition = part_table->representative_partition();
    table_meta = representative_partition ? &representative_partition->meta() : nullptr;
  } else {
    table_meta = &rpd_table->meta();
    total_rows = rpd_table->count_total_rows();
    total_imcus = table_meta->total_imcus.load(std::memory_order_relaxed);
  }
  if (total_rows == 0) {
    path->set_num_output_rows(0.0);
    path->num_output_rows_before_filter = 0.0;
    path->set_cost(0.0);
    path->set_cost_before_filter(0.0);
    path->set_init_cost(0.0);
    path->set_init_once_cost(0.0);
    return false;
  }

  double estimated_rows{0.0};
  double index_cost{0.0};
  // Native REF/EQ_REF iterators reconstruct projected TABLE fields one row at
  // a time. A returned row pays for every projected cell, even when its ART
  // lookup is cheap. Do not price these as rnd_next().
  const size_t projected_cols = table->read_set ? std::max<uint>(1, bitmap_bits_set(table->read_set))
                                                : (table_meta ? std::max<size_t>(1, table_meta->fields.size()) : 1);

  // Consecutive outer keys need not be ordered, even for the primary
  // index. A new IMCU requires positioning and gathering projected cells.
  const bool scattered = path->parameter_tables != 0 && total_imcus > 1;
  const double gather = scattered ? RapidCostConstants::kArtBatchFetchFactor : 1.0;
  const double row_fetch =
      gather * (RapidCostConstants::kVectorCpuPerRow + projected_cols * RapidCostConstants::kVectorDecompCostPerCell);

  if (path->type == AccessPath::EQ_REF) {
    // The cardinality is right -- one row -- but the price was the B-tree price
    // the server assumes. A column store has to rebuild that row from every
    // projected column chunk, and with no ART index on the key there is no
    // lookup at all: it scans the table. Pricing a point lookup as near-free is
    // what lets the hypergraph optimizer drive a nested loop per outer row
    // against a table it should be scanning once.
    estimated_rows = 1.0;
    if (index != nullptr) {
      constexpr double kArtProbeCost{0.001};
      index_cost = (scattered ? RapidCostConstants::kArtRangeSetupCost : kArtProbeCost) + row_fetch;
    } else {
      index_cost = static_cast<double>(total_rows) * RapidCostConstants::kVectorCpuPerRow;
    }
  } else if (path->type == AccessPath::REF) {
    // An equality range binds a prefix, not necessarily the first column
    // alone. Prefer a measured joint prefix over multiplying marginal NDVs.
    const uint parts = path->ref().ref->key_parts;
    estimated_rows = total_rows;
    if (key_info && parts && parts <= key_info->actual_key_parts) {
      ColumnEstimate column;
      if (parts > 1 && key_info->has_records_per_key(parts - 1)) {
        estimated_rows = key_info->records_per_key(parts - 1);
      } else if (PlanningStatistics::Column(thd, key_info->key_part[0].field, &column) &&
                 column.non_null_distinct_values > 0) {
        estimated_rows = total_rows / column.non_null_distinct_values;
      } else if (key_info->has_records_per_key(0)) {
        estimated_rows = key_info->records_per_key(0);
      }
    }
    estimated_rows =
        std::max(1.0, std::min(estimated_rows, total_rows * RapidCostConstants::kIndexLookupMaxSelectivity));
    double art_range_cost =
        RapidCostConstants::kArtRangeSetupCost + estimated_rows * RapidCostConstants::kArtRangePerRow;
    // Scattered REF probes stage the extra matches in a gather window
    // before copying them to the join output. Charge that write by fanout
    // and projected width, independently of ART traversal and decoding.
    double row_fetch_cost = estimated_rows * row_fetch;
    if (index && scattered && estimated_rows > 1.0) {
      const double bytes = Utils::projected_column_layout(table).row_bytes;
      row_fetch_cost += (estimated_rows - 1.0) *
                        (RapidCostConstants::kMemoryWritePerRow + bytes * RapidCostConstants::kHashBuildCopyPerByte);
    }
    index_cost = index != nullptr
                     ? art_range_cost + row_fetch_cost
                     : static_cast<double>(total_rows) * RapidCostConstants::kVectorCpuPerRow + row_fetch_cost;
  } else {  // INDEX_SCAN / INDEX_RANGE_SCAN
    double selectivity{1.0};
    if (path->type == AccessPath::INDEX_RANGE_SCAN) {
      const double range_rows = path->num_output_rows();
      if (range_rows >= 0.0) selectivity = std::min(1.0, range_rows / static_cast<double>(total_rows));
    }
    estimated_rows = total_rows * selectivity;

    if (index && selectivity < RapidCostConstants::kArtScanSelectivityThreshold) {
      double art_scan_cost = estimated_rows * RapidCostConstants::kArtScanPerRow;
      double batch_fetch_cost =
          estimated_rows * RapidCostConstants::kVectorCpuPerRow * RapidCostConstants::kArtBatchFetchFactor;
      index_cost = art_scan_cost + batch_fetch_cost;
    } else {
      double imcu_skip_ratio = 1.0 - selectivity;
      imcu_skip_ratio *= RapidCostConstants::kIndexScanImcuSkipDamping;

      const size_t effective_imcus = static_cast<size_t>(total_imcus * (1.0 - imcu_skip_ratio));
      const double imcu_read_cost = effective_imcus * RapidCostConstants::kImcuReadCost;
      const double decomp_cost = estimated_rows * projected_cols * RapidCostConstants::kVectorDecompCostPerCell;
      const double null_check_cost = estimated_rows * RapidCostConstants::kNullBitmapCheckCost;
      // Producing row ids in key order is work the sequential scan does not do, so a full index
      // scan must come out dearer than the column scan that returns the same rows. The optimizer
      // can still choose it when its ordering saves a sort -- it just has to pay for it.
      const double art_walk_cost = index ? estimated_rows * RapidCostConstants::kVectorCpuPerRow : 0.0;
      index_cost = imcu_read_cost + decomp_cost + null_check_cost + art_walk_cost;
    }
  }
  path->set_cost_before_filter(index_cost);
  // Residual predicates on a lookup run on every candidate in the range,
  // including rows rejected before the join emits a match.
  if (path->type == AccessPath::REF || path->type == AccessPath::EQ_REF) {
    for (int predicate : BitsSetIn(path->filter_predicates)) {
      if (static_cast<unsigned>(predicate) >= graph.num_where_predicates) break;
      index_cost += estimated_rows * RapidCostConstants::kJoinPredicatePerRow;
    }
  }
  path->set_cost(index_cost);
  path->set_init_cost(0.0);
  path->set_init_once_cost(0.0);
  return false;
}

bool ModifyFilterCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                      ShannonBase::Rapid_execution_context *rapid_ctx) {
  auto &f = path->filter();
  double child_rows = f.child->num_output_rows();
  double child_cost = f.child->cost();

  double filter_cost = child_rows * RapidCostConstants::kVectorCpuPerRow;
  if (auto *estimator = RapidCostEstimator()) {
    CostInputs inputs;
    inputs.rows = child_rows;
    inputs.per_row_cost = RapidCostConstants::kVectorCpuPerRow;
    const double estimated = estimator->cost(CostEstimator::Type::FILTER, inputs);
    if (std::isfinite(estimated) && estimated >= 0) filter_cost = estimated;
  }

  // NOTE: intentionally not calling path->set_num_output_rows() here. The
  // hypergraph optimizer requires every candidate AccessPath for the same
  // (node set, ordering) to agree on output cardinality -- only cost may
  // differ. Two equivalent FILTER paths can have children with different row
  // counts (e.g. filter-over-table-scan vs filter-over-index-range-scan that
  // already applied part of the predicate); recomputing rows here as
  // child_rows * selectivity then yields different values and trips the
  // "Inconsistent row counts for different AccessPath objects" assertion in
  // CostingReceiver::ProposeAccessPath(). Keep the core optimizer's
  // cardinality; only adjust cost.
  const double materialize_cost = std::max(0.0, path->init_once_cost() - f.child->init_once_cost());

  path->set_init_cost(f.child->init_cost() + materialize_cost);
  path->set_cost(child_cost + filter_cost + materialize_cost);
  path->set_cost_before_filter(path->cost());
  path->set_init_once_cost(f.child->init_once_cost() + materialize_cost);
  return false;
}

RpdCostEstimator::ColumnarJoinCostEstimator RpdCostEstimator::ColumnarJoinCostEstimator::estimate(
    double build_rows, double probe_rows, double projected_width, double key_width, bool direct_key) {
  if (!std::isfinite(build_rows) || !std::isfinite(probe_rows) || !std::isfinite(projected_width) ||
      !std::isfinite(key_width) || build_rows < 0 || probe_rows < 0 || projected_width < 0 || key_width < 0)
    return {};

  using Join = Executor::VectorizedHashJoinIterator;
  const double width = std::max(1.0, projected_width);
  const double arena = direct_key ? 0 : key_width + sizeof(uint32_t);
  const double buckets =
      Join::PreferredBucketBytes(static_cast<size_t>(std::min<double>(UINT32_MAX, std::ceil(build_rows))));
  const double resident = build_rows * (width + Join::SlotBytes() + arena) + buckets;
  const double staging = Join::ParallelRowOverhead(direct_key) + (direct_key ? 0 : width + arena);
  return {build_rows * width, (build_rows + probe_rows) * key_width, resident, buckets,
          resident + build_rows * staging};
}

namespace {
bool DirectJoinKeys(const RelationalExpression *expr) {
  if (!expr || expr->equijoin_conditions.empty() || expr->equijoin_conditions.size() > Executor::kMaxDirectJoinKeyParts)
    return false;
  size_t width = 0;
  for (auto *eq : expr->equijoin_conditions) {
    if (!Utils::is_simple_equijoin(eq)) return false;
    auto *left = down_cast<Item_field *>(eq->get_arg(0)->real_item())->field;
    auto *right = down_cast<Item_field *>(eq->get_arg(1)->real_item())->field;
    Executor::DirectJoinKeyPart part;
    if (!Executor::DirectJoinKeyFieldsCompatible(left, right) || !Executor::BuildDirectJoinKeyPart(left, &part))
      return false;
    width += part.width;
  }
  return width <= sizeof(uint64_t);
}

bool BatchScan(const AccessPath *source) {
  while (source && source->type == AccessPath::FILTER) source = source->filter().child;
  if (!source || source->type != AccessPath::TABLE_SCAN || source->parameter_tables) return false;
  TABLE *table = source->table_scan().table;
  return table && !table->part_info && Executor::CanBatchRecords(table);
}

struct HashSpillEstimate {
  bool blocking{false};
  double io_cost{0};
  bool parallel_fits{false};
};

double ProjectedJoinWidth(AccessPath *input, bool *numeric = nullptr) {
  const auto layout = Utils::projected_input_layout(input);
  if (numeric != nullptr) *numeric &= layout.numeric_only;
  return layout.row_width;
}

double JoinKeyWidth(const RelationalExpression *expr) {
  double width{0};
  if (expr == nullptr) return width;
  for (const auto *condition : expr->equijoin_conditions) {
    // The executor's direct integer key is a type tag plus int64. Other
    // numeric comparators have bounded encodings (including decimal).
    width += condition->compare_type() == INT_RESULT ? 9.0 : 80.0;
  }
  return width;
}

HashSpillEstimate EstimateHashSpillBytes(THD *thd, double build_rows, double build_width, double probe_rows,
                                         double probe_width, double output_rows, double key_width,
                                         bool direct_key = false, bool unique_build = false) {
  const bool columnar = key_width >= 0;
  // Include retained hash metadata, not just the record image. Price the build
  // against what execution can actually grant it: the build keeps three
  // quarters of the grant (hash_join_iterator) and the grant grows up to the
  // per-query limit. Both come from the configured pool limits, so plan choice
  // stays deterministic and independent of live occupancy.
  const size_t requested = Utils::hash_join_memory_budget(thd);
  const auto limits = ShannonBase::ResMgmt::system_memory_limits();
  const bool pinned_budget = DBUG_EVALUATE_IF("rapid_operator_budget_floor", true, false) ||
                             DBUG_EVALUATE_IF("rapid_operator_tiny_budget", true, false);
  const size_t planning_grant =
      pinned_budget
          ? std::min<size_t>(std::max<size_t>(requested, RapidCostConstants::kMinHashJoinMemoryGrant), limits.operation)
          : std::max<size_t>(requested, limits.query);
  const size_t build_budget = planning_grant - planning_grant / RapidCostConstants::kHashJoinBuildGrantDivisor;
  const auto work =
      RpdCostEstimator::ColumnarJoinCostEstimator::estimate(build_rows, probe_rows, build_width, key_width, direct_key);
  const double retained =
      columnar ? work.retained_bytes : build_rows * (build_width + RapidCostConstants::kHashEntryOverheadBytes);
  if (retained <= build_budget) {
    const double parallel_bytes =
        direct_key && unique_build
            ? retained + build_rows * Executor::VectorizedHashJoinIterator::ParallelRowOverhead(true, true)
            : work.parallel_build_bytes;
    return {false, 0, columnar && parallel_bytes <= build_budget};
  }
  // Ordered spill writes and reads both inputs and the materialized output.
  // Temporary files are uncompressed disk I/O, not compressed IMCS reads. Recursive
  // repartitioning and skew can add passes beyond this baseline estimate.
  const double bytes =
      build_rows * build_width + probe_rows * probe_width +
      std::max(0.0, output_rows) * (build_width + probe_width + RapidCostConstants::kSpillOutputRowExtraBytes);
  const double io_cost = RapidCostConstants::kSpillWriteReadPasses * bytes / RapidCostConstants::kIoBlockBytes *
                         MySQLCostConstants::IO_BLOCK_READ;
  return {true, io_cost};
}

HashSpillEstimate EstimateHashSpill(THD *thd, AccessPath *build, AccessPath *probe, double output_rows,
                                    double key_width = -1) {
  return EstimateHashSpillBytes(thd, std::max(0.0, build->num_output_rows()), ProjectedJoinWidth(build),
                                std::max(0.0, probe->num_output_rows()), ProjectedJoinWidth(probe), output_rows,
                                key_width);
}
}  // namespace

// Without an index or histogram the server may price an equality as
// matching a tenth of the Cartesian product. Use IMCS distinct counts
// for the physical work only. Keep the logical rows shared by equivalent
// hypergraph alternatives unchanged.
double SelectivityEstimator::UnindexedHashRows(THD *thd, const AccessPath *path, double rows) {
  if (!path || path->type != AccessPath::HASH_JOIN || !(rows > 0)) return rows;
  const auto &join = path->hash_join();
  const auto *expr = join.join_predicate ? join.join_predicate->expr : nullptr;
  if (!expr || expr->type != RelationalExpression::INNER_JOIN) return rows;

  double domain = 0;
  for (auto *eq : expr->equijoin_conditions) {
    if (eq->functype() != Item_func::EQ_FUNC) continue;

    Item *a = eq->get_arg(0)->real_item();
    Item *b = eq->get_arg(1)->real_item();
    if (a->type() != Item::FIELD_ITEM || b->type() != Item::FIELD_ITEM) continue;

    Field *left = down_cast<Item_field *>(a)->field;
    Field *right = down_cast<Item_field *>(b)->field;
    if (!left || !right || left->table == right->table || !left->eq_def(right) || !left->part_of_key.is_clear_all() ||
        !right->part_of_key.is_clear_all() || left->table->find_histogram(left->field_index()) ||
        right->table->find_histogram(right->field_index()))
      continue;

    ColumnEstimate l, r;
    if (PlanningStatistics::Column(thd, left, &l) && PlanningStatistics::Column(thd, right, &r))
      domain = std::max({domain, l.non_null_distinct_values, r.non_null_distinct_values});
  }
  if (domain <= 1) return rows;
  const double outer = UnindexedHashRows(thd, join.outer, join.outer->num_output_rows());
  const double inner = UnindexedHashRows(thd, join.inner, join.inner->num_output_rows());
  if (!(outer > 0 && inner > 0)) return rows;
  return std::min(rows, std::max(1.0, outer * inner / domain));
}

bool ModifyHashJoinCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                        ShannonBase::Rapid_execution_context *rapid_ctx) {
  auto &hj = path->hash_join();

  // Hash input work sees the same composite-key correction as an
  // indexed lookup over this child. Leave logical cardinalities alone.
  const double outer_rows =
      SelectivityEstimator::UnindexedHashRows(thd, hj.outer, SelectivityEstimator::estimate_output_rows(thd, hj.outer));
  const double inner_rows =
      SelectivityEstimator::UnindexedHashRows(thd, hj.inner, SelectivityEstimator::estimate_output_rows(thd, hj.inner));
  double outer_cost = hj.outer->cost();
  double inner_cost = hj.inner->cost();
  if (!std::isfinite(inner_rows) || !std::isfinite(outer_rows) || inner_rows < 0 || outer_rows < 0 ||
      inner_rows >= static_cast<double>(HA_POS_ERROR) || outer_rows >= static_cast<double>(HA_POS_ERROR))
    return false;

  // The server owns logical cardinality. Cost the actual build/probe roles
  // and its output estimate; many-to-many output is not bounded by either input.
  // Composite unique-key refinement is applied to the costing copy only so the
  // stored AccessPath cardinality stays consistent across candidate paths.
  const RelationalExpression *hj_expr = hj.join_predicate ? hj.join_predicate->expr : nullptr;
  double output_rows =
      SelectivityEstimator::UnindexedHashRows(thd, path, SelectivityEstimator::estimate_hash_join_rows(thd, path));
  // Carry the corrected probe volume through a unique build, preserving
  // this edge's selectivity. Leave the hypergraph cardinality unchanged.
  const double logical_probe = hj.outer->num_output_rows();
  if (logical_probe > 0 && outer_rows > logical_probe && output_rows == path->num_output_rows() && output_rows > 0 &&
      output_rows <= logical_probe && BindsBuildPrimaryKey(path)) {
    output_rows *= outer_rows / logical_probe;
    if (thd->opt_trace.is_started()) {
      Opt_trace_object trace(&thd->opt_trace);
      trace.add_alnum("decision", "rapid_hash_probe_correction")
          .add("logical_probe", logical_probe)
          .add("costed_probe", outer_rows)
          .add("costed_output", output_rows);
    }
  }
  if (!std::isfinite(output_rows) || output_rows < 0) return false;

  const bool build_side_is_a_choice = hj_expr != nullptr && (hj_expr->type == RelationalExpression::INNER_JOIN ||
                                                             hj_expr->type == RelationalExpression::MULTI_INNER_JOIN);
  const auto *estimator = ShannonBase::rapid_cost_estimator();
  const double build_cpu = inner_rows * estimator->memory_factor() * RpdCostEstimator::HASH_BUILD_FACTOR;
  const double probe_cpu = outer_rows * estimator->cpu_factor() * RpdCostEstimator::HASH_PROBE_FACTOR;
  double join_cost =
      build_cpu + probe_cpu + output_rows * estimator->cpu_factor() * RapidCostConstants::kHashJoinOutputPerRow;
  bool numeric{true};
  const double build_width = ProjectedJoinWidth(hj.inner, &numeric);
  const bool string_payload = !numeric;
  ProjectedJoinWidth(hj.outer, &numeric);

  if (hj_expr) {
    for (const auto *condition : hj_expr->equijoin_conditions) {
      const auto type = condition->compare_type();
      if (type != INT_RESULT && type != REAL_RESULT && type != DECIMAL_RESULT) numeric = false;
    }
  }

  bool use_columnar_width = build_side_is_a_choice && numeric && !hj.store_rowids;

  DBUG_EXECUTE_IF("rapid_legacy_join_width_cost", { use_columnar_width = false; });

  const double key_width = use_columnar_width ? JoinKeyWidth(hj_expr) : -1;
  const bool direct_key = use_columnar_width && DirectJoinKeys(hj_expr);
  double build_work_cost = build_cpu;
  if (use_columnar_width) {
    const auto work = RpdCostEstimator::ColumnarJoinCostEstimator::estimate(inner_rows, outer_rows, build_width,
                                                                            key_width, direct_key);
    // Byte costs distinguish narrow/wide candidate builds without changing
    // cardinalities or reconstructing plans. MySQL retains control of legal
    // join orders, hints, dependencies and physical ordering properties.
    const double copy_cost = work.build_copy_bytes * RapidCostConstants::kHashBuildCopyPerByte *
                             ShannonBase::rapid_cost_estimator()->memory_factor();
    const double hash_byte_cost =
        RapidCostConstants::kHashKeyPerByte * ShannonBase::rapid_cost_estimator()->cpu_factor();
    join_cost += copy_cost + work.key_bytes * hash_byte_cost;
    build_work_cost += copy_cost + inner_rows * key_width * hash_byte_cost;
  } else if (build_side_is_a_choice && string_payload) {
    // A row hash table owns the projected row image, including text from
    // earlier joins. Price that copy even when the keys themselves are integers.
    const double copy =
        inner_rows * build_width * RapidCostConstants::kHashBuildCopyPerByte * estimator->memory_factor();
    join_cost += copy;
    build_work_cost += copy;
  }

  const auto spill =
      EstimateHashSpillBytes(thd, inner_rows, build_width, outer_rows, ProjectedJoinWidth(hj.outer), output_rows,
                             key_width, direct_key, direct_key && BindsBuildPrimaryKey(path));
  const unsigned parallel_workers = Executor::Parallel::MaxThreads(thd);
  if (parallel_workers > 1 && use_columnar_width && !spill.blocking) {
    // A dependent lookup cannot supply independent probe morsels. The
    // batch-local probe still pays for serial input and output transport.
    const AccessPath *source = hj.outer;
    while (source->type == AccessPath::HASH_JOIN) source = source->hash_join().outer;

    const double worker_factor = 1.0 + (std::min<unsigned>(parallel_workers, 4) - 1) * 0.5;
    const double probe_work = join_cost - build_work_cost;
    if (spill.parallel_fits && BatchScan(hj.inner)) build_work_cost /= worker_factor;
    join_cost = build_work_cost + (BatchScan(source) ? probe_work / worker_factor : probe_work);
  }

  double total_cost = outer_cost + inner_cost + join_cost + spill.io_cost;
  path->set_cost(total_cost);
  path->set_cost_before_filter(total_cost);
  path->set_init_cost(spill.blocking ? total_cost : hj.outer->init_cost() + inner_cost + build_work_cost);
  // A rescan does not redo the children's once-only work (a materialized
  // input, say). Zero here made every hash join look fully re-run on rescan,
  // so a nested loop over the same inputs won on rescan cost at equal cost.
  path->set_init_once_cost(std::min(path->init_cost(), hj.outer->init_once_cost() + hj.inner->init_once_cost()));
  return false;
}

// The base build/probe/output price ModifyHashJoinCost() charges. A nested
// loop priced as a hash join pays the same base; copy, key-byte and spill
// terms are added by the caller where they apply.
static double VectorizedHashJoinCost(double build_rows, double probe_rows) {
  return ShannonBase::rapid_cost_estimator()->cost(
      CostEstimator::Type::HASH_JOIN,
      CostInputs::Cards(static_cast<ha_rows>(build_rows), static_cast<ha_rows>(probe_rows)));
}

bool Utils::PreferOuterLookupBuild(const AccessPath *outer, const TABLE *table, double outer_rows) {
  if (!outer || !table || outer->type == AccessPath::STREAM || outer->parameter_tables) return false;

  const double inner_rows = RapidTableRowCount(table);
  const double outer_width = projected_input_layout(outer).row_width;
  const double inner_width = projected_column_layout(table).row_bytes;
  return outer_rows > 0 && outer_width > 0 && inner_width > 0 &&
         outer_rows * outer_width * 2 <= inner_rows * inner_width;
}

bool WideningLookupCost(THD *thd, const AccessPath *lookup, double outer_rows, bool build_outer, AccessPath *outer,
                        LookupCosts *costs) {
  if (lookup == nullptr || outer_rows < 0.0) return false;

  TABLE *table{nullptr};
  const Index_lookup *ref{nullptr};
  if (lookup->type == AccessPath::REF) {
    table = lookup->ref().table;
    ref = lookup->ref().ref;
  } else if (lookup->type == AccessPath::EQ_REF) {
    table = lookup->eq_ref().table;
    ref = lookup->eq_ref().ref;
  }
  if (table == nullptr || table->file == nullptr || ref == nullptr) return false;

  auto share = ShannonBase::loaded_tables()->get(table->s->db.str, table->s->table_name.str);
  if (share == nullptr) return false;  // not priceable: keep the lookup

  Imcs::RpdTable *rpd_table = Imcs::Imcs::instance()->get_rpd_table(share->m_tableid);
  if (rpd_table == nullptr) return false;

  // The widened scan reads in rowid order (use_order=false), so it is priced
  // as the plain scan it runs as, not as a walk of the index.
  AccessPath scan;
  scan.type = AccessPath::INDEX_SCAN;
  scan.index_scan().table = table;
  scan.index_scan().idx = ref->key;
  scan.index_scan().use_order = false;
  scan.index_scan().reverse = false;
  const double cost = ShannonBase::rapid_cost_estimator()->cost(thd, rpd_table, &scan);

  const double rows = (table->file->stats.records != HA_POS_ERROR) ? static_cast<double>(table->file->stats.records)
                                                                   : lookup->num_output_rows();
  // Price the widened scan, not the one-row lookup AccessPath. A large
  // build pays the same spill and projected-column copy costs as HASH_JOIN.
  const double build_rows = build_outer ? outer_rows : rows;
  const double probe_rows = build_outer ? rows : outer_rows;
  const double table_width = Utils::projected_column_layout(table).row_bytes;
  const double outer_width = outer ? ProjectedJoinWidth(outer) : 0;
  const double build_width = build_outer ? outer_width : table_width;
  const double probe_width = build_outer ? table_width : outer_width;
  const double key_width = ref->key_length;
  const auto *field = Executor::detail::ParallelLookupKey(table, ref);
  const bool direct_key = field && !field->is_unsigned();
  const auto work =
      RpdCostEstimator::ColumnarJoinCostEstimator::estimate(build_rows, probe_rows, build_width, key_width, direct_key);
  const double copy = work.build_copy_bytes * RapidCostConstants::kHashBuildCopyPerByte *
                      ShannonBase::rapid_cost_estimator()->memory_factor();
  const auto spill =
      EstimateHashSpillBytes(thd, build_rows, build_width, probe_rows, probe_width,
                             outer_rows * std::max(1.0, lookup->num_output_rows()), key_width, direct_key);
  const double widened =
      cost + copy + spill.io_cost +
      (build_outer ? VectorizedHashJoinCost(outer_rows, rows) : VectorizedHashJoinCost(rows, outer_rows));
  const double probed = outer_rows * (lookup->cost() + RapidCostConstants::kIndexLookupFixedOverhead);
  if (costs) *costs = {probed, widened, spill.io_cost, rows};
  // Repeating a dependent lookup once per outer row pays scattered index probes every time; widening turns that into
  // one sequential inner scan and a resident hash build, which wins only when the probe count is high  enough and the
  // inner rows fit in memory. A spilling build is much dearer than the block-based spill estimate prices it, so keep
  // the lookup unless the build is estimated to stay resident and the widened plan is cheaper.
  const bool widen = spill.io_cost == 0.0 && widened <= probed;
  if (thd != nullptr && thd->opt_trace.is_started()) {
    Opt_trace_object trace(&thd->opt_trace);
    trace.add_alnum("decision", "rapid_widen_lookup")
        .add_utf8("table", table->s->table_name.str)
        .add("outer_rows", outer_rows)
        .add("table_rows", rows)
        .add("lookup_cost", lookup->cost())
        .add("retained_bytes", work.retained_bytes)
        .add("parallel_build_bytes", work.parallel_build_bytes)
        .add("spill_cost", spill.io_cost)
        .add("widened", widened)
        .add("probed", probed)
        .add("do_widen", widen);
  }
  return widen;
}

bool ModifyNestedLoopJoinCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                              ShannonBase::Rapid_execution_context *rapid_ctx) {
  if (path->type != AccessPath::NESTED_LOOP_JOIN) return false;
  auto &nlj = path->nested_loop_join();

  double outer_rows = nlj.outer->num_output_rows();
  double inner_rows = nlj.inner->num_output_rows();
  double outer_cost = nlj.outer->cost();
  double inner_cost = nlj.inner->cost();

  // A convertible nested loop runs as a hash join building on its inner when
  // its island is vectorized, and as this nested loop when the island is left
  // native. The plan must survive either, so it is charged the dearer of the
  // two below. A REF/EQ_REF inner is charged as its lookup loop: widening it
  // (WideningLookupCost) is the translator's to take, and the hash join it
  // would become is proposed and priced by MySQL on its own.
  const bool inner_is_lookup = nlj.inner->type == AccessPath::REF || nlj.inner->type == AccessPath::EQ_REF;
  const AccessPath *inner_lookup = nlj.inner;
  while (inner_lookup != nullptr && inner_lookup->type == AccessPath::FILTER)
    inner_lookup = inner_lookup->filter().child;

  const bool convertible = Utils::can_convert_to_hash_join(path, graph);

  table_map outer_tables = Utils::get_tablescovered(nlj.outer);
  bool is_lateral = Utils::has_correlation(nlj.inner, graph, outer_tables);
  // MySQL's "re-driven per outer row" bit: set when a join condition is pushed
  // into an inner index lookup referring to a table not joined here. Such an inner cannot be built once.
  const bool inner_parameterized = (nlj.inner->parameter_tables != 0) || (path->parameter_tables != 0);

  const bool inner_lookup_is_ref =
      inner_lookup != nullptr && (inner_lookup->type == AccessPath::REF || inner_lookup->type == AccessPath::EQ_REF);
  // Charge the same number of random probes during enumeration and lowering.
  // Keep the correction local to costing, as required by the hypergraph.
  if (inner_lookup_is_ref) outer_rows = SelectivityEstimator::estimate_output_rows(thd, nlj.outer);

  TABLE *lookup_table{nullptr};
  if (inner_lookup != nullptr) {
    if (inner_lookup->type == AccessPath::REF)
      lookup_table = inner_lookup->ref().table;
    else if (inner_lookup->type == AccessPath::EQ_REF)
      lookup_table = inner_lookup->eq_ref().table;
  }

  const bool build_outer =
      nlj.join_type == JoinType::INNER && Utils::PreferOuterLookupBuild(nlj.outer, lookup_table, outer_rows);
  // Compare the lookup loop with the build+probe cost of a hash join using the
  // actual table size and outer row estimate. A cost win alone is not always
  // enough to reject the lookup: the row-count thresholds below still apply.
  const bool hash_build_wins = inner_lookup_is_ref &&
                               Utils::can_convert_to_hash_join(path, graph, /*allow_filtered_lookup=*/true) &&
                               WideningLookupCost(thd, inner_lookup, outer_rows, build_outer, nlj.outer);
  const bool outer_is_hash_join = nlj.outer != nullptr && nlj.outer->type == AccessPath::HASH_JOIN;
  const bool direct_lookup = nlj.inner == inner_lookup;

  const double lookup_table_rows = RapidTableRowCount(lookup_table);
  const bool inner_table_is_small = lookup_table_rows > 0.0 && lookup_table_rows <= outer_rows * 0.25;
  bool query_has_semi_or_anti{false};
  for (const auto &edge : graph.edges) {
    if (edge.expr != nullptr &&
        (edge.expr->type == RelationalExpression::SEMIJOIN || edge.expr->type == RelationalExpression::ANTIJOIN)) {
      query_has_semi_or_anti = true;
      break;
    }
  }

  const bool build_dominated = lookup_table_rows > 0.0 && outer_rows > 0.0 && lookup_table_rows > outer_rows * 16.0;
  const bool anti_semi_hash_wins = hash_build_wins || build_dominated;
  const bool reject_anti_semi =
      inner_lookup_is_ref && Utils::can_convert_to_hash_join(path, graph, /*allow_filtered_lookup=*/true) &&
      anti_semi_hash_wins &&
      ((nlj.join_type == JoinType::ANTI && outer_rows > RapidCostConstants::kMaxAntiJoinIndexLookups) ||
       (nlj.join_type == JoinType::SEMI && outer_is_hash_join &&
        outer_rows > RapidCostConstants::kMaxNestedLoopIndexLookups));
  const bool reject_inner = hash_build_wins && nlj.join_type == JoinType::INNER && !query_has_semi_or_anti &&
                            direct_lookup && inner_table_is_small &&
                            outer_rows > RapidCostConstants::kMaxNestedLoopIndexLookups;
  const bool reject_indexed_join = reject_anti_semi || reject_inner;
  if (reject_indexed_join) {
    if (thd != nullptr && thd->opt_trace.is_started()) {
      Opt_trace_object trace(&thd->opt_trace);
      trace.add_alnum("decision", "rapid_reject_indexed_nested_loop")
          .add_utf8("join_type",
                    nlj.join_type == JoinType::ANTI ? "anti" : (nlj.join_type == JoinType::SEMI ? "semi" : "inner"))
          .add("outer_rows", outer_rows);
    }
    return true;
  }

  const auto outer_profile = PathCost(nlj.outer);
  auto inner_profile = PathCost(nlj.inner);
  if (!outer_profile || !inner_profile) return false;
  if (is_lateral || inner_parameterized) inner_profile->reusable = 0;

  auto *estimator = RapidCostEstimator();
  if (estimator == nullptr) return false;

  CostInputs native_inputs;
  native_inputs.rows = outer_rows;
  native_inputs.operand_startup = outer_profile->startup;
  native_inputs.operand_streaming = outer_profile->streaming();
  native_inputs.operand_reusable = outer_profile->reusable;
  native_inputs.inner_startup = inner_profile->startup;
  native_inputs.inner_streaming = inner_profile->streaming();
  // Match the per-probe setup charged by WideningLookupCost.
  if (inner_lookup_is_ref && inner_lookup->parameter_tables != 0)
    native_inputs.inner_streaming += RapidCostConstants::kIndexLookupFixedOverhead;
  native_inputs.inner_reusable = inner_profile->reusable;
  double native_startup{0}, native_reusable{0};
  const double native_total =
      estimator->cost(CostEstimator::Type::NESTED_LOOP_JOIN, native_inputs, &native_startup, &native_reusable);
  if (!std::isfinite(native_total) || native_total < 0) return false;

  const RelationalExpression *nlj_expr = nlj.join_predicate ? nlj.join_predicate->expr : nullptr;
  const double refined_output_rows =
      SelectivityEstimator::estimate_composite_join_rows(thd, nlj_expr, nlj.outer, nlj.inner, path->num_output_rows());
  const auto spill = (convertible && !inner_is_lookup && !is_lateral && !inner_parameterized)
                         ? EstimateHashSpill(thd, nlj.inner, nlj.outer, refined_output_rows)
                         : HashSpillEstimate{};
  double nlj_cost = native_total;
  // Even when the inner build is reusable, a loop over scans must
  // evaluate its join condition once per candidate pair.
  if (convertible && !inner_lookup_is_ref && !is_lateral && !inner_parameterized && nlj.join_type == JoinType::INNER &&
      inner_rows > 0 && outer_rows > 0) {
    const double comparisons = outer_rows * inner_rows * RapidCostConstants::kJoinPredicatePerRow;
    if (std::isfinite(nlj_cost + comparisons)) nlj_cost += comparisons;
  }
  if (convertible && !inner_is_lookup && !is_lateral && !inner_parameterized)
    nlj_cost =
        std::max(nlj_cost, outer_cost + inner_cost + VectorizedHashJoinCost(inner_rows, outer_rows) + spill.io_cost);

  path->set_cost(nlj_cost);
  path->set_cost_before_filter(nlj_cost);
  // For LATERAL / correlated / parameterized NLJ: init_cost = full cost (inner
  // re-evaluated per outer row). For a regular NLJ the first row needs only the
  // first row of each side, which is what the cartesian branch above charges
  // too. Clamped so init_once_cost <= init_cost <= cost keeps holding
  // (FindBestQueryPlanInner asserts it).
  const double nlj_init = (is_lateral || inner_parameterized || spill.blocking)
                              ? nlj_cost
                              : std::min(nlj_cost, nlj.outer->init_cost() + nlj.inner->init_cost());
  path->set_init_cost(nlj_init);
  path->set_init_once_cost(std::min(nlj_init, native_reusable));
  return false;
}

bool ModifyAggregateCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                         ShannonBase::Rapid_execution_context *rapid_ctx) {
  auto &agg = path->aggregate();
  if (agg.olap == CUBE_TYPE) {
    ::SetSecondaryEngineOffloadFailedReason(thd, "GROUP BY CUBE is not supported in the secondary engine", false);
    return true;
  }

  // Group cardinality comes from resolved IMCS NDVs, for single and composite keys.
  if (thd != nullptr && graph.join() != nullptr && agg.olap == UNSPECIFIED_OLAP_TYPE) RefineGroupRows(thd, graph, path);
  if (thd != nullptr && thd->is_error()) return true;

  // The sort the optimizer adds for grouping skips the cost hook and keeps
  // MySQL's row-store price, which pushed plans onto ordered index lookups.
  if (agg.child->type == AccessPath::SORT) ModifySortCost(thd, graph, agg.child, rapid_ctx);

  double child_rows = agg.child->num_output_rows();
  double child_cost = agg.child->cost();
  double agg_cost = child_rows * RapidCostConstants::kVectorCpuPerRow * 2.0;
  if (auto *estimator = RapidCostEstimator()) {
    CostInputs inputs;
    inputs.rows = child_rows;
    inputs.per_row_cost = RapidCostConstants::kVectorCpuPerRow;
    const double estimated = estimator->cost(CostEstimator::Type::AGGREGATE, inputs);
    if (std::isfinite(estimated) && estimated >= 0) agg_cost = estimated;
  }

  // Sorting the outer input may elide a grouping sort, but it also makes
  // the lookup loop the immediate child of a scalar aggregate. LocalAgg
  // then requests records instead of batches. Charge that boundary once,
  // even if several expressions require it.
  if (agg.child->type == AccessPath::NESTED_LOOP_JOIN && graph.join() && graph.join()->query_block && child_rows > 0 &&
      std::isfinite(child_rows)) {
    const auto &loop = agg.child->nested_loop_join();
    if (loop.join_type == JoinType::INNER && loop.outer->type == AccessPath::SORT &&
        loop.inner->type == AccessPath::EQ_REF) {
      for (Item *item : graph.join()->query_block->fields) {
        if (!item || item->real_item()->type() != Item::SUM_FUNC_ITEM) continue;

        auto *sum = down_cast<Item_sum *>(item->real_item());
        if (sum->m_is_window_function || sum->has_with_distinct() || sum->arg_count != 1 ||
            (sum->sum_func() != Item_sum::SUM_FUNC && sum->sum_func() != Item_sum::AVG_FUNC) ||
            sum->get_arg(0)->real_item()->type() == Item::FIELD_ITEM || Executor::VectorizableAggregateValueExpr(sum))
          continue;

        const double bytes = Utils::projected_input_layout(agg.child).row_width;
        const double conversion =
            child_rows * (RapidCostConstants::kMemoryWritePerRow + bytes * RapidCostConstants::kHashBuildCopyPerByte);
        agg_cost += conversion;
        if (thd && thd->opt_trace.is_started()) {
          Opt_trace_object trace(&thd->opt_trace);
          trace.add_alnum("decision", "rapid_aggregate_row_conversion")
              .add("rows", child_rows)
              .add("row_bytes", bytes)
              .add("cost", conversion);
        }
        break;
      }
    }
  }

  path->set_cost(child_cost + agg_cost);
  path->set_init_cost(child_cost);
  return false;
}

bool ModifySortCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                    ShannonBase::Rapid_execution_context *rapid_ctx) {
  auto &s = path->sort();
  if (thd != nullptr && s.remove_duplicates && s.child != nullptr && s.child->num_output_rows() > 0 &&
      s.order != nullptr && s.limit == HA_POS_ERROR) {
    RefineGroupRows(thd, graph, path);
  }

  if (thd != nullptr && thd->is_error()) return true;
  double child_rows = s.child->num_output_rows();
  double child_cost = s.child->cost();

  const auto child = PathCost(s.child);
  if (!child) return false;

  const double retained = s.limit == HA_POS_ERROR ? child_rows : static_cast<double>(s.limit);
  auto *estimator = RapidCostEstimator();
  if (estimator == nullptr) return false;

  CostInputs inputs;
  inputs.rows = child_rows;
  inputs.retained_rows = retained;
  inputs.per_row_cost = RapidCostConstants::kVectorCpuPerRow;
  inputs.operand_startup = child_cost;
  inputs.operand_streaming = 0.0;
  inputs.operand_reusable = child->reusable;
  double startup{0}, reusable{0};
  const double total = estimator->cost(CostEstimator::Type::SORT, inputs, &startup, &reusable);
  if (!std::isfinite(total) || total < 0) return false;

  SetPathCost(path, total, startup, reusable);
  return false;
}

bool ModifyRemoveDuplicatesCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                                ShannonBase::Rapid_execution_context *rapid_ctx) {
  auto &dedup = path->remove_duplicates();
  if (thd != nullptr && graph.join() != nullptr && graph.join()->select_distinct && dedup.group_items_size > 0 &&
      dedup.child != nullptr && dedup.child->num_output_rows() > 0) {
    RefineGroupRows(thd, graph, path);
  }

  if (thd != nullptr && thd->is_error()) return true;
  return false;
}

bool ModifyLimitCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                     ShannonBase::Rapid_execution_context *rapid_ctx) {
  auto &lo = path->limit_offset();
  double child_rows = lo.child->num_output_rows();

  const auto child = PathCost(lo.child);
  if (!child) return false;

  auto *estimator = RapidCostEstimator();
  if (estimator == nullptr) return false;

  CostInputs inputs;
  inputs.rows = child_rows;
  inputs.limit = static_cast<double>(lo.limit);
  inputs.offset = static_cast<double>(lo.offset);
  inputs.flag = lo.count_all_rows;
  inputs.operand_startup = child->startup;
  inputs.operand_streaming = child->streaming();
  inputs.operand_reusable = child->reusable;

  double startup{0}, reusable{0};
  const double total = estimator->cost(CostEstimator::Type::LIMIT, inputs, &startup, &reusable);
  if (!std::isfinite(total) || total < 0) return false;

  SetPathCost(path, total, startup, reusable);
  return false;
}

bool ModifyMaterializeCost(THD *thd, const JoinHypergraph &graph, AccessPath *path,
                           ShannonBase::Rapid_execution_context *rapid_ctx) {
  auto &mat = path->materialize();
  double child_rows{0};
  double child_cost{0};
  for (auto &op : mat.param->m_operands) {
    if (op.subquery_path) {
      const double rows = op.subquery_path->num_output_rows();
      const auto input = PathCost(op.subquery_path);
      // One unknown operand must not become a plausible total after adding a
      // known operand. Retain the incoming estimate until all work is known.
      if (!input || !std::isfinite(rows) || rows < 0) return false;

      child_rows += rows;
      child_cost += input->total;
    }
  }

  if (!std::isfinite(child_rows) || !std::isfinite(child_cost)) return false;

  double write_cost = child_rows * RapidCostConstants::kHashBuildPerRow;
  // Filling/deduplicating consumes every input row; rescanning consumes only
  // the materialized output. Do not infer a new logical cardinality for a
  // different physical alternative.
  const double output_rows = path->num_output_rows();
  const double scan_rows =
      std::isfinite(output_rows) && output_rows >= 0 && output_rows <= child_rows ? output_rows : child_rows;
  double scan_cost = scan_rows * RapidCostConstants::kVectorCpuPerRow;
  // Producing the subquery and filling the temp table (build_cost) must happen
  // before the first row and is paid once; only the temp-table scan repeats on a
  // re-init. Keep the triple consistent -- init_once_cost <= init_cost <= cost,
  // asserted by FindBestQueryPlanInner -- and meaningful for callers such as
  // ModifyNestedLoopJoinCost that read rescan_cost() == cost - init_once_cost.
  // A parameterized (lateral) materialize is rebuilt per outer row, so none of
  // the build is recoverable across scans.
  const bool rematerialize_per_scan = mat.param->rematerialize || path->parameter_tables != 0;
  auto *estimator = RapidCostEstimator();
  if (estimator == nullptr) return false;

  CostInputs inputs;
  inputs.input_cost = child_cost;
  inputs.write_cost = write_cost;
  inputs.scan_cost = scan_cost;
  inputs.flag = rematerialize_per_scan;

  double startup{0}, reusable{0};
  const double total = estimator->cost(CostEstimator::Type::MATERIALIZE, inputs, &startup, &reusable);
  if (!std::isfinite(total) || total < 0) return false;

  SetPathCost(path, total, startup, reusable);
  return false;
}
}  // namespace Optimizer
}  // namespace ShannonBase

namespace ShannonBase {
namespace {
Optimizer::CostEstimator *g_rapid_cost_estimator{nullptr};
}  // namespace

Optimizer::CostEstimator *rapid_cost_estimator() noexcept { return g_rapid_cost_estimator; }
void set_rapid_cost_estimator(Optimizer::CostEstimator *estimator) noexcept { g_rapid_cost_estimator = estimator; }
}  // namespace ShannonBase
