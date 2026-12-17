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
#include "storage/rapid_engine/optimizer/rules/cost_refinement.h"
#include <algorithm>
#include <cmath>
#include "sql/item.h"
#include "sql/opt_trace.h"
#include "sql/sql_class.h"
#include "storage/rapid_engine/cost/cost.h"
#include "storage/rapid_engine/cost/planning_statistics.h"
#include "storage/rapid_engine/optimizer/optimizer.h"

namespace ShannonBase {
namespace Optimizer {
std::string CostRefinement::name() { return "CostRefinement"; }

void CostRefinement::apply(Plan &root) { Refine(current_thd, root.get()); }

bool CostRefinement::Refine(THD *thd, PlanNode *node) {
  if (!node) return false;

  bool child_refined{false};
  for (auto &child : node->children) {
    const bool refined = Refine(thd, child.get());
    if (node->children.size() == 1) child_refined = refined;
  }

  bool inner_refined{false};
  if (node->type() == PlanNode::Type::MATERIALIZE_DERIVED) {
    auto *derived = static_cast<MaterializeDerived *>(node);
    for (auto &inner : derived->inner_plans) {
      inner_refined |= Refine(thd, inner.get());
    }
    if (!derived->has_union && derived->inner_plans.size() == 1 && derived->inner_plans[0] &&
        derived->inner_plans[0]->estimated_rows > 0) {
      const auto refined_rows = derived->inner_plans[0]->estimated_rows;
      if (refined_rows != derived->estimated_rows) {
        derived->estimated_rows = refined_rows;
        inner_refined = true;
      }
    }
  } else if (node->type() == PlanNode::Type::MATERIALIZE_CTE) {
    auto *cte = static_cast<MaterializeCTE *>(node);
    for (auto &inner : cte->inner_plans) {
      inner_refined |= Refine(thd, inner.get());
    }
  }

  if (node->children.empty() || !node->children[0]) return inner_refined;

  if (node->type() != PlanNode::Type::LOCAL_AGGREGATE) {
    if (!child_refined && !inner_refined) return false;
    if (node->type() == PlanNode::Type::STREAM && node->children[0]) {
      node->estimated_rows = node->children[0]->estimated_rows;
      return true;
    }

    if (node->type() == PlanNode::Type::SORT) {
      auto *sort = static_cast<Sort *>(node);
      if (sort->remove_duplicates) {
        if (sort->order == nullptr || !sort->children[0] || sort->children[0]->estimated_rows == 0) return false;
        std::vector<Item *> keys;
        for (ORDER *order = sort->order; order != nullptr; order = order->next) {
          if (order->item == nullptr || *order->item == nullptr) return false;
          keys.push_back(*order->item);
        }
        double groups{0.0};
        if (!PlanningStatistics::Groups(thd, keys, sort->children[0]->estimated_rows, &groups) ||
            !std::isfinite(groups))
          return false;
        const auto refined_rows =
            static_cast<ha_rows>(std::ceil(std::min(groups, static_cast<double>(sort->children[0]->estimated_rows))));
        if (refined_rows == sort->estimated_rows) return inner_refined;
        sort->estimated_rows = refined_rows;
        return true;
      }
      if (!child_refined) return inner_refined;
      node->estimated_rows = std::min(node->children[0]->estimated_rows, sort->limit);
      return true;
    }
    return inner_refined;
  }

  auto *aggregate = static_cast<LocalAgg *>(node);
  const auto *child = aggregate->children[0].get();
  double input_rows = child->estimated_rows;
  if (input_rows == HA_POS_ERROR || input_rows == 0) {
    input_rows = child->original_path ? child->original_path->num_output_rows() : -1;
  }

  if (!std::isfinite(input_rows) || input_rows < 0) return false;

  double groups{0.0};
  const char *source{nullptr};
  if (aggregate->group_by.empty()) {
    groups = 1;
    source = "implicit_global_group";
  } else {
    if (aggregate->olap != olap_type::UNSPECIFIED_OLAP_TYPE ||
        !PlanningStatistics::Groups(thd, aggregate->group_by, input_rows, &groups))
      return false;
    source = aggregate->group_by.size() == 1 ? "imcs_single_column_ndv" : "imcs_ndv_product";
  }

  if (!std::isfinite(groups) || groups >= static_cast<double>(HA_POS_ERROR)) return false;

  const auto previous = aggregate->estimated_rows;
  aggregate->estimated_rows = static_cast<ha_rows>(std::ceil(groups));

  if (thd && thd->opt_trace.is_started()) {
    Opt_trace_object trace(&thd->opt_trace);
    trace.add_alnum("decision", "rapid_cost_refinement");
    trace.add_alnum("source", source)
        .add("previous_groups", previous)
        .add("input_rows", input_rows)
        .add("estimated_groups", groups)
        .add("cost", aggregate->cost);
  }
  return true;
}
}  // namespace Optimizer
}  // namespace ShannonBase
