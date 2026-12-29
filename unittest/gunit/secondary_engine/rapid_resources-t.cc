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
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstring>
#include <future>
#include <limits>
#include <thread>
#include <vector>
#include "mysqld_error.h"
#include "scope_guard.h"
#include "sql/iterators/timing_iterator.h"
#include "unittest/gunit/test_utils.h"
#include "storage/rapid_engine/imcs/worker.h"  // MaintenanceWait
#include "storage/rapid_engine/utils/memory_pool.h"
#include "storage/rapid_engine/utils/utils.h"

#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/executor/iterators/window_iterator.h"
#include "storage/rapid_engine/resource_management/io_scheduler.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"

namespace ShannonBase::ResMgmt {
// NewIterator constructs both ordinary and EXPLAIN ANALYZE iterators on MEM_ROOT.
// An over-aligned bitmap member must not raise their alignment above its guarantee.
static_assert(alignof(Executor::VectorizedWindowIterator) <= ALIGN_SIZE(1));
static_assert(alignof(TimingIterator<Executor::VectorizedWindowIterator>) <= ALIGN_SIZE(1));

TEST(RapidResourcesTest, SystemPoolPolicyUsesActualRootCapacity) {
  constexpr size_t mib = 1024 * 1024;
  const auto limits = system_memory_limits(2048 * mib);
  EXPECT_EQ(256 * mib, limits.pool);
  EXPECT_EQ(192 * mib, limits.query_total);
  EXPECT_EQ(64 * mib, limits.query);
  EXPECT_EQ(16 * mib, limits.operation);
  EXPECT_EQ(0u, system_memory_limits(1).pool);
  EXPECT_LE(system_memory_limits(SIZE_MAX).pool, SIZE_MAX / 8);
}

class RapidSystemPoolTest : public ::testing::Test {
 protected:
  std::shared_ptr<Utils::MemoryPool> root;
  void SetUp() override {
    Utils::MemoryPool::Config config(128 * 1024 * 1024);
    config.small_pool_ratio = 0;
    config.auto_defragmentation = false;
    root = std::make_shared<Utils::MemoryPool>(config);
    ASSERT_TRUE(initialize_system_pool(root));
  }
  void TearDown() override { shutdown_system_pool(); }
};
TEST_F(RapidSystemPoolTest, QueryMemoryBudgetExplicitlyListsSupportedOperators) {
  EXPECT_STREQ("sort", query_memory_operator_name(QueryMemoryOperator::kSort));
  EXPECT_STREQ("hash_aggregate", query_memory_operator_name(QueryMemoryOperator::kHashAggregate));
  EXPECT_STREQ("hash_join", query_memory_operator_name(QueryMemoryOperator::kHashJoin));
  EXPECT_STREQ("window", query_memory_operator_name(QueryMemoryOperator::kWindow));
  EXPECT_STREQ("invalid", query_memory_operator_name(QueryMemoryOperator::kCount));

  int query = 0;
  auto grant = reserve_query_memory(&query, QueryMemoryOperator::kSort, system_memory_limits().operation / 2);
  EXPECT_TRUE(grant);
  EXPECT_GT(grant.bytes(), 0u);
}

TEST_F(RapidSystemPoolTest, QueryBuffersAllocateFromPoolAndReturnCapacity) {
  const auto root_used = root->stats().used_bytes;
  EXPECT_EQ(system_memory_limits().pool, root_used);
  {
    BoundedMemoryResource resource(4096);
    std::pmr::vector<uint64_t> values(&resource);
    values.resize(128, 47);
    EXPECT_EQ(1024u, system_pool_stats().used);
    EXPECT_EQ(root_used, root->stats().used_bytes);
    void *aligned = resource.allocate(256, 256);
    EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(aligned) % 256);
    resource.deallocate(aligned, 256, 256);
    EXPECT_EQ(47u, values.back());
  }
  EXPECT_EQ(0u, system_pool_stats().used);
  EXPECT_GE(system_pool_stats().peak, 1024u);
}
TEST_F(RapidSystemPoolTest, ExplicitAllocationReportsRealPoolExhaustion) {
  auto occupied = allocate_system_buffer(system_pool_stats().capacity);
  ASSERT_TRUE(occupied);
  BoundedMemoryResource resource(4096);
  bit_array_t bits(resource);
  EXPECT_FALSE(bits.grow(1));
  EXPECT_EQ(AllocationFailure::kPoolExhausted, resource.last_failure());
  EXPECT_EQ(nullptr, bits.data);
  EXPECT_EQ(0u, resource.used());
  occupied.reset();
  ASSERT_TRUE(bits.grow(1));
  EXPECT_EQ(AllocationFailure::kNone, resource.last_failure());
}

TEST_F(RapidSystemPoolTest, ConcurrentWorkerAllocationAndReleaseReusePool) {
  // Seed the free list with the entire range; the pool keeps untouched bump
  // capacity separate from returned blocks.
  auto entire_pool = allocate_system_buffer(system_pool_stats().capacity);
  ASSERT_TRUE(entire_pool);
  entire_pool.reset();
  constexpr size_t worker_count = 8;
  std::barrier start(worker_count);
  std::atomic<bool> failed{false};
  std::vector<std::thread> workers;
  for (size_t worker = 0; worker < worker_count; ++worker) {
    workers.emplace_back([&, worker] {
      BoundedMemoryResource memory(64 * 1024);
      start.arrive_and_wait();
      try {
        for (size_t iteration = 0; iteration < 1000; ++iteration) {
          std::pmr::vector<uint64_t> values(&memory);
          values.resize(16 + (iteration + worker) % 97, worker);
          values.reserve(values.size() * 2);
          for (auto value : values)
            if (value != worker) failed.store(true);
        }
      } catch (...) {
        failed.store(true);
      }
      if (memory.used() != 0) failed.store(true);
    });
  }
  for (auto &worker : workers) worker.join();
  EXPECT_FALSE(failed.load());
  EXPECT_EQ(0u, system_pool_stats().used);
  // All concurrently returned blocks must coalesce into reusable capacity.
  EXPECT_TRUE(allocate_system_buffer(system_pool_stats().capacity));
}

