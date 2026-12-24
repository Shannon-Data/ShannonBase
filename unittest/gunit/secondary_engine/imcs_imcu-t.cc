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
#include <memory>

#include "storage/rapid_engine/imcs/col0stats.h"
#include "storage/rapid_engine/imcs/table0meta.h"
#include "storage/rapid_engine/imcs/worker.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/utils/memory_pool.h"

namespace ShannonBase {
namespace Imcs {

// Test TableMetadata with fields
TEST(TableMetadataTest, WithFields) {
  TableMetadata table_meta;
  table_meta.table_id = 1;
  table_meta.db_name = "test_db";
  table_meta.table_name = "test_table";
  table_meta.num_columns = 1;
  table_meta.rows_per_imcu = 100;

  // Add a field
  FieldMetadata field_meta;
  field_meta.field_id = 0;
  field_meta.type = MYSQL_TYPE_LONG;
  field_meta.pack_length = 8;
  field_meta.normalized_length = 8;
  field_meta.is_secondary_field = true;
  field_meta.encoding = Compress::ENCODING_TYPE::NONE;
  field_meta.compression_level = Compress::COMPRESS_LEVEL::DEFAULT;
  table_meta.fields.push_back(std::move(field_meta));

  EXPECT_EQ(table_meta.fields.size(), 1u);
  EXPECT_EQ(table_meta.fields[0].field_id, 0u);
  EXPECT_EQ(table_meta.fields[0].type, MYSQL_TYPE_LONG);
  EXPECT_TRUE(table_meta.fields[0].is_secondary_field);
}

// Test MemoryPool sub-pool creation (similar to what Imcu does)
TEST(MemoryPoolTest, SubPoolCreation) {
  // MemoryPool refuses to reserve a sub-pool smaller than
  // MIN_SUBPOOL_RESERVE_SIZE (16MB, memory_pool.cpp): below it the sub-pool is
  // left empty and every allocation returns nullptr. Size the pool so both
  // halves clear that floor -- 0.5 is the largest ratio validate_config()
  // accepts. The backing store is a lazily-committed aligned_alloc, so the
  // nominal size costs nothing the test does not touch.
  Utils::MemoryPool::Config config(64 * 1024 * 1024);  // 64MB -> 32MB per sub-pool
  config.small_pool_ratio = 0.5;
  auto mem_pool = std::make_shared<Utils::MemoryPool>(config);

  // Test basic allocation that Imcu would use
  size_t allocation_size = 1024;
  void *ptr = mem_pool->allocate_auto(allocation_size);
  ASSERT_NE(ptr, nullptr);

  // Fill with test data
  memset(ptr, 0xAA, allocation_size);

  // Verify data
  for (size_t i = 0; i < allocation_size; ++i) {
    EXPECT_EQ(static_cast<unsigned char *>(ptr)[i], 0xAA);
  }

  // Test deallocation
  auto result = mem_pool->deallocate(ptr, allocation_size);
  EXPECT_EQ(result, Utils::MemoryPool::Result::OK);
}

// Test statistics tracking
TEST(TableMetadataTest, Statistics) {
  TableMetadata table_meta;
  table_meta.total_imcus = 5;
  table_meta.total_rows = 500;
  table_meta.deleted_rows = 10;

  EXPECT_EQ(table_meta.total_imcus.load(), 5u);
  EXPECT_EQ(table_meta.total_rows.load(), 500u);
  EXPECT_EQ(table_meta.deleted_rows.load(), 10u);
}

TEST(BkgWorkerPoolTest, StartupUsesParsedIntervalAndShutdownWakesLongWait) {
  const auto previous = ShannonBase::RpdEngineConfig::Configuration().gc_interval_seconds;
  ShannonBase::RpdEngineConfig::Configuration().gc_interval_seconds = 123;
  auto *pool = BkgWorkerPool::try_instance();
  EXPECT_NE(nullptr, pool);
  EXPECT_EQ(123U, BkgWorkerPool::gc_interval_seconds());
  BkgWorkerPool::set_gc_interval_seconds(0);
  EXPECT_EQ(ShannonBase::SHANNON_MIN_PURGER_TIMEOUT, BkgWorkerPool::gc_interval_seconds());
  BkgWorkerPool::set_gc_interval_seconds(3600);
  EXPECT_EQ(3600U, BkgWorkerPool::gc_interval_seconds());
  const auto started = std::chrono::steady_clock::now();
  BkgWorkerPool::shutdown_all(true);
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(2));
  ShannonBase::RpdEngineConfig::Configuration().gc_interval_seconds = previous;
}

}  // namespace Imcs
}  // namespace ShannonBase