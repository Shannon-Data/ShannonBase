/* Copyright (c) 2019, 2026, Oracle and/or its affiliates.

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

   Copyright (c) 2023, Shannon Data AI and/or its affiliates.
*/

#include <gtest/gtest.h>
#include <array>
#include <limits>
#include <memory_resource>
#include <string>
#include <utility>
#include "sql-common/my_decimal.h"
#include "storage/rapid_engine/utils/decimal_native.h"

#include "sql/join_optimizer/access_path.h"
#include "sql/join_optimizer/cost_model.h"
#include "sql/join_optimizer/make_join_hypergraph.h"
#include "sql/join_optimizer/materialize_path_parameters.h"
#include "storage/rapid_engine/cost/cost.h"
#include "storage/rapid_engine/executor/iterators/aggregate_iterator.h"
#include "storage/rapid_engine/optimizer/optimizer.h"
#include "storage/rapid_engine/optimizer/rules/cost_refinement.h"
using AggregateOrderEstimator = ShannonBase::Optimizer::RpdCostEstimator::AggregateOrderEstimator;
using ShannonBase::Executor::VectorizedAggregateIterator;

TEST(RapidPackedDecimal, CheckedSubtractionAtBothWidths) {
  const auto check = []<typename T>(T min, T max) {
    for (auto subtract : {+[](T a, T b, T *r) { return SHANNON_SUB_OVERFLOW(a, b, r); },
                          ShannonBase::Arch::sub_overflow<T, T, T>}) {
      T result{0};
      EXPECT_FALSE(subtract(0, 1, &result));
      EXPECT_EQ(T{-1}, result);
      EXPECT_TRUE(subtract(min, 1, &result));
      EXPECT_EQ(max, result);
      EXPECT_TRUE(subtract(max, -1, &result));
      EXPECT_EQ(min, result);
      EXPECT_TRUE(subtract(0, min, &result));
      EXPECT_EQ(min, result);
    }
  };
  check(std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max());
  check(std::numeric_limits<ShannonBase::int128_t>::min(), std::numeric_limits<ShannonBase::int128_t>::max());
}

TEST(RapidPackedDecimal, WideDeclaredPrecisionsPreserveExactScaledSums) {
  for (unsigned precision = 1; precision <= DECIMAL_MAX_PRECISION; ++precision) {
    for (unsigned scale = 0; scale <= precision && scale <= DECIMAL_MAX_SCALE; ++scale) {
      VectorizedAggregateIterator::HashAggregateState sum(std::pmr::get_default_resource());
      my_decimal expected;
      for (int n = 0; n < 32; ++n) {
        std::string text = std::to_string((n * 1777 + 1) % 100000);
        if (text.size() > precision) text.resize(precision);
        if (text.size() <= scale) text.insert(0, scale + 1 - text.size(), '0');
        if (scale != 0) text.insert(text.size() - scale, 1, '.');
        if (n % 3 == 0) text.insert(0, 1, '-');
        my_decimal value, next, actual;
        ASSERT_EQ(E_DEC_OK, str2my_decimal(E_DEC_FATAL_ERROR, text.data(), text.size(), &my_charset_latin1, &value));
        std::array<uchar, 64> packed{};
        ASSERT_EQ(E_DEC_OK, my_decimal2binary(E_DEC_FATAL_ERROR, &value, packed.data(), precision, scale));
        __int128 scaled;
        ASSERT_TRUE(ShannonBase::Utils::Decimal::DecodePackedToScaled(packed.data(), decimal_bin_size(precision, scale),
                                                               precision, scale, &scaled));
        ASSERT_FALSE(sum.AddDecimalScaled(scaled, scale));
        ASSERT_EQ(E_DEC_OK, my_decimal_add(E_DEC_FATAL_ERROR, &next, &expected, &value));
        expected = next;
        ASSERT_FALSE(sum.GetDecimalValue(&actual));
        EXPECT_EQ(0, my_decimal_cmp(&actual, &expected)) << text << " DECIMAL(" << precision << ',' << scale << ')';
      }
      VectorizedAggregateIterator::HashAggregateState copy(std::move(sum));
      my_decimal actual;
      ASSERT_FALSE(copy.GetDecimalValue(&actual));
      EXPECT_EQ(0, my_decimal_cmp(&actual, &expected));
    }
  }
}

