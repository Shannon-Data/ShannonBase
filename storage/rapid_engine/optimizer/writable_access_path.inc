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
#ifndef __SHANNONBASE_WRITABLE_ACCESS_PATH_H__
#define __SHANNONBASE_WRITABLE_ACCESS_PATH_H__

#include "sql/join_optimizer/access_path.h"
#include "storage/rapid_engine/optimizer/optimizer.h"

namespace ShannonBase {
namespace Optimizer {
struct RapidScanParameters {
  Imcs::RpdTable *rpd_table{nullptr};
  bool use_storage_index{false};

  /*
   * Non-owning views into the transient Rapid Plan IR. The Plan stays alive
   * until CreateIteratorFromAccessPath() has cloned/copied these values.
   * Keeping owning STL/unique_ptr members in an object allocated on MEM_ROOT
   * leaks, because MEM_ROOT frees storage without running C++ destructors.
   */
  const Imcs::Predicate *prune_predicate{nullptr};
  const std::vector<uint32_t> *projected_columns{nullptr};

  ha_rows limit{HA_POS_ERROR};
  ha_rows offset{0};

  /*
   * Set when the plan wanted an ordered index scan. The scan then walks the
   * ART index in key order instead of rowid order, which is what makes it
   * able to stand in for one: -1 means an ordinary unordered scan.
   */
  int index_no{-1};
  bool reverse{false};
};

struct RapidAggregateParameters {
  Item *having{nullptr};
  AggregateStrategy strategy{AggregateStrategy::STREAMING};
  ORDER *hash_output_order{nullptr};
  size_t scalar_cache_rows{0};
  bool try_parallel_distinct{false};
  Executor::RuntimeJoinKeySet *key_set{nullptr};
  Field *key_set_group_field{nullptr};
};

struct RapidNestedLoopParameters {
  double sizing_rows{-1.0};
  size_t memory_budget{0};
  bool serial_lookup{false};
  bool inner_single_row{false};
};

struct RapidHashJoinParameters {
  double sizing_rows{-1.0};
  bool preserves_probe_order{false};
  Executor::RuntimeJoinKeySet *key_set{nullptr};
  Field *key_set_capture_field{nullptr};
};

// Join parameters live until the iterator is created. Parents read the
// physical estimate before their children consume those parameters.
// This is the executor's buffer-sizing row estimate, not optimizer cardinality:
// sizing_rows is deliberately never smaller than num_output_rows(). Fall back
// when a vectorized join has not recorded one (default -1.0).
inline double ExecutionSizingRows(const AccessPath *path) {
  const double rows = path->num_output_rows();
  if (!path->vectorized || !path->secondary_engine_data) return rows;

  double sizing_rows{-1.0};
  if (path->type == AccessPath::HASH_JOIN)
    sizing_rows = static_cast<const RapidHashJoinParameters *>(path->secondary_engine_data)->sizing_rows;
  else if (path->type == AccessPath::NESTED_LOOP_JOIN)
    sizing_rows = static_cast<const RapidNestedLoopParameters *>(path->secondary_engine_data)->sizing_rows;
  return sizing_rows > 0.0 ? sizing_rows : rows;
}
}  // namespace Optimizer
}  // namespace ShannonBase
#endif  //__SHANNONBASE_WRITABLE_ACCESS_PATH_H__