TEST_F(RapidSystemPoolTest, ExhaustionHasNoHeapFallbackAndFreeAllowsReuse) {
  const size_t capacity = system_pool_stats().capacity;
  auto buffer = allocate_system_buffer(capacity);
  ASSERT_TRUE(buffer);
  EXPECT_FALSE(allocate_system_buffer(1));
  PoolMemoryResource resource;
  EXPECT_THROW(static_cast<void>(resource.allocate(1)), std::bad_alloc);
  EXPECT_EQ(capacity, system_pool_stats().used);
  buffer.reset();
  EXPECT_EQ(0u, system_pool_stats().used);
  EXPECT_TRUE(allocate_system_buffer(capacity));
}
TEST_F(RapidSystemPoolTest, LiveGrantPreventsResizeAndBufferRetainsParent) {
  int query = 0;
  auto grant = reserve_query_memory(&query, QueryMemoryOperator::kSort, system_memory_limits().operation);
  ASSERT_TRUE(grant);
  EXPECT_FALSE(initialize_system_pool(root));
  grant.reset();
  auto buffer = allocate_system_buffer(1024);
  ASSERT_TRUE(buffer);
  EXPECT_FALSE(initialize_system_pool(root));
  shutdown_system_pool();
  root.reset();
  buffer[0] = 73;
  EXPECT_EQ(73, buffer[0]);
  buffer.reset();
}
TEST_F(RapidSystemPoolTest, ColumnMoveAndGrowthReturnPooledStorage) {
  Field_long field(11, true, "value", false);
  {
    BoundedMemoryResource resource(4096);
    Executor::ColumnChunk column(&field, 4, sizeof(int32_t), &resource);
    int32_t value = 73;
    ASSERT_TRUE(column.add(reinterpret_cast<const uchar *>(&value), sizeof(value), false));
    ASSERT_TRUE(column.add(nullptr, 0, true));
    ASSERT_TRUE(column.grow(32));
    Executor::ColumnChunk moved(std::move(column));
    EXPECT_TRUE(moved.nullable_fast(1));
    EXPECT_EQ(73, *reinterpret_cast<const int32_t *>(moved.data_fast(0)));
    EXPECT_EQ(resource.used(), system_pool_stats().used);
  }
  EXPECT_EQ(0u, system_pool_stats().used);
}

TEST(RapidResourcesTest, TempFilesShareStatementAndInstanceBudgets) {
  my_testing::Server_initializer server;
  server.SetUp();
  auto *da = server.thd()->get_stmt_da();
  const auto old_hook = error_handler_hook.exchange(my_message_sql);
  const auto old_limit = temp_space_limit();
  const auto before = temp_space_usage();
  auto restore = create_scope_guard([&] {
    temp_space_limit() = old_limit;
    error_handler_hook = old_hook;
  });
  temp_space_limit() = 1024;
  int first{}, second{}, third{};
  std::array<char, 512> data{};
  {
    TempFile build("rpdhj", &first), aggregate("rpdagg", &first);
    TempFile sort("rpdsort", &second), window("rpdwin", &third);
    ASSERT_TRUE(build.append(data.data(), 256));
    ASSERT_TRUE(aggregate.append(data.data(), 255));
    EXPECT_FALSE(aggregate.append({{data.data(), 1}, {data.data(), 1}}));
    EXPECT_EQ(255u, aggregate.tell());
    ASSERT_TRUE(da->is_error());
    EXPECT_EQ(ER_SECONDARY_ENGINE_PLUGIN, da->mysql_errno());
    EXPECT_STREQ("Rapid statement temporary space share exhausted (rapid_temp_space_limit=1024 bytes)",
                 da->message_text());
    da->reset_diagnostics_area();
    ASSERT_TRUE(aggregate.append(data.data(), 1));
    ASSERT_TRUE(sort.append(data.data(), data.size()));
    EXPECT_FALSE(window.append(data.data(), 1));
    ASSERT_TRUE(da->is_error());
    EXPECT_EQ(ER_SECONDARY_ENGINE_PLUGIN, da->mysql_errno());
    EXPECT_STREQ("Rapid temporary space budget exhausted (rapid_temp_space_limit=1024 bytes)", da->message_text());
    da->reset_diagnostics_area();
    EXPECT_EQ(1024u, temp_space_usage().current);
    build.close();
    EXPECT_TRUE(window.append(data.data(), 256));
    EXPECT_TRUE(aggregate.append(data.data(), 0));
  }
  EXPECT_EQ(before.current, temp_space_usage().current);
  EXPECT_EQ(before.rejected + 2, temp_space_usage().rejected);
}