TEST(RapidPackedDecimal, ScaledOverflowPromotesWithoutWrappingOrLosingCancellation) {
  const auto maximum = static_cast<__int128>((static_cast<unsigned __int128>(1) << 127) - 1);
  VectorizedAggregateIterator::HashAggregateState sum(std::pmr::get_default_resource());
  ASSERT_FALSE(sum.AddDecimalScaled(maximum, 0));
  ASSERT_FALSE(sum.AddDecimalScaled(1, 0));
  EXPECT_NE(nullptr, sum.decimal_wide_sum.get());
  const std::string text = "170141183460469231731687303715884105728";
  my_decimal expected, actual;
  ASSERT_EQ(E_DEC_OK, str2my_decimal(E_DEC_FATAL_ERROR, text.data(), text.size(), &my_charset_latin1, &expected));
  ASSERT_FALSE(sum.GetDecimalValue(&actual));
  EXPECT_EQ(0, my_decimal_cmp(&actual, &expected));
  ASSERT_FALSE(sum.AddDecimalScaled(-maximum, 0));
  ASSERT_FALSE(sum.GetDecimalValue(&actual));
  longlong value{0};
  ASSERT_EQ(E_DEC_OK, my_decimal2int(E_DEC_FATAL_ERROR, &actual, false, &value));
  EXPECT_EQ(1, value);
}

TEST(RapidPackedDecimal, SpillRestoreAndWideFallbackRetainMysqlDecimalRange) {
  const std::string text(65, '9');
  my_decimal expected, actual;
  ASSERT_EQ(E_DEC_OK, str2my_decimal(E_DEC_FATAL_ERROR, text.data(), text.size(), &my_charset_latin1, &expected));
  std::array<uchar, 64> packed{};
  ASSERT_EQ(E_DEC_OK, my_decimal2binary(E_DEC_FATAL_ERROR, &expected, packed.data(), 65, 0));
  __int128 scaled{0};
  EXPECT_FALSE(ShannonBase::Utils::Decimal::DecodePackedToScaled(packed.data(), decimal_bin_size(65, 0), 65, 0, &scaled));
  VectorizedAggregateIterator::HashAggregateState wide(std::pmr::get_default_resource());
  ASSERT_FALSE(wide.AddDecimalValue(expected));
  EXPECT_NE(nullptr, wide.decimal_wide_sum.get());
  VectorizedAggregateIterator::HashAggregateState restored(std::pmr::get_default_resource());
  ASSERT_FALSE(wide.GetDecimalValue(&actual));
  restored.SetDecimalValue(actual);
  EXPECT_NE(nullptr, restored.decimal_wide_sum.get());
  ASSERT_FALSE(restored.GetDecimalValue(&actual));
  EXPECT_EQ(0, my_decimal_cmp(&actual, &expected));
  restored = std::move(wide);
  ASSERT_FALSE(restored.GetDecimalValue(&actual));
  EXPECT_EQ(0, my_decimal_cmp(&actual, &expected));
}

