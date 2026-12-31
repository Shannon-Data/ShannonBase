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
#ifndef __SHANNONBASE_JOIN_ACCESS_SELECTION_H__
#define __SHANNONBASE_JOIN_ACCESS_SELECTION_H__

#include "storage/rapid_engine/optimizer/rules/rule.h"

class Field;
class THD;

namespace ShannonBase {
namespace Optimizer {
class JoinAccessSelection final : public Rule {
 public:
  enum class Strategy { Keep, SerialLookup, ParallelLookup, Hash };

  // Costs exclude the common outer input and output. A parallel candidate
  // must also have a safe serial fallback when the governor declines it.
  static Strategy Choose(double baseline, double serial, double parallel, double hash);

  // Return an empty list unless a strict subset determines every group field.
  static std::vector<Item *> ReducedGroupKeys(const LocalAgg &agg, const PlanNode *probe);

  void apply(Plan &root) override;
  std::string name() override { return "JoinAccessSelection"; }

 private:
  static bool MatchesLookup(const JoinPredicate *predicate, Field *outer, Field *inner);
  static void SelectLookup(THD *thd, LocalAgg &agg);
};
}  // namespace Optimizer
}  // namespace ShannonBase
#endif
