/* Copyright (c) 2023, Shannon Data AI and/or its affiliates. */

#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

#include "storage/rapid_engine/autopilot/loader.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase::Autopilot::detail {

TEST(RapidAutopilotHelpersTest, QuarantineUsesFullTableId) {
  using RpdMirror::Registry;
  LoadedTables tables;
  auto *previous = loaded_tables();
  set_loaded_tables(&tables);
  constexpr table_id_t high = (table_id_t{1} << 32) + 42;
  Registry::seed(42, "wide_id", "low", "RAPID", false, 0);
  Registry::seed(high, "wide_id", "high", "RAPID", false, 0);
  set_loaded_tables(previous);
  Registry::mark_stale(high, stale_reason_t::RELOAD_REQUIRED);
  EXPECT_EQ(high, Registry::find("wide_id.high")->tid);
  EXPECT_EQ(load_status_t::STALE_RPDGSTABSTATE, Registry::find("wide_id.high")->load_status());
  EXPECT_NE(load_status_t::STALE_RPDGSTABSTATE, Registry::find("wide_id.low")->load_status());
  Registry::mark_unloaded("wide_id", "high");
  EXPECT_EQ(load_status_t::NOLOAD_RPDGSTABSTATE, Registry::find("wide_id.high")->load_status());
  Registry::erase("wide_id", "high");
  Registry::erase("wide_id", "low");
}

TEST(RapidAutopilotHelpersTest, MemoryThresholdDoesNotOverflow) {
  constexpr uint64_t max = std::numeric_limits<uint64_t>::max();
  EXPECT_EQ(max, memory_threshold_bytes(max, 100));
  EXPECT_EQ((max / 100) * 70 + ((max % 100) * 70) / 100, memory_threshold_bytes(max, 70));
  EXPECT_EQ(0u, memory_threshold_bytes(max, -1));
  EXPECT_EQ(max, memory_threshold_bytes(max, 101));
}

TEST(RapidAutopilotHelpersTest, MemoryBudgetComparisonDoesNotOverflow) {
  constexpr uint64_t max = std::numeric_limits<uint64_t>::max();
  EXPECT_TRUE(fits_memory_budget(90, 10, 100));
  EXPECT_FALSE(fits_memory_budget(90, 11, 100));
  EXPECT_FALSE(fits_memory_budget(101, 0, 100));
  EXPECT_FALSE(fits_memory_budget(max, 1, max));
  EXPECT_TRUE(fits_memory_budget(max - 1, 1, max));
}

TEST(RapidAutopilotHelpersTest, SystemSchemasUseExactCaseInsensitiveNames) {
  EXPECT_TRUE(Utils::is_system_schema("mysql"));
  EXPECT_TRUE(Utils::is_system_schema("INFORMATION_SCHEMA"));
  EXPECT_TRUE(Utils::is_system_schema("Performance_Schema"));
  EXPECT_TRUE(Utils::is_system_schema("Sys"));
  EXPECT_FALSE(Utils::is_system_schema("mysql_app"));
  EXPECT_FALSE(Utils::is_system_schema("sys_data"));
  EXPECT_FALSE(Utils::is_system_schema(nullptr));
}

}  // namespace ShannonBase::Autopilot::detail