TEST(RapidResourcesTest, SpillDevicesHaveIndependentDepthAndMoveOnlyOwnership) {
  IoDepthGovernor governor;
  auto first = governor.acquire(1, 1, std::chrono::milliseconds(0), [] { return false; });
  ASSERT_TRUE(first);
  EXPECT_FALSE(governor.acquire(1, 1, std::chrono::milliseconds(0), [] { return false; }));
  auto other = governor.acquire(2, 1, std::chrono::milliseconds(0), [] { return false; });
  ASSERT_TRUE(other);
  auto moved = std::move(first);
  first.reset();
  EXPECT_EQ(2u, governor.snapshot().active);
  moved.reset();
  other.reset();
  EXPECT_EQ(0u, governor.snapshot().active);
  EXPECT_EQ(0u, governor.snapshot().waiting);
  EXPECT_EQ(1u, governor.snapshot().rejected);
}
TEST(RapidResourcesTest, CancelledSpillWaiterDoesNotLeakAdmission) {
  IoDepthGovernor governor;
  auto held = governor.acquire(1, 1, std::chrono::milliseconds(0), [] { return false; });
  ASSERT_TRUE(held);
  std::atomic<bool> cancel{false};
  auto waiter = std::async(std::launch::async, [&] {
    return governor.acquire(1, 1, std::chrono::seconds(2), [&] { return cancel.load(); });
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!governor.snapshot().waiting && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  EXPECT_EQ(1u, governor.snapshot().waiting);
  cancel.store(true);
  EXPECT_FALSE(waiter.get());
  held.reset();
  EXPECT_EQ(0u, governor.snapshot().active);
  EXPECT_EQ(0u, governor.snapshot().waiting);
  EXPECT_TRUE(governor.acquire(1, 1, std::chrono::milliseconds(0), [] { return false; }));
}

TEST(RapidResourcesTest, ApplyPoolRespectsAdmissionAndMemoryPlanningBounds) {
  constexpr size_t mib = 1024 * 1024;
  EXPECT_EQ(1u, make_apply_pool_size(1, 2048 * mib));
  EXPECT_EQ(2u, make_apply_pool_size(2, 2048 * mib));
  EXPECT_EQ(2u, make_apply_pool_size(16, 16 * mib));
  EXPECT_EQ(32u, make_apply_pool_size(1024, 2048 * mib));
  EXPECT_EQ(1u, make_apply_pool_size(2, mib));
}

TEST(RapidResourcesTest, WorkAdmissionAndMoveReleaseExactlyOnce) {
  WorkGovernor governor;
  ASSERT_TRUE(governor.configure(IsolationMode::SOFT, {1, 1, 1}));
  auto first = governor.try_acquire(WorkClass::AP);
  ASSERT_TRUE(first);
  EXPECT_FALSE(governor.try_acquire(WorkClass::AP));
  auto moved = std::move(first);
  first.reset();
  EXPECT_EQ(1u, governor.snapshot(WorkClass::AP).active);
  moved.reset();
  moved.reset();
  EXPECT_EQ(0u, governor.snapshot(WorkClass::AP).active);
  EXPECT_EQ(1u, governor.snapshot(WorkClass::AP).rejected);
  EXPECT_TRUE(governor.try_acquire(WorkClass::AP));
}
TEST(RapidResourcesTest, BackgroundClassesCannotBorrowEachOthersQuota) {
  WorkGovernor governor;
  ASSERT_TRUE(governor.configure(IsolationMode::SOFT, {1, 1, 1}));
  auto sync = governor.try_acquire(WorkClass::SYNC);
  auto maint = governor.try_acquire(WorkClass::MAINT);
  auto ap = governor.try_acquire(WorkClass::AP);
  EXPECT_TRUE(sync);
  EXPECT_TRUE(maint);
  EXPECT_TRUE(ap);
  EXPECT_FALSE(governor.try_acquire(WorkClass::SYNC));
  EXPECT_FALSE(governor.configure(IsolationMode::OFF, {1, 1, 1}));
}
TEST(RapidResourcesTest, ObserveCountsWithoutRejectingAtLimit) {
  WorkGovernor governor;
  ASSERT_TRUE(governor.configure(IsolationMode::OBSERVE, {1, 1, 1}));
  auto first = governor.try_acquire(WorkClass::AP);
  auto second = governor.try_acquire(WorkClass::AP);
  EXPECT_TRUE(first);
  EXPECT_TRUE(second);
  EXPECT_EQ(2u, governor.snapshot(WorkClass::AP).peak);
}
static bool wait_for_governor_queue(WorkGovernor &governor, size_t count) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (governor.snapshot(WorkClass::SYNC).waiting != count && std::chrono::steady_clock::now() < end)
    std::this_thread::yield();
  return governor.snapshot(WorkClass::SYNC).waiting == count;
}
TEST(RapidResourcesTest, CancelledHeadDoesNotBlockNextWaiter) {
  WorkGovernor governor;
  ASSERT_TRUE(governor.configure(IsolationMode::SOFT, {1, 1, 1}));
  auto active = governor.try_acquire(WorkClass::SYNC);
  std::atomic<bool> cancel{false};
  auto first =
      std::async(std::launch::async, [&] { return governor.acquire(WorkClass::SYNC, [&] { return cancel.load(); }); });
  EXPECT_TRUE(wait_for_governor_queue(governor, 1));
  auto second = std::async(std::launch::async, [&] { return governor.acquire(WorkClass::SYNC, [] { return false; }); });
  EXPECT_TRUE(wait_for_governor_queue(governor, 2));
  cancel.store(true);
  const bool cancelled = first.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  EXPECT_TRUE(cancelled);
  if (!cancelled) governor.stop();
  EXPECT_FALSE(first.get());
  active.reset();
  const bool ready = second.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  EXPECT_TRUE(ready);
  if (!ready) governor.stop();
  auto lease = second.get();
  EXPECT_TRUE(lease);
  lease.reset();
  EXPECT_EQ(0u, governor.snapshot(WorkClass::SYNC).active);
  EXPECT_EQ(0u, governor.snapshot(WorkClass::SYNC).waiting);
}
TEST(RapidResourcesTest, ShutdownWakesWaitersAndRejectsNewWork) {
  WorkGovernor governor;
  ASSERT_TRUE(governor.configure(IsolationMode::SOFT, {1, 1, 1}));
  auto active = governor.try_acquire(WorkClass::SYNC);
  auto waiter = std::async(std::launch::async, [&] { return governor.acquire(WorkClass::SYNC, [] { return false; }); });
  EXPECT_TRUE(wait_for_governor_queue(governor, 1));
  governor.stop();
  EXPECT_FALSE(waiter.get());
  EXPECT_FALSE(governor.try_acquire(WorkClass::AP));
  EXPECT_EQ(1u, governor.snapshot(WorkClass::SYNC).active);
  active.reset();
  EXPECT_EQ(0u, governor.snapshot(WorkClass::SYNC).active);
  EXPECT_EQ(0u, governor.snapshot(WorkClass::SYNC).waiting);
}
TEST(RapidResourcesTest, WaitingWorkIsGrantedInFifoOrder) {
  WorkGovernor governor;
  ASSERT_TRUE(governor.configure(IsolationMode::SOFT, {1, 1, 1}));
  auto active = governor.try_acquire(WorkClass::SYNC);
  auto first = std::async(std::launch::async, [&] { return governor.acquire(WorkClass::SYNC, [] { return false; }); });
  EXPECT_TRUE(wait_for_governor_queue(governor, 1));
  auto second = std::async(std::launch::async, [&] { return governor.acquire(WorkClass::SYNC, [] { return false; }); });
  EXPECT_TRUE(wait_for_governor_queue(governor, 2));
  active.reset();
  const bool ready = first.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  EXPECT_TRUE(ready);
  if (!ready) governor.stop();
  auto lease = first.get();
  EXPECT_TRUE(lease);
  EXPECT_EQ(std::future_status::timeout, second.wait_for(std::chrono::milliseconds(20)));
  lease.reset();
  governor.stop();  // Release/cancel race is legal; either result owns no leaked grant.
  auto next = second.get();
  next.reset();
  EXPECT_EQ(0u, governor.snapshot(WorkClass::SYNC).active);
}

TEST(RapidResourcesTest, PlanSharingLeavesRoomForParentOperators) {
  int query = 0;
  MemoryBudget budget(256, 64);
  std::vector<MemoryBudget::Reservation> leases;
  {
    PlanningMemoryScope scope(&query, 64, 8);
    for (int i = 0; i < 8; ++i) {
      leases.push_back(budget.reserve(&query, PlanningMemoryScope::limit_request(&query, 16)));
      EXPECT_EQ(8u, leases.back().bytes());
    }
    EXPECT_EQ(64u, budget.reserved());
    {
      PlanningMemoryScope nested(&query, 64, 1);
      EXPECT_EQ(8u, PlanningMemoryScope::limit_request(&query, 16));
    }
  }
  EXPECT_EQ(16u, PlanningMemoryScope::limit_request(&query, 16));
  leases.clear();
  EXPECT_EQ(0u, budget.reserved());
}

TEST(RapidResourcesTest, QueryAndGlobalReservationsShareOneLimit) {
  MemoryBudget budget(100, 60);
  int a = 0, b = 0;
  auto first = budget.reserve(&a, 40);
  auto second = budget.reserve(&a, 40);
  EXPECT_EQ(40u, first.bytes());
  EXPECT_EQ(20u, second.bytes());
  auto other = budget.reserve(&b, 60);
  EXPECT_EQ(40u, other.bytes());
  EXPECT_FALSE(budget.reserve(&b, 1));
  EXPECT_EQ(100u, budget.reserved());
  second.reset();
  EXPECT_EQ(80u, budget.reserved());
  EXPECT_EQ(20u, budget.reserve(&b, 30).bytes());
}

TEST(RapidResourcesTest, RejectedMinimumDoesNotConsumeCapacity) {
  MemoryBudget budget(100, 60);
  int query = 0;
  EXPECT_FALSE(budget.reserve(&query, 80, 64));
  EXPECT_EQ(0u, budget.reserved());
  EXPECT_EQ(60u, budget.reserve(&query, 60, 60).bytes());
  EXPECT_EQ(0u, budget.reserved());
}

TEST(RapidResourcesTest, LeaseMoveTransfersOwnershipExactlyOnce) {
  MemoryBudget budget(100, 100);
  int query = 0;
  auto first = budget.reserve(&query, 60);
  auto second = budget.reserve(&query, 40);
  second = std::move(first);
  EXPECT_EQ(60u, budget.reserved());
  EXPECT_EQ(0u, first.bytes());
  second.reset();
  EXPECT_EQ(0u, budget.reserved());
  EXPECT_EQ(100u, budget.reserve(&query, 100).bytes());
}

TEST(RapidResourcesTest, SpillFanoutTracksResidentDemandAndBoundsBadEstimates) {
  EXPECT_EQ(2u, initial_spill_fanout(1500, 1000));
  EXPECT_EQ(4u, initial_spill_fanout(1501, 1000));
  EXPECT_EQ(8u, initial_spill_fanout(5000, 1000));
  EXPECT_EQ(16u, initial_spill_fanout(1e30, 1000));
  EXPECT_EQ(16u, initial_spill_fanout(1, 0));
  EXPECT_EQ(16u, initial_spill_fanout(-1, 1000));
  EXPECT_EQ(16u, initial_spill_fanout(std::numeric_limits<double>::quiet_NaN(), 1000));
  size_t previous = 16;
  for (size_t budget = 1; budget <= 16384; budget *= 2) {
    const size_t fanout = initial_spill_fanout(8000, budget);
    EXPECT_EQ(0u, fanout & (fanout - 1));
    EXPECT_GE(fanout, 2u);
    EXPECT_LE(fanout, previous);
    previous = fanout;
  }
}

TEST(RapidResourcesTest, ResizingBudgetPreservesLiveGrantsAndRejectsUnsafeShrink) {
  MemoryBudget budget(100, 60);
  int q1 = 0, q2 = 0;
  auto first = budget.reserve(&q1, 60);
  auto second = budget.reserve(&q2, 40);
  EXPECT_FALSE(budget.set_limits(99, 100));
  EXPECT_FALSE(budget.set_limits(200, 59));
  EXPECT_EQ(0u, first.try_grow(1));  // rejected update changed neither limit
  ASSERT_TRUE(budget.set_limits(200, 120));
  EXPECT_EQ(60u, first.try_grow(80));
  EXPECT_EQ(160u, budget.reserved());
  EXPECT_EQ(120u, budget.reserved_for(&q1));
  first.release_bytes(100);
  ASSERT_TRUE(budget.set_limits(60, 40));
  EXPECT_EQ(0u, second.try_grow(1));
  first.reset();
  second.reset();
  EXPECT_EQ(0u, budget.reserved());
  EXPECT_EQ(0u, budget.active_grants());
}

class ReclaimingVictim final : public Evictable {
 public:
  explicit ReclaimingVictim(MemoryBudget::Reservation *grant = nullptr) : grant(grant) {}
  size_t Evict(size_t target) override {
    ++calls;
    requested = target;
    if (!grant) return 0;
    const size_t bytes = std::min(target, grant->bytes());
    grant->release_bytes(bytes);
    return bytes;
  }
  MemoryBudget::Reservation *grant;
  size_t calls{0}, requested{0};
};

TEST_F(RapidSystemPoolTest, ConstructorGrowthRespectsPlanningShare) {
  int query = 0;
  const size_t floor = system_memory_limits().operation;
  auto child = reserve_query_memory(&query, QueryMemoryOperator::kHashAggregate, floor);
  ASSERT_EQ(floor, child.bytes());
  {
    PlanningMemoryScope scope(&query, 2 * floor, 2);
    EXPECT_EQ(floor, grow_query_memory(child, QueryMemoryOperator::kHashAggregate, 2 * floor));
    auto parent = reserve_query_memory(&query, QueryMemoryOperator::kBatchTransport, floor);
    EXPECT_EQ(floor, parent.bytes());
  }
  EXPECT_EQ(2 * floor, grow_query_memory(child, QueryMemoryOperator::kHashAggregate, 2 * floor));
}

TEST_F(RapidSystemPoolTest, LookupGatherUsesOnlySpareQueryMemory) {
  int query = 0;
  const size_t floor = system_memory_limits().operation;
  auto lookup = reserve_query_memory(&query, QueryMemoryOperator::kNestedLoop, floor);
  auto build = reserve_query_memory(&query, QueryMemoryOperator::kHashJoin, floor);
  ReclaimingVictim victim(&build);
  register_evictable(&query, QueryMemoryOperator::kHashJoin, &victim);
  // The query limit is four floors. Grow into spare space, but leave
  // the hash build resident even if the next window would use more.
  EXPECT_EQ(2 * floor, grow_query_memory(lookup, QueryMemoryOperator::kNestedLoop, 2 * floor));
  EXPECT_EQ(3 * floor, grow_query_memory(lookup, QueryMemoryOperator::kNestedLoop, 4 * floor));
  EXPECT_EQ(3 * floor, grow_query_memory(lookup, QueryMemoryOperator::kNestedLoop, 4 * floor));
  EXPECT_EQ(0u, victim.calls);
  EXPECT_EQ(floor, build.bytes());
  unregister_evictable(&victim);
}

TEST_F(RapidSystemPoolTest, GrowthEvictsOnlyTheDeficitAndNeverTheRequester) {
  int query = 0;
  const size_t floor = system_memory_limits().operation;
  auto requester_grant = reserve_query_memory(&query, QueryMemoryOperator::kHashJoin, floor);
  auto victim_grant = reserve_query_memory(&query, QueryMemoryOperator::kHashAggregate, floor);
  ReclaimingVictim requester(&requester_grant), victim(&victim_grant);
  register_evictable(&query, QueryMemoryOperator::kHashJoin, &requester);
  register_evictable(&query, QueryMemoryOperator::kHashAggregate, &victim);
  EXPECT_EQ(2 * floor, grow_query_memory(requester_grant, QueryMemoryOperator::kHashJoin, 2 * floor, &requester));
  EXPECT_EQ(0u, victim.calls);
  // Query cap is four floors: one floor can be granted directly, and only
  // the remaining floor should be requested from this query's victim.
  EXPECT_EQ(4 * floor, grow_query_memory(requester_grant, QueryMemoryOperator::kHashJoin, 4 * floor, &requester));
  EXPECT_EQ(1u, victim.calls);
  EXPECT_EQ(floor, victim.requested);
  EXPECT_EQ(0u, requester.calls);
  EXPECT_EQ(0u, victim_grant.bytes());
  unregister_evictable(&victim);
  unregister_evictable(&requester);
}

TEST_F(RapidSystemPoolTest, DeferredEvictionDoesNotWaitOrEvictAnotherQuery) {
  int q1 = 0, q2 = 0;
  const size_t floor = system_memory_limits().operation;
  auto grant = reserve_query_memory(&q1, QueryMemoryOperator::kHashJoin, floor);
  EXPECT_EQ(4 * floor, grant.grow(4 * floor));
  ReclaimingVictim deferred, unrelated;
  register_evictable(&q1, QueryMemoryOperator::kHashAggregate, &deferred);
  register_evictable(&q2, QueryMemoryOperator::kHashAggregate, &unrelated);
  EXPECT_EQ(4 * floor, grow_query_memory(grant, QueryMemoryOperator::kHashJoin, 8 * floor));
  EXPECT_EQ(1u, deferred.calls);
  EXPECT_EQ(0u, unrelated.calls);
  unregister_evictable(&unrelated);
  unregister_evictable(&deferred);
}

TEST(RapidResourcesTest, ConcurrentOperatorsCannotDuplicateHeadroom) {
  MemoryBudget budget(4096, 1024);
  std::atomic<bool> violated{false};
  std::vector<std::thread> workers;
  int queries[16];
  for (auto &query : queries) {
    workers.emplace_back([&budget, &violated, key = &query] {
      for (int iteration = 0; iteration < 1000; ++iteration) {
        auto lease = budget.reserve(key, 1024, 1024);
        if (budget.reserved() > 4096) violated.store(true);
        std::this_thread::yield();
      }
    });
  }
  for (auto &worker : workers) worker.join();
  EXPECT_FALSE(violated.load());
  EXPECT_EQ(0u, budget.reserved());
}

TEST(RapidResourcesTest, ReallocationChargesBothBuffersAndPreservesOldValue) {
  BoundedMemoryResource resource(40, std::pmr::new_delete_resource());
  {
    std::pmr::vector<unsigned char> bytes(&resource);
    bytes.resize(16, 7);
    EXPECT_THROW(bytes.reserve(32), std::bad_alloc);
    EXPECT_EQ(16u, resource.used());
    ASSERT_EQ(16u, bytes.size());
    for (auto value : bytes) EXPECT_EQ(7, value);
    EXPECT_LE(resource.peak(), 40u);
  }
  EXPECT_EQ(0u, resource.used());
}

TEST(RapidResourcesTest, AuxiliaryContainersShareCapacityAndGrowthPeak) {
  BoundedMemoryResource resource(160, std::pmr::new_delete_resource());
  {
    std::pmr::vector<uint64_t> ordinals(&resource);
    std::pmr::vector<uint8_t> flags(&resource);
    ordinals.resize(8, 17);  // 64 bytes
    flags.resize(32, 1);
    // Retained replacement would fit, but the simultaneous old and new
    // allocations would require 192 bytes.
    EXPECT_THROW(ordinals.reserve(12), std::bad_alloc);
    EXPECT_EQ(96u, resource.used());
    EXPECT_EQ(8u, ordinals.size());
    for (auto ordinal : ordinals) EXPECT_EQ(17u, ordinal);
    // Returning a sibling's capacity makes the same growth legal.
    decltype(flags)(&resource).swap(flags);
    ordinals.reserve(12);
    EXPECT_EQ(96u, resource.used());
    EXPECT_EQ(160u, resource.peak());
  }
  EXPECT_EQ(0u, resource.used());
}

TEST(RapidResourcesTest, ConcurrentAuxiliaryRefusalReleasesOperatorGrants) {
  MemoryBudget budget(4096, 1024);
  std::atomic<bool> violated{false};
  int queries[8];
  std::vector<std::thread> workers;
  for (auto &query : queries) {
    workers.emplace_back([&budget, &violated, key = &query] {
      for (int iteration = 0; iteration < 100; ++iteration) {
        auto grant = budget.reserve(key, 1024, 1024);
        if (!grant) continue;
        BoundedMemoryResource auxiliary(grant.bytes() / 16, std::pmr::new_delete_resource());
        {
          std::pmr::vector<uint64_t> ordinals(&auxiliary);
          ordinals.resize(4, 23);
          try {
            ordinals.reserve(8);
            violated.store(true);
          } catch (const std::bad_alloc &) {
            if (auxiliary.used() != 32 || ordinals.size() != 4 || ordinals[0] != 23) violated.store(true);
          }
        }
        if (auxiliary.used() != 0 || auxiliary.peak() > grant.bytes() / 16 || budget.reserved() > 4096)
          violated.store(true);
      }
    });
  }
  for (auto &worker : workers) worker.join();
  EXPECT_FALSE(violated.load());
  EXPECT_EQ(0u, budget.reserved());
}

TEST(RapidResourcesTest, ExternalChargesCompeteWithAllocatorBuffers) {
  BoundedMemoryResource resource(96, std::pmr::new_delete_resource());
  {
    BoundedMemoryResource::Reservation external(&resource, 64);
    std::pmr::vector<unsigned char> bytes(&resource);
    bytes.resize(16, 9);
    EXPECT_THROW(bytes.reserve(32), std::bad_alloc);
    EXPECT_EQ(80u, resource.used());
    BoundedMemoryResource::Reservation moved(std::move(external));
    EXPECT_EQ(80u, resource.used());
    moved.reset();
    bytes.reserve(32);
    EXPECT_EQ(32u, resource.used());
  }
  EXPECT_EQ(0u, resource.used());
}

TEST(RapidResourcesTest, ColumnGrowthRefusalPreservesRowsAndMovesCharge) {
  Field_long field(11, true, "value", false);
  const size_t old_bytes = 16 + 1 + sizeof(bit_array_t);
  const size_t replacement = 32 + 1 + sizeof(bit_array_t);
  BoundedMemoryResource resource(old_bytes + replacement - 1, std::pmr::new_delete_resource());
  {
    Executor::ColumnChunk column(&field, 4, sizeof(int32_t), &resource);
    int32_t value = 73;
    ASSERT_TRUE(column.add(reinterpret_cast<const uchar *>(&value), sizeof(value), false));
    ASSERT_TRUE(column.add(nullptr, 0, true));
    EXPECT_FALSE(column.grow(8));
    EXPECT_EQ(old_bytes, resource.used());
    EXPECT_EQ(4u, column.capacity());
    EXPECT_EQ(2u, column.size());
    int32_t restored;
    std::memcpy(&restored, column.data_fast(0), sizeof(restored));
    EXPECT_EQ(73, restored);
    EXPECT_TRUE(column.nullable_fast(1));
    Executor::ColumnChunk moved(std::move(column));
    EXPECT_EQ(old_bytes, resource.used());
    EXPECT_EQ(2u, moved.size());
    {
      Executor::ColumnChunk copy(moved);
      EXPECT_EQ(2 * old_bytes, resource.used());
      EXPECT_TRUE(copy.nullable_fast(1));
    }
    EXPECT_EQ(old_bytes, resource.used());
  }
  EXPECT_EQ(0u, resource.used());
}

TEST(RapidResourcesTest, ExplicitAllocationDistinguishesBudgetAndUpstreamFailure) {
  BoundedMemoryResource resource(16, std::pmr::null_memory_resource());
  EXPECT_EQ(nullptr, resource.try_allocate(17));
  EXPECT_EQ(AllocationFailure::kBudgetExhausted, resource.last_failure());
  EXPECT_EQ(nullptr, resource.try_allocate(8));
  EXPECT_EQ(AllocationFailure::kPoolExhausted, resource.last_failure());
  EXPECT_EQ(0u, resource.used());
  EXPECT_EQ(0u, resource.peak());
  std::pmr::vector<char> buffer(&resource);
  EXPECT_FALSE(Utils::Reserve(buffer, 17));
  EXPECT_EQ(AllocationFailure::kBudgetExhausted, resource.last_failure());
  EXPECT_FALSE(Utils::Reserve(buffer, 8));
  EXPECT_EQ(AllocationFailure::kPoolExhausted, resource.last_failure());
}

TEST(RapidResourcesTest, AppendGrowthIsAmortizedAndPreservesValues) {
  BoundedMemoryResource resource(1 << 20, std::pmr::new_delete_resource());
  std::pmr::vector<size_t> groups(&resource);
  size_t reallocations = 0;
  for (size_t i = 0; i < 4096; ++i) {
    const size_t capacity = groups.capacity();
    ASSERT_TRUE(Utils::Grow(groups, i + 1));
    reallocations += groups.capacity() != capacity;
    groups.push_back(i);
  }
  EXPECT_LE(reallocations, 13u);
  for (size_t i = 0; i < groups.size(); ++i) EXPECT_EQ(i, groups[i]);
}

TEST(RapidResourcesTest, BudgetedBitArrayRefusalPreservesBitsAndMoveReleasesCharge) {
  BoundedMemoryResource resource(31, std::pmr::new_delete_resource());
  {
    bit_array_t bits(resource);
    ASSERT_TRUE(bits.grow(1));
    ASSERT_EQ(64u, bits.rows);
    Utils::Util::bit_array_set(&bits, 0);
    Utils::Util::bit_array_set(&bits, 63);
    EXPECT_EQ(8u, resource.used());
    EXPECT_FALSE(bits.grow(65));  // 8 live bytes + 24 replacement bytes > 31.
    EXPECT_EQ(AllocationFailure::kBudgetExhausted, resource.last_failure());
    EXPECT_EQ(64u, bits.rows);
    EXPECT_TRUE(Utils::Util::bit_array_get(&bits, 0));
    EXPECT_TRUE(Utils::Util::bit_array_get(&bits, 63));
    EXPECT_EQ(8u, resource.used());
    resource.set_limit(32);
    ASSERT_TRUE(bits.grow(65));
    EXPECT_TRUE(Utils::Util::bit_array_get(&bits, 63));
    EXPECT_FALSE(Utils::Util::bit_array_get(&bits, 64));
    EXPECT_EQ(24u, resource.used());
    bit_array_t moved(std::move(bits));
    EXPECT_EQ(nullptr, bits.data);
    moved.reset();
    EXPECT_FALSE(Utils::Util::bit_array_get(&moved, 63));
    EXPECT_FALSE(moved.grow(SIZE_MAX));
  }
  EXPECT_EQ(0u, resource.used());
}

TEST(RapidResourcesTest, FailedColumnRemainsExplicitlyFailed) {
  Field_long field(11, true, "value", false);
  BoundedMemoryResource resource(0, std::pmr::new_delete_resource());
  Executor::ColumnChunk column(&field, 4, sizeof(int32_t), &resource);
  EXPECT_TRUE(column.failed());
  EXPECT_FALSE(column.valid());
  EXPECT_FALSE(column.add(nullptr, 0, true));
  EXPECT_EQ(0u, column.size());
  EXPECT_EQ(AllocationFailure::kBudgetExhausted, resource.last_failure());
}

TEST(RapidResourcesTest, PackedRowGrowthRefusalKeepsChargedBuffer) {
  BoundedMemoryResource resource(96, std::pmr::new_delete_resource());
  {
    std::pmr::vector<char> storage(&resource);
    String row;
    Executor::PrepareBudgetedString(&row, &storage, 32);
    ASSERT_EQ(48u, resource.used());
    ASSERT_FALSE(row.append("row", 3));
    EXPECT_FALSE(Executor::PrepareBudgetedString(&row, &storage, 64));
    EXPECT_EQ(48u, resource.used());
    EXPECT_EQ(3u, row.length());
    EXPECT_EQ(0, std::memcmp(row.ptr(), "row", 3));
  }
  EXPECT_EQ(0u, resource.used());
}

TEST(RapidResourcesTest, UpstreamFailureRollsBackChargeAndKeepsLiveVector) {
  class FailingResource final : public std::pmr::memory_resource {
   public:
    bool fail{false};

   private:
    void *do_allocate(size_t bytes, size_t alignment) override {
      if (fail) throw std::bad_alloc();
      return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void *pointer, size_t bytes, size_t alignment) override {
      std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
  } upstream;
  BoundedMemoryResource resource(128, &upstream);
  {
    std::pmr::vector<uint64_t> rows(&resource);
    rows.resize(4, 41);
    upstream.fail = true;
    EXPECT_THROW(rows.reserve(8), std::bad_alloc);
    EXPECT_EQ(32u, resource.used());
    EXPECT_EQ(4u, rows.size());
    EXPECT_EQ(41u, rows[0]);
    upstream.fail = false;
    rows.reserve(8);
    EXPECT_EQ(64u, resource.used());
  }
  EXPECT_EQ(0u, resource.used());
}

TEST(RapidResourcesTest, FailedAllocationUnwindsReservation) {
  MemoryBudget budget(64, 64);
  int query = 0;
  EXPECT_THROW(
      {
        auto lease = budget.reserve(&query, 64);
        BoundedMemoryResource resource(lease.bytes(), std::pmr::new_delete_resource());
        std::pmr::vector<unsigned char> bytes(&resource);
        bytes.resize(65);
      },
      std::bad_alloc);
  EXPECT_EQ(0u, budget.reserved());
}
}  // namespace ShannonBase::ResMgmt

namespace ShannonBase::Imcs {
TEST(MaintenanceWaitTest, ShorteningRestartsDeadline) {
  using namespace std::chrono_literals;
  MaintenanceWait timer(10s);
  std::atomic<bool> expired{false};
  std::promise<void> waiting;
  std::thread waiter([&] { expired = timer.wait([&] { waiting.set_value(); }); });
  waiting.get_future().wait();
  timer.set_interval(10ms);
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (!expired && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  EXPECT_TRUE(expired);
  timer.stop();
  waiter.join();
}

TEST(MaintenanceWaitTest, LengtheningDoesNotRunAtOldDeadline) {
  using namespace std::chrono_literals;
  MaintenanceWait timer(50ms);
  std::atomic<bool> expired{false};
  std::promise<void> waiting;
  std::thread waiter([&] { expired = timer.wait([&] { waiting.set_value(); }); });
  waiting.get_future().wait();
  timer.set_interval(10s);
  std::this_thread::sleep_for(100ms);
  EXPECT_FALSE(expired);
  timer.stop();
  waiter.join();
  EXPECT_FALSE(expired);
}

TEST(MaintenanceWaitTest, ConfiguredStartupAndRestartUseCurrentInterval) {
  using namespace std::chrono_literals;
  MaintenanceWait timer(10s);
  timer.set_interval(1ms);
  timer.start();
  EXPECT_EQ(1ms, timer.interval());
  EXPECT_TRUE(timer.wait());
  timer.stop();
  EXPECT_FALSE(timer.wait());
  timer.set_interval(2ms);
  timer.start();
  EXPECT_TRUE(timer.wait());
  timer.stop();
}
}  // namespace ShannonBase::Imcs

namespace ShannonBase::ResMgmt {
TEST(RapidAutoResourcesTest, InsufficientPhysicalCoresUseSoftwareAdmission) {
  std::vector<CpuTopologyEntry> topology;
  for (unsigned cpu = 0; cpu < 8; ++cpu) topology.push_back({cpu, 0, int(cpu / 2)});
  EXPECT_FALSE(make_auto_cpu_plan(topology, {4, 2, 1}).available);
}
TEST(RapidAutoResourcesTest, SmtSiblingsStayTogetherAndTpGetsPriority) {
  std::vector<CpuTopologyEntry> topology;
  for (unsigned cpu = 0; cpu < 24; ++cpu) topology.push_back({cpu, 0, int(cpu / 2)});
  auto plan = make_auto_cpu_plan(topology, {4, 2, 1});
  ASSERT_TRUE(plan.available);
  EXPECT_EQ(16u, plan.cpus[0].size());
  EXPECT_EQ(4u, plan.cpus[1].size());
  EXPECT_EQ(2u, plan.cpus[2].size());
  EXPECT_EQ(2u, plan.cpus[3].size());
  for (const auto &cpus : plan.cpus) {
    for (auto cpu : cpus) EXPECT_NE(cpus.end(), std::find(cpus.begin(), cpus.end(), cpu ^ 1));
  }
  EXPECT_EQ((std::array<size_t, 3>{2, 2, 1}), plan.limits);
}
TEST(RapidAutoResourcesTest, SparseCpuIdsAndPackagesRemainDistinct) {
  const std::vector<CpuTopologyEntry> topology{{3, 0, 0}, {9, 0, 1}, {21, 1, 0}, {32, 1, 1}, {47, 2, 0}};
  auto plan = make_auto_cpu_plan(topology, {4, 2, 1});
  ASSERT_TRUE(plan.available);
  EXPECT_EQ((std::vector<unsigned>{3, 9}), plan.cpus[0]);
  EXPECT_EQ((std::vector<unsigned>{21}), plan.cpus[1]);
  EXPECT_EQ((std::vector<unsigned>{32}), plan.cpus[2]);
  EXPECT_EQ((std::vector<unsigned>{47}), plan.cpus[3]);
  EXPECT_EQ((std::array<size_t, 3>{1, 2, 1}), plan.limits);
}
TEST(RapidAutoResourcesTest, ExplicitBudgetsAreUpperBounds) {
  std::vector<CpuTopologyEntry> topology;
  for (unsigned cpu = 0; cpu < 48; ++cpu) topology.push_back({cpu, 0, int(cpu)});
  EXPECT_EQ((std::array<size_t, 3>{1, 1, 1}), make_auto_cpu_plan(topology, {1, 1, 1}).limits);
}
TEST(RapidAutoResourcesTest, AutoAdmissionRejectsAndReleasesExcessQueries) {
  WorkGovernor governor;
  ASSERT_TRUE(governor.configure(IsolationMode::AUTO, {1, 1, 1}));
  auto active = governor.try_acquire(WorkClass::AP);
  ASSERT_TRUE(active);
  EXPECT_FALSE(governor.idle());
  EXPECT_FALSE(governor.try_acquire(WorkClass::AP));
  active.reset();
  EXPECT_TRUE(governor.idle());
  EXPECT_TRUE(governor.try_acquire(WorkClass::AP));
}
}  // namespace ShannonBase::ResMgmt

namespace ShannonBase::ResMgmt {
TEST(RapidAutoResourcesTest, ReconfigurationCanPauseAdmissionUntilSetupFinishes) {
  WorkGovernor governor;
  ASSERT_TRUE(governor.configure(IsolationMode::AUTO, {1, 1, 1}, false));
  EXPECT_TRUE(governor.stopping());
  EXPECT_FALSE(governor.try_acquire(WorkClass::AP));
  ASSERT_TRUE(governor.configure(IsolationMode::AUTO, {1, 1, 1}));
  EXPECT_FALSE(governor.stopping());
  EXPECT_TRUE(governor.try_acquire(WorkClass::AP));
}
}  // namespace ShannonBase::ResMgmt

namespace ShannonBase::ResMgmt {
TEST(RapidResourcesTest, ParallelWorkerAdmissionGrantsAvailableLanes) {
  WorkGovernor governor;
  ASSERT_TRUE(governor.configure_parallel_limit(6));
  auto first = governor.try_acquire_parallel_workers(3);
  ASSERT_TRUE(first);
  EXPECT_FALSE(governor.try_acquire_parallel_workers(8));
  auto second = governor.try_acquire_parallel_workers(8, 2);
  EXPECT_EQ(3u, second.size());
  EXPECT_EQ(6u, governor.parallel_snapshot().active);
  second.reset();
  auto third = governor.try_acquire_parallel_workers(2);
  EXPECT_FALSE(governor.try_acquire_parallel_workers(8, 2));
  EXPECT_EQ(5u, governor.parallel_snapshot().active);
}

TEST(RapidResourcesTest, ParallelWorkerAdmissionIsGlobalAndNonblockingEvenWhenOff) {
  WorkGovernor governor;
  ASSERT_TRUE(governor.configure(IsolationMode::OFF, {4, 2, 1}));
  ASSERT_TRUE(governor.configure_parallel_limit(8));
  {
    auto first = governor.try_acquire_parallel_workers(4);
    ASSERT_TRUE(first);
    auto second = governor.try_acquire_parallel_workers(4);
    ASSERT_TRUE(second);
    EXPECT_FALSE(governor.try_acquire_parallel_workers(2));
    EXPECT_FALSE(governor.configure_parallel_limit(1));
    EXPECT_EQ(8u, governor.parallel_snapshot().active);
    auto moved = std::move(first);
    EXPECT_FALSE(first);
    EXPECT_EQ(0u, first.size());
    EXPECT_EQ(4u, moved.size());
    EXPECT_EQ(8u, governor.parallel_snapshot().active);
    moved.reset();
    EXPECT_EQ(0u, moved.size());
    EXPECT_EQ(4u, governor.parallel_snapshot().active);
    EXPECT_TRUE(governor.try_acquire_parallel_workers(2));
  }
  EXPECT_EQ(0u, governor.parallel_snapshot().active);
  EXPECT_EQ(8u, governor.parallel_snapshot().peak);
  const auto rejected = governor.parallel_snapshot().rejected;
  EXPECT_FALSE(governor.try_acquire_parallel_workers(0));
  EXPECT_EQ(rejected, governor.parallel_snapshot().rejected);
  EXPECT_TRUE(governor.configure_parallel_limit(2));
  EXPECT_FALSE(governor.try_acquire_parallel_workers(std::numeric_limits<size_t>::max()));
  EXPECT_EQ(rejected + 1, governor.parallel_snapshot().rejected);
  governor.stop();
  EXPECT_FALSE(governor.try_acquire_parallel_workers(2));
  EXPECT_EQ(rejected + 1, governor.parallel_snapshot().rejected);
}

class BlockedSource final : public Executor::Parallel::ParallelSource {
 public:
  size_t MaxThreads() const override { return 5; }
  uint64_t MaxOrdinal() const override { return last; }

  std::unique_ptr<Executor::Parallel::LocalSourceState> CreateLocalState(
      Executor::Parallel::ExecutionContext &) override {
    return std::make_unique<LocalState>(*this);
  }

  uint64_t last{19999};
  size_t calls{0};
  std::shared_ptr<Executor::Parallel::PipelineEvent> event;

 private:
  class LocalState final : public Executor::Parallel::LocalSourceState {
   public:
    explicit LocalState(BlockedSource &source) : m_source(source) {}
    Executor::Parallel::ParallelResultType GetData(Executor::Parallel::ExecutionContext &context,
                                                    Executor::DataChunk &) override {
      using Executor::Parallel::ParallelResultType;
      // A second pull without a wake-up would spin on a real blocked source.
      if (++m_source.calls != 1) return ParallelResultType::kFinished;
      return m_source.event ? context.BlockOn(m_source.event) : ParallelResultType::kBlocked;
    }

   private:
    BlockedSource &m_source;
  };
};

TEST_F(RapidSystemPoolTest, ParallelSourceCapsWorkersByRowsAndClaims) {
  using Executor::Parallel::WorkersForSource;
  BlockedSource source;
  EXPECT_EQ(0U, WorkersForSource(source, 0));
  EXPECT_EQ(2U, WorkersForSource(source, 2));
  EXPECT_EQ(4U, WorkersForSource(source, 12));
  source.last = 8190;
  EXPECT_EQ(1U, WorkersForSource(source, 12));
  source.last = 8191;
  EXPECT_EQ(2U, WorkersForSource(source, 12));
  source.last = UINT64_MAX;
  EXPECT_EQ(5U, WorkersForSource(source, 12));
}

TEST_F(RapidSystemPoolTest, SynchronousSourceDoesNotSpinWhenBlocked) {
  BlockedSource source;
  BoundedMemoryResource memory(1024);
  const std::atomic<bool> cancelled{false};
  EXPECT_EQ(Executor::Parallel::ParallelResult::kSerialRetry, source.Execute(nullptr, &memory, cancelled, {}));
  EXPECT_EQ(1U, source.calls);
}

TEST_F(RapidSystemPoolTest, SourceResumesAfterCompletion) {
  BlockedSource source;
  source.event = std::make_shared<Executor::Parallel::PipelineEvent>();
  source.event->Signal();
  BoundedMemoryResource memory(1024);
  const std::atomic<bool> cancelled{false};
  EXPECT_EQ(Executor::Parallel::ParallelResult::kSuccess, source.Execute(nullptr, &memory, cancelled, {}));
  EXPECT_EQ(2U, source.calls);
}

TEST(RapidPipelineScheduler, RequeuesBlockedTaskBehindRunnableWork) {
  using namespace Executor::Parallel;
  PipelineScheduler scheduler(3);
  ExecutionContext context;
  auto ready = std::make_shared<PipelineEvent>();
  std::vector<size_t> order;
  bool resumed = false;
  EXPECT_EQ(ParallelResult::kSuccess, scheduler.Drain(context, [&](size_t slot, ExecutionContext &ctx) {
    order.push_back(slot);
    if (slot == 0 && !resumed) {
      resumed = true;
      return ctx.BlockOn(ready);
    }
    if (slot == 1) {
      ready->Signal();
      ready->Signal();
    }
    return ParallelResultType::kFinished;
  }));
  EXPECT_EQ((std::vector<size_t>{0, 1, 2, 0}), order);
}

TEST(RapidPipelineScheduler, EarlyNotificationAndLateCancellation) {
  using namespace Executor::Parallel;
  auto ready = std::make_shared<PipelineEvent>();
  ready->Signal();
  std::atomic<bool> cancelled{false};
  ExecutionContext context{nullptr, nullptr, &cancelled};
  size_t calls = 0;
  PipelineScheduler scheduler(1);
  EXPECT_EQ(ParallelResult::kSuccess, scheduler.Drain(context, [&](size_t, ExecutionContext &ctx) {
    return ++calls == 1 ? ctx.BlockOn(ready) : ParallelResultType::kFinished;
  }));
  EXPECT_EQ(2U, calls);

  auto late = std::make_shared<PipelineEvent>();
  {
    PipelineScheduler stopped(1);
    stopped.Drain(context, [&](size_t, ExecutionContext &ctx) {
      cancelled = true;
      return ctx.BlockOn(late);
    });
  }
  late->Signal();  // The cancelled statement has already destroyed its ready queue.
}

TEST(RapidPipelineScheduler, AsyncCompletionPreservesLocalCursor) {
  using namespace Executor::Parallel;
  PipelineScheduler scheduler(2);
  auto ready = std::make_shared<PipelineEvent>();
  std::promise<void> waiting;
  auto start = waiting.get_future();
  std::thread io([&] {
    start.wait();
    ready->Signal();
  });
  ExecutionContext context;
  size_t calls = 0;
  EXPECT_EQ(ParallelResult::kSuccess, scheduler.Drain(context, [&](size_t slot, ExecutionContext &ctx) {
    if (slot == 1) waiting.set_value();
    if (!slot && ++calls == 1) return ctx.BlockOn(ready);
    return ParallelResultType::kFinished;
  }));
  io.join();
  EXPECT_EQ(2U, calls);
}

class BudgetParallelSource final : public Executor::Parallel::ParallelSource {
 public:
  size_t MaxThreads() const override { return 2; }
  uint64_t MaxOrdinal() const override { return 1; }
  std::unique_ptr<Executor::Parallel::LocalSourceState> CreateLocalState(
      Executor::Parallel::ExecutionContext &context) override;

 private:
  class LocalState;
};

class BudgetParallelSource::LocalState final : public Executor::Parallel::LocalSourceState {
 public:
  explicit LocalState(BoundedMemoryResource *memory) : m_memory(memory) {}

  Executor::Parallel::ParallelResultType GetData(Executor::Parallel::ExecutionContext &context,
                                               Executor::DataChunk &) override {
    // A refusal is a return value, never an exception: the resource records why.
    if (m_memory->try_allocate(4096) == nullptr) {
      context.Fail();
      return Executor::Parallel::ParallelResultType::kFinished;
    }
    return Executor::Parallel::ParallelResultType::kFinished;
  }

 private:
  BoundedMemoryResource *m_memory;
};

std::unique_ptr<Executor::Parallel::LocalSourceState> BudgetParallelSource::CreateLocalState(
    Executor::Parallel::ExecutionContext &context) {
  return std::make_unique<LocalState>(context.memory);
}

TEST_F(RapidSystemPoolTest, ParallelBudgetRefusalRetriesButPoolExhaustionIsFatal) {
  using Executor::Parallel::ParallelResult;
  std::atomic<bool> cancelled{false};
  BudgetParallelSource source;
  BoundedMemoryResource too_small(1024);
  EXPECT_EQ(source.Execute(nullptr, &too_small, cancelled, {}), ParallelResult::kSerialRetry);
  EXPECT_EQ(0u, too_small.used());
  BudgetParallelSource stopped;
  cancelled = true;
  EXPECT_EQ(stopped.Execute(nullptr, &too_small, cancelled, {}), ParallelResult::kSuccess);
  cancelled = false;
  auto occupied = allocate_system_buffer(system_pool_stats().capacity);
  ASSERT_TRUE(occupied);
  BoundedMemoryResource enough(8192);
  BudgetParallelSource no_pool;
  EXPECT_EQ(no_pool.Execute(nullptr, &enough, cancelled, {}), ParallelResult::kError);
}
}  // namespace ShannonBase::ResMgmt