TEST(RapidPackedDecimal, MinimumScaledIntegerAndNegativeOverflowAreExact) {
  const auto maximum = static_cast<__int128>((static_cast<unsigned __int128>(1) << 127) - 1);
  const __int128 minimum = -maximum - 1;
  const std::string minimum_text = "-170141183460469231731687303715884105728";
  my_decimal expected, actual;
  ASSERT_EQ(E_DEC_OK,
            str2my_decimal(E_DEC_FATAL_ERROR, minimum_text.data(), minimum_text.size(), &my_charset_latin1, &expected));
  std::array<uchar, 64> packed{};
  ASSERT_EQ(E_DEC_OK, my_decimal2binary(E_DEC_FATAL_ERROR, &expected, packed.data(), 39, 0));
  __int128 decoded{0};
  ASSERT_TRUE(ShannonBase::Utils::Decimal::DecodePackedToScaled(packed.data(), decimal_bin_size(39, 0), 39, 0, &decoded));
  EXPECT_EQ(minimum, decoded);
  VectorizedAggregateIterator::HashAggregateState sum(std::pmr::get_default_resource());
  ASSERT_FALSE(sum.AddDecimalScaled(minimum, 0));
  ASSERT_FALSE(sum.GetDecimalValue(&actual));
  EXPECT_EQ(0, my_decimal_cmp(&actual, &expected));
  ASSERT_FALSE(sum.AddDecimalScaled(-1, 0));
  EXPECT_NE(nullptr, sum.decimal_wide_sum.get());
  const std::string below_minimum = "-170141183460469231731687303715884105729";
  ASSERT_EQ(E_DEC_OK, str2my_decimal(E_DEC_FATAL_ERROR, below_minimum.data(), below_minimum.size(), &my_charset_latin1,
                                     &expected));
  ASSERT_FALSE(sum.GetDecimalValue(&actual));
  EXPECT_EQ(0, my_decimal_cmp(&actual, &expected));
}

TEST(RapidPackedDecimal, MatchesMysqlEncodingAtEverySupportedPrecisionAndScale) {
  int64_t power = 1;
  for (unsigned precision = 1; precision <= 18; ++precision) {
    power *= 10;
    for (unsigned scale = 0; scale <= precision; ++scale) {
      for (int64_t expected : {int64_t{0}, int64_t{1}, int64_t{-1}, power - 1, 1 - power, power / 3, -power / 3}) {
        std::string text = std::to_string(expected < 0 ? -expected : expected);
        if (text.size() <= scale) text.insert(0, scale + 1 - text.size(), '0');
        if (scale) text.insert(text.size() - scale, 1, '.');
        if (expected < 0) text.insert(0, 1, '-');
        my_decimal value;
        ASSERT_EQ(E_DEC_OK, str2my_decimal(E_DEC_FATAL_ERROR, text.data(), text.size(), &my_charset_latin1, &value));
        std::array<uchar, 32> packed{};
        ASSERT_EQ(E_DEC_OK, my_decimal2binary(E_DEC_FATAL_ERROR, &value, packed.data(), precision, scale));
        const auto original = packed;
        int64_t actual = 0;
        ASSERT_TRUE(ShannonBase::Utils::Decimal::DecodePackedDecimal64(packed.data(), decimal_bin_size(precision, scale),
                                                              precision, scale, &actual));
        EXPECT_EQ(expected, actual) << text << " DECIMAL(" << precision << ',' << scale << ')';
        EXPECT_EQ(original, packed);
      }
    }
  }
}

TEST(RapidPackedDecimal, RejectsUnsupportedOrInvalidLayouts) {
  std::array<uint8_t, 16> bytes{};
  int64_t out = 123;
  EXPECT_FALSE(ShannonBase::Utils::Decimal::DecodePackedDecimal64(nullptr, 1, 1, 0, &out));
  EXPECT_FALSE(ShannonBase::Utils::Decimal::DecodePackedDecimal64(bytes.data(), 0, 1, 0, &out));
  EXPECT_FALSE(ShannonBase::Utils::Decimal::DecodePackedDecimal64(bytes.data(), 1, 0, 0, &out));
  EXPECT_FALSE(ShannonBase::Utils::Decimal::DecodePackedDecimal64(bytes.data(), 9, 19, 0, &out));
  EXPECT_FALSE(ShannonBase::Utils::Decimal::DecodePackedDecimal64(bytes.data(), 1, 1, 2, &out));
  bytes[0] = 0xff;  // Positive single-digit group 127 is not a decimal digit.
  EXPECT_FALSE(ShannonBase::Utils::Decimal::DecodePackedDecimal64(bytes.data(), 1, 1, 0, &out));
  EXPECT_EQ(123, out);
}

TEST(RapidAggregateOrder, ScaleAndBudgetChangeTheChoice) {
  // Identical shape, projection and cost rates. Scaling the data crosses the
  // memory boundary without an SF-specific row-count cutoff.
  const auto small = AggregateOrderEstimator::estimate(4000, 1000, 41, 320, 1024 * 1024);
  const auto large = AggregateOrderEstimator::estimate(40000, 10000, 41, 320, 1024 * 1024);
  const auto granted = AggregateOrderEstimator::estimate(40000, 10000, 41, 320, 4 * 1024 * 1024);
  EXPECT_FALSE(small.prefer_ordered(.003, .003, 2.0 / 16384));
  EXPECT_TRUE(large.prefer_ordered(.003, .003, 2.0 / 16384));
  EXPECT_FALSE(granted.prefer_ordered(.003, .003, 2.0 / 16384));
}

TEST(RapidAggregateOrder, MergePreservesLiveWorkerGrant) {
  using Aggregate = ShannonBase::Executor::VectorizedAggregateIterator;
  // The worker phase grew the arena to 96 of 100 bytes. Reapplying the
  // initial split would leave only 75 bytes for 90 bytes of live maps.
  EXPECT_EQ(96U, Aggregate::MergeArenaBudget(96, 100, 100));
  EXPECT_EQ(99U, Aggregate::MergeArenaBudget(96, 100, 104));
  EXPECT_EQ(126U, Aggregate::MergeArenaBudget(96, 100, 140));
}

TEST(RapidAggregateOrder, PriceSpillAgainstTheExecutorArena) {
  constexpr size_t grant = 48 * 1024 * 1024;
  const size_t arena = ShannonBase::Executor::VectorizedAggregateIterator::HashArenaBudget(grant);
  EXPECT_EQ(36 * 1024 * 1024U, arena);
  // Charging half the grant for scratch overstates spill and selects a full
  // index walk for a narrow projection with many rows per group.
  const auto work = AggregateOrderEstimator::estimate(9000000, 300000, 37, 288, arena);
  EXPECT_FALSE(work.prefer_ordered(.003, .003, 2.0 / 16384));
  const auto tight = AggregateOrderEstimator::estimate(9000000, 300000, 37, 288, grant / 2);
  EXPECT_TRUE(tight.prefer_ordered(.003, .003, 2.0 / 16384));
}

TEST(RapidAggregateOrder, FewGroupsStayInMemoryAtLargeInputCardinality) {
  const auto work = AggregateOrderEstimator::estimate(12000000, 4, 41, 320, 1024 * 1024);
  EXPECT_EQ(0, work.spill_bytes);
  EXPECT_FALSE(work.prefer_ordered(.003, .003, 2.0 / 16384));
}

TEST(RapidAggregateOrder, InvalidStatisticsCannotSelectStreaming) {
  for (double rows : {-1.0, 0.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
    EXPECT_FALSE(AggregateOrderEstimator::estimate(rows, 1, 41, 320, 1024).prefer_ordered(.003, .003, 1));
  EXPECT_FALSE(AggregateOrderEstimator::estimate(10, 11, 41, 320, 1024).valid);
}

namespace {
using namespace ShannonBase::Optimizer;

AccessPath CostedInput(double rows, double total, double startup, double once = 0) {
  AccessPath child;
  child.type = AccessPath::TABLE_SCAN;
  child.table_scan().table = nullptr;
  child.set_num_output_rows(rows);
  child.set_cost(total);
  child.set_init_cost(startup);
  child.set_init_once_cost(once);
  return child;
}

class RapidOperatorCost : public ::testing::Test {
 protected:
  MEM_ROOT root{PSI_NOT_INSTRUMENTED, 8192};
  JoinHypergraph graph{&root, nullptr};

  void CompareLimit(double rows, double startup, ha_rows end, ha_rows offset) {
    auto child = CostedInput(rows, 1000, startup, startup / 2);
    AccessPath path;
    path.type = AccessPath::LIMIT_OFFSET;
    path.limit_offset().child = &child;
    path.limit_offset().limit = end;
    path.limit_offset().offset = offset;
    path.limit_offset().count_all_rows = false;
    AccessPath reference = path;
    EstimateLimitOffsetCost(&reference);
    EXPECT_FALSE(ModifyLimitCost(nullptr, graph, &path, nullptr));
    EXPECT_DOUBLE_EQ(reference.cost(), path.cost());
    EXPECT_DOUBLE_EQ(reference.init_cost(), path.init_cost());
    EXPECT_LE(path.init_once_cost(), path.init_cost());
    EXPECT_GE(path.rescan_cost(), 0);
  }
};

TEST_F(RapidOperatorCost, LimitPreservesBlockingWorkAndOffsetContract) {
  CompareLimit(100000, 900, 10, 0);
  CompareLimit(1000, 0, 110, 100);
  CompareLimit(1000, 0, HA_POS_ERROR - 5, 10);
  CompareLimit(1000, 900, HA_POS_ERROR, 0);
  CompareLimit(0, 900, 10, 0);
}

TEST_F(RapidOperatorCost, CountAllRowsDoesNotDiscountTheChild) {
  auto child = CostedInput(1000, 1000, 200, 100);
  AccessPath path;
  path.type = AccessPath::LIMIT_OFFSET;
  path.limit_offset().child = &child;
  path.limit_offset().limit = 110;
  path.limit_offset().offset = 100;
  path.limit_offset().count_all_rows = true;
  EXPECT_FALSE(ModifyLimitCost(nullptr, graph, &path, nullptr));
  EXPECT_DOUBLE_EQ(1000, path.cost());
  EXPECT_DOUBLE_EQ(280, path.init_cost());
  EXPECT_DOUBLE_EQ(100, path.init_once_cost());
}

TEST_F(RapidOperatorCost, UnknownStatisticsKeepTheExistingEstimate) {
  auto child = CostedInput(kUnknownRowCount, 1000, 200);
  AccessPath path;
  path.type = AccessPath::SORT;
  path.sort().child = &child;
  path.sort().limit = HA_POS_ERROR;
  path.set_cost(1234);
  path.set_init_cost(1234);
  EXPECT_FALSE(ModifySortCost(nullptr, graph, &path, nullptr));
  EXPECT_DOUBLE_EQ(1234, path.cost());
}

TEST_F(RapidOperatorCost, SpecializedSemijoinDoesNotReadTheNestedLoopUnionMember) {
  AccessPath path;
  path.type = AccessPath::NESTED_LOOP_SEMIJOIN_WITH_DUPLICATE_REMOVAL;
  path.set_cost(1234);
  EXPECT_FALSE(ModifyNestedLoopJoinCost(nullptr, graph, &path, nullptr));
  EXPECT_DOUBLE_EQ(1234, path.cost());
}

TEST_F(RapidOperatorCost, TopOneMustReadEveryInputRowAndLargeLimitIsBounded) {
  auto child = CostedInput(1000, 100, 10);
  AccessPath path;
  path.type = AccessPath::SORT;
  path.sort().child = &child;
  path.sort().limit = 1;
  EXPECT_FALSE(ModifySortCost(nullptr, graph, &path, nullptr));
  EXPECT_GT(path.cost(), child.cost());
  EXPECT_DOUBLE_EQ(path.cost(), path.init_cost());
  path.sort().limit = HA_POS_ERROR;
  EXPECT_FALSE(ModifySortCost(nullptr, graph, &path, nullptr));
  const double full = path.cost();
  path.sort().limit = 1000000;
  EXPECT_FALSE(ModifySortCost(nullptr, graph, &path, nullptr));
  EXPECT_DOUBLE_EQ(full, path.cost());
}

TEST_F(RapidOperatorCost, ExplicitRematerializeCannotReuseTheBuild) {
  auto child = CostedInput(1000, 100, 10);
  MaterializePathParameters param{};
  param.m_operands = Mem_root_array<MaterializePathParameters::Operand>(&root);
  MaterializePathParameters::Operand operand{};
  operand.subquery_path = &child;
  ASSERT_FALSE(param.m_operands.push_back(operand));
  param.rematerialize = true;
  AccessPath path;
  path.type = AccessPath::MATERIALIZE;
  path.materialize().param = &param;
  path.parameter_tables = 0;
  EXPECT_FALSE(ModifyMaterializeCost(nullptr, graph, &path, nullptr));
  EXPECT_DOUBLE_EQ(0, path.init_once_cost());
  EXPECT_DOUBLE_EQ(path.cost(), path.rescan_cost());
  param.rematerialize = false;
  EXPECT_FALSE(ModifyMaterializeCost(nullptr, graph, &path, nullptr));
  EXPECT_GT(path.init_once_cost(), 100);
  EXPECT_LT(path.rescan_cost(), 100);
}

TEST(RapidCostProfile, NestedLoopPaysForMaterializedBuildOnlyOnce) {
  auto *estimator = CostModelServer::Instance(CostEstimator::EngineType::RAPID);
  ASSERT_NE(nullptr, estimator);
  CostInputs inputs;
  inputs.rows = 10;
  inputs.operand_startup = 0;
  inputs.operand_streaming = 10;
  inputs.operand_reusable = 0;
  inputs.inner_startup = 100;
  inputs.inner_streaming = 2;
  inputs.inner_reusable = 100;
  double startup{0}, reusable{0};
  double total = estimator->cost(CostEstimator::Type::NESTED_LOOP_JOIN, inputs, &startup, &reusable);
  EXPECT_DOUBLE_EQ(130, total);
  EXPECT_DOUBLE_EQ(100, startup);
  EXPECT_DOUBLE_EQ(30, total - reusable);
  inputs.inner_reusable = 0;
  total = estimator->cost(CostEstimator::Type::NESTED_LOOP_JOIN, inputs, &startup, &reusable);
  EXPECT_DOUBLE_EQ(1030, total);
}

TEST_F(RapidOperatorCost, DeduplicatedMaterializeChargesInputBuildAndOutputRescans) {
  auto child = CostedInput(1000, 100, 10);
  MaterializePathParameters param{};
  param.m_operands = Mem_root_array<MaterializePathParameters::Operand>(&root);
  MaterializePathParameters::Operand operand{};
  operand.subquery_path = &child;
  ASSERT_FALSE(param.m_operands.push_back(operand));
  AccessPath path;
  path.type = AccessPath::MATERIALIZE;
  path.materialize().param = &param;
  path.parameter_tables = 0;
  path.set_num_output_rows(4);
  EXPECT_FALSE(ModifyMaterializeCost(nullptr, graph, &path, nullptr));
  const double build = 100 + 1000 * RapidCostConstants::kHashBuildPerRow;
  const double scan = 4 * RapidCostConstants::kVectorCpuPerRow;
  EXPECT_DOUBLE_EQ(build, path.init_cost());
  EXPECT_DOUBLE_EQ(build, path.init_once_cost());
  EXPECT_NEAR(scan, path.rescan_cost(), 1e-10);
  EXPECT_DOUBLE_EQ(4, path.num_output_rows());
  param.rematerialize = true;
  EXPECT_FALSE(ModifyMaterializeCost(nullptr, graph, &path, nullptr));
  EXPECT_DOUBLE_EQ(0, path.init_once_cost());
  EXPECT_DOUBLE_EQ(build + scan, path.rescan_cost());
}

TEST_F(RapidOperatorCost, UnknownMaterializeOperandCannotBeHiddenByKnownRows) {
  auto unknown = CostedInput(kUnknownRowCount, 100, 10);
  auto known = CostedInput(1000, 100, 10);
  MaterializePathParameters param{};
  param.m_operands = Mem_root_array<MaterializePathParameters::Operand>(&root);
  for (auto *child : {&unknown, &known}) {
    MaterializePathParameters::Operand operand{};
    operand.subquery_path = child;
    ASSERT_FALSE(param.m_operands.push_back(operand));
  }
  AccessPath path;
  path.type = AccessPath::MATERIALIZE;
  path.materialize().param = &param;
  path.set_cost(1234);
  path.set_init_cost(1200);
  path.set_init_once_cost(1000);
  EXPECT_FALSE(ModifyMaterializeCost(nullptr, graph, &path, nullptr));
  EXPECT_DOUBLE_EQ(1234, path.cost());
  EXPECT_DOUBLE_EQ(1200, path.init_cost());
  EXPECT_DOUBLE_EQ(1000, path.init_once_cost());
}

TEST(RapidCostProfile, InvalidDimensionsAreNotSilentlyNormalized) {
  auto *estimator = CostModelServer::Instance(CostEstimator::EngineType::RAPID);
  ASSERT_NE(nullptr, estimator);
  CostInputs inputs;
  inputs.rows = 100;
  inputs.limit = 10;
  inputs.operand_startup = 11;
  inputs.operand_streaming = -1;
  EXPECT_TRUE(std::isnan(estimator->cost(CostEstimator::Type::LIMIT, inputs)));
  inputs.operand_startup = 5;
  inputs.operand_streaming = 5;
  inputs.operand_reusable = 6;
  EXPECT_TRUE(std::isnan(estimator->cost(CostEstimator::Type::LIMIT, inputs)));
  inputs.operand_startup = -1;
  inputs.operand_streaming = 11;
  inputs.operand_reusable = 0;
  EXPECT_TRUE(std::isnan(estimator->cost(CostEstimator::Type::LIMIT, inputs)));
  inputs.operand_startup = std::numeric_limits<double>::infinity();
  inputs.operand_streaming = 0;
  EXPECT_TRUE(std::isnan(estimator->cost(CostEstimator::Type::LIMIT, inputs)));
  inputs.operand_startup = 0;
  inputs.rows = -1;
  EXPECT_TRUE(std::isnan(estimator->cost(CostEstimator::Type::LIMIT, inputs)));
  CostInputs materialize;
  materialize.input_cost = 10;
  materialize.write_cost = 1;
  materialize.scan_cost = -1;
  EXPECT_TRUE(std::isnan(estimator->cost(CostEstimator::Type::MATERIALIZE, materialize)));
}
}  // namespace

TEST(RapidCostRefinement, GlobalAggregateUsesOneGroupWithoutChangingOriginalPath) {
  using namespace ShannonBase::Optimizer;
  auto original = CostedInput(251141, 1000, 500);
  auto aggregate = std::make_unique<LocalAgg>();
  aggregate->original_path = &original;
  aggregate->estimated_rows = 251141;
  auto scan = std::make_unique<ScanTable>();
  scan->estimated_rows = 1000000;
  scan->cost = 200;
  aggregate->children.push_back(std::move(scan));
  Plan plan = std::move(aggregate);
  CostRefinement refinement;
  refinement.apply(plan);
  EXPECT_EQ(1U, plan->estimated_rows);
  EXPECT_DOUBLE_EQ(251141, original.num_output_rows());
  EXPECT_DOUBLE_EQ(1000, original.cost());
}

TEST(RapidCostRefinement, UnknownGroupingKeyRetainsTranslatedEstimate) {
  using namespace ShannonBase::Optimizer;
  auto aggregate = std::make_unique<LocalAgg>();
  aggregate->estimated_rows = 123;
  aggregate->group_by.push_back(nullptr);
  auto scan = std::make_unique<ScanTable>();
  scan->estimated_rows = 1000;
  aggregate->children.push_back(std::move(scan));
  Plan plan = std::move(aggregate);
  CostRefinement refinement;
  refinement.apply(plan);
  EXPECT_EQ(123U, plan->estimated_rows);
}

TEST(RapidCostRefinement, RefinedGroupsPropagateThroughStreamAndSort) {
  using namespace ShannonBase::Optimizer;
  auto scan = std::make_unique<ScanTable>();
  scan->estimated_rows = 1000;
  auto aggregate = std::make_unique<LocalAgg>();
  aggregate->children.push_back(std::move(scan));
  auto stream = std::make_unique<Stream>();
  stream->estimated_rows = 1000;
  stream->children.push_back(std::move(aggregate));
  auto sort = std::make_unique<Sort>();
  sort->estimated_rows = 1000;
  sort->children.push_back(std::move(stream));
  Plan plan = std::move(sort);
  CostRefinement refinement;
  refinement.apply(plan);
  EXPECT_EQ(1U, plan->estimated_rows);
  EXPECT_EQ(1U, plan->children[0]->estimated_rows);
  EXPECT_EQ(1U, plan->children[0]->children[0]->estimated_rows);
}
