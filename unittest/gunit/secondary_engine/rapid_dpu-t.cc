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

#include "storage/rapid_engine/dpu/dispatch.h"

#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#ifdef SHANNONBASE_RAPID_DPU_CUDA
#include "storage/rapid_engine/dpu/cuda/cuda_backend.h"
#endif

namespace ShannonBase {
namespace Dpu {
namespace {
#ifdef SHANNONBASE_RAPID_DPU_CUDA
TEST(RapidDpuCuda, CountBudgetAndRecoveryAfterCopyError) {
  auto backend = CreateCudaBackend();
  if (!backend) GTEST_SKIP() << "Requires a CUDA device";

  constexpr size_t rows = 4096;
  std::vector<uint8_t> values(rows), bitmap(rows / 8);
  bitmap.front() = 1;
  ColumnView column{values.data(), bitmap.data(), rows, 1, ElementType::UINT8};
  size_t limit = bitmap.size() + 16 * sizeof(uint64_t);
  KernelRequest request{KernelId::COUNT_NON_NULL, &column, 1, {}, ElementType::UINT64};
  request.memory = {&limit, [](void *p, size_t bytes) { return bytes <= *static_cast<size_t *>(p); }, [](void *) {}};
  uint64_t answer = 99;
  bool is_null = true;
  KernelResult result{&answer, sizeof(answer), &is_null};
  --limit;
  EXPECT_EQ(Status::DECLINED_BUDGET, backend->Execute(request, result));
  EXPECT_EQ(99U, answer);
  EXPECT_TRUE(is_null);
  ++limit;

  for (bool copy_in : {true, false}) {
    if (copy_in) {
      ASSERT_FALSE(backend->CopyIn(nullptr, &answer, sizeof(answer)));
    } else {
      ASSERT_FALSE(backend->CopyOut(&answer, nullptr, sizeof(answer)));
    }
    ASSERT_EQ(Status::OK, backend->Execute(request, result));
    EXPECT_EQ(rows - 1, answer);
    EXPECT_FALSE(is_null);
  }
}
#endif

class TestBackend final : public DeviceBackend {
 public:
  TestBackend() { m_capabilities.kind = BackendKind::OTHER; }
  const Capabilities &capabilities() const override { return m_capabilities; }
  bool Supports(const KernelRequest &request) const override { return request.kernel == KernelId::COUNT_NON_NULL; }
  DispatchCost EstimateCost(const KernelRequest &) const override { return estimate; }
  void ObserveExecution(const KernelRequest &, double elapsed_ns) override {
    EXPECT_GT(elapsed_ns, 0);
    ++observations;
  }
  Status Execute(const KernelRequest &request, const KernelResult &result) override {
    ++calls;
    entered.store(true);
    while (hold.load()) std::this_thread::yield();
    if (decline != Status::OK) return decline;
    const uint64_t rows = request.inputs[0].rows;
    std::memcpy(result.out, &rows, sizeof(rows));
    return fail ? Status::ERROR : Status::OK;
  }
  void *Allocate(size_t) override { return nullptr; }
  void Deallocate(void *) override {}
  bool CopyIn(void *, const void *, size_t) override { return false; }
  bool CopyOut(void *, const void *, size_t) override { return false; }
  bool Synchronize() override { return true; }

  DispatchCost estimate{100, 10};
  std::atomic<unsigned> calls{0}, observations{0};
  std::atomic<bool> entered{false}, hold{false};
  bool fail{false};
  Status decline{Status::OK};

 private:
  Capabilities m_capabilities;
};

TEST(RapidDpu, AutomaticDiscoveryAndCpuFallback) {
  auto &dispatcher = DeviceDispatcher::Instance();
  uint8_t data = 0;
  ColumnView column{&data, nullptr, 4096, 1, ElementType::UINT8};
  KernelRequest request;
  request.kernel = KernelId::COUNT_NON_NULL;
  request.inputs = &column;
  request.input_count = 1;
  request.result_type = ElementType::UINT64;
  uint64_t answer = 99;
  KernelResult result{&answer, sizeof(answer)};

  // A missing device is a normal CPU-only startup, including discovery failure.
  ASSERT_EQ(1U, dispatcher.BackendCount());
  EXPECT_FALSE(dispatcher.RegisterBackend(nullptr));
  dispatcher.ConfigureAutomaticPolicy();
  EXPECT_FALSE(dispatcher.GetPolicy().enabled);
  EXPECT_EQ(Status::UNCLAIMED, dispatcher.Execute(request, result));
  EXPECT_EQ(99U, answer);

  auto backend = std::make_unique<TestBackend>();
  auto *device = backend.get();
  ASSERT_TRUE(dispatcher.RegisterBackend(std::move(backend)));
  dispatcher.ConfigureAutomaticPolicy();
  EXPECT_TRUE(dispatcher.GetPolicy().enabled);
  ASSERT_EQ(kDefaultDeviceMinRows, dispatcher.GetPolicy().min_rows);

  // Small batches and unsupported operations preserve the host output buffer.
  column.rows = kDefaultDeviceMinRows - 1;
  EXPECT_EQ(Status::UNCLAIMED, dispatcher.Execute(request, result));
  EXPECT_EQ(99U, answer);
  EXPECT_EQ(0U, device->calls.load());
  column.rows = 4096;
  request.kernel = KernelId::MIN;
  EXPECT_EQ(Status::UNCLAIMED, dispatcher.Execute(request, result));
  EXPECT_EQ(99U, answer);
  EXPECT_EQ(0U, device->calls.load());

  request.kernel = KernelId::COUNT_NON_NULL;
  EXPECT_EQ(Status::OK, dispatcher.Execute(request, result));
  EXPECT_EQ(4096U, answer);
  EXPECT_EQ(1U, device->calls.load());

  // Being enabled and above the row floor is insufficient: missing estimates,
  // slower devices and insufficient benefit all preserve the CPU result.
  column.rows = 1U << 20;
  for (DispatchCost cost : {DispatchCost{}, DispatchCost{100, 200}, DispatchCost{125, 100}}) {
    device->estimate = cost;
    answer = 99;
    EXPECT_EQ(Status::UNCLAIMED, dispatcher.Execute(request, result));
    EXPECT_EQ(99U, answer);
    EXPECT_EQ(1U, device->calls.load());
  }
  EXPECT_EQ(3U, dispatcher.Counters().refused_cost);
  device->estimate = {100, 10};

  EXPECT_EQ(1U, device->observations.load());

  // Reapplying startup policy retains the backend and restores internal limits.
  dispatcher.SetPolicy({false, 1});
  dispatcher.ConfigureAutomaticPolicy();
  EXPECT_TRUE(dispatcher.GetPolicy().enabled);
  EXPECT_EQ(kDefaultDeviceMinRows, dispatcher.GetPolicy().min_rows);
  EXPECT_EQ(2U, dispatcher.BackendCount());

  // A claimed kernel error must still fail instead of retrying partial output.
  device->fail = true;
  EXPECT_EQ(Status::ERROR, dispatcher.Execute(request, result));
  EXPECT_EQ(2U, device->calls.load());
  EXPECT_EQ(1U, dispatcher.Counters().failed);
  EXPECT_EQ(0U, device->ActiveCalls());
  device->fail = false;

  answer = 99;
  bool is_null = true;
  result.is_null = &is_null;
  for (auto reason : {Status::DECLINED_BUDGET, Status::DECLINED_MEMORY, Status::DECLINED_DEVICE}) {
    device->decline = reason;
    EXPECT_EQ(Status::UNCLAIMED, dispatcher.Execute(request, result));
    EXPECT_EQ(99U, answer);
    EXPECT_TRUE(is_null);
  }
  EXPECT_EQ(3U, dispatcher.Counters().declined);
  EXPECT_EQ(1U, dispatcher.Counters().declined_budget);
  EXPECT_EQ(1U, dispatcher.Counters().declined_memory);
  EXPECT_EQ(1U, dispatcher.Counters().declined_device);
  EXPECT_EQ(1U, dispatcher.Counters().failed);
  EXPECT_EQ(0U, device->ActiveCalls());
  device->decline = Status::OK;

  // Cost includes calls already dispatched to this backend. A marginally
  // profitable operation stays on CPU while another call occupies the device.
  device->estimate = {150, 100};
  device->hold.store(true);
  device->entered.store(false);
  Status first = Status::ERROR;
  std::thread worker([&] { first = dispatcher.Execute(request, result); });
  struct Join {
    TestBackend *backend;
    std::thread &worker;
    ~Join() {
      backend->hold.store(false);
      worker.join();
    }
  };
  {
    Join join{device, worker};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!device->entered.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    EXPECT_TRUE(device->entered.load());
    if (device->entered.load()) {
      uint64_t second_answer = 99;
      EXPECT_EQ(Status::UNCLAIMED, dispatcher.Execute(request, {&second_answer, sizeof(second_answer)}));
      EXPECT_EQ(99U, second_answer);
    }
  }
  EXPECT_EQ(Status::OK, first);
  EXPECT_EQ(0U, device->ActiveCalls());

  auto faster = std::make_unique<TestBackend>();
  auto *preferred = faster.get();
  preferred->estimate = {150, 1};
  ASSERT_TRUE(dispatcher.RegisterBackend(std::move(faster)));
  EXPECT_EQ(Status::OK, dispatcher.Execute(request, result));
  EXPECT_EQ(1U, preferred->calls.load());
  dispatcher.ConfigureAutomaticPolicy(false);
  EXPECT_FALSE(dispatcher.GetPolicy().enabled);
  EXPECT_EQ(Status::UNCLAIMED, dispatcher.Execute(request, result));
}
TEST(RapidDpuCost, ContentionFadesWithoutSuccessfulDispatches) {
  DeviceSlowdown slowdown;
  const auto start = DeviceSlowdown::Clock::time_point{};
  const DispatchCost base{150, 100};
  slowdown.observe(4.0, start);
  EXPECT_FALSE((DispatchCost{base.cpu_ns, base.device_ns * slowdown.factor(start)}.PreferDevice()));
  const auto later = start + std::chrono::seconds(30);
  EXPECT_TRUE((DispatchCost{base.cpu_ns, base.device_ns * slowdown.factor(later)}.PreferDevice()));
}

TEST(RapidDpuCost, ConservativeEstimatesAndLoad) {
  EXPECT_FALSE((DispatchCost{}).PreferDevice());
  EXPECT_FALSE((DispatchCost{100, 200}).PreferDevice());
  EXPECT_FALSE((DispatchCost{125, 100}).PreferDevice());
  EXPECT_TRUE((DispatchCost{150, 100}).PreferDevice());
  EXPECT_FALSE((DispatchCost{150, 100}).PreferDevice(1));
  EXPECT_FALSE((DispatchCost{std::numeric_limits<double>::infinity(), 10}).PreferDevice());
  EXPECT_FALSE((DispatchCost{100, std::numeric_limits<double>::quiet_NaN()}).PreferDevice());
  EXPECT_FALSE((DispatchCost{100, -1}).PreferDevice());
}

TEST(RapidDpuCost, TransfersCountBitmapsAndSparseSources) {
  ReductionCostModel model;
  // Synthetic measured samples: CPU scales at 10 ns/selected row, whereas the
  // device pays 10000 ns plus input bytes and selection work. These values are
  // deterministic fixtures, not claimed hardware performance.
  constexpr size_t small = ReductionCostModel::kSmallRows, large = ReductionCostModel::kLargeRows;
  auto dense = [](size_t n) { return ReductionSample{10.0 * n, 10000.0 + 2.0 * n}; };
  auto sparse = [](size_t n) { return ReductionSample{10.0 * n / 8, 10000.0 + 1.125 * n}; };
  ASSERT_TRUE(model.Calibrate(KernelId::MIN, ElementType::INT64, true, dense(small), dense(large), sparse(small),
                              sparse(large)));
  uint64_t data = 0;
  uint8_t mask = 0;
  uint32_t index = 0;
  ColumnView column{&data, &mask, small, 8, ElementType::INT64};
  KernelRequest request;
  request.kernel = KernelId::MIN;
  request.inputs = &column;
  request.input_count = 1;
  EXPECT_TRUE(model.Estimate(request).PreferDevice());
  column.rows = 1;
  EXPECT_FALSE(model.Estimate(request).PreferDevice());
  column.rows = large;
  request.selection = {&index, 1};
  const auto big_source = model.Estimate(request);
  EXPECT_FALSE(big_source.PreferDevice());
  column.rows = small;
  EXPECT_GT(big_source.device_ns, model.Estimate(request).device_ns);
  EXPECT_DOUBLE_EQ(big_source.cpu_ns, model.Estimate(request).cpu_ns);

  ASSERT_TRUE(model.Calibrate(KernelId::COUNT_NON_NULL, ElementType::UINT8, true, dense(small), dense(large),
                              sparse(small), sparse(large)));
  request.kernel = KernelId::COUNT_NON_NULL;
  request.selection = {};
  const auto wide = model.Estimate(request);
  column.type = ElementType::UINT8;
  column.stride = 1;
  EXPECT_DOUBLE_EQ(wide.cpu_ns, model.Estimate(request).cpu_ns);
  EXPECT_DOUBLE_EQ(wide.device_ns, model.Estimate(request).device_ns);
  column.null_mask = nullptr;
  EXPECT_FALSE(model.Estimate(request).PreferDevice());
  request.kernel = KernelId::SUM;
  EXPECT_FALSE(model.Estimate(request).PreferDevice());
}

TEST(RapidDpuCost, MeasuredSlowDeviceAndInvalidProfilesKeepCpu) {
  ReductionCostModel model;
  // The 1M-row int64 MIN endpoint reproduces the measured CPU/GPU ordering
  // (420906 ns versus 697096 ns); a large eligible input must still stay CPU.
  ASSERT_TRUE(model.Calibrate(KernelId::MIN, ElementType::INT64, true, {1000, 80000}, {420906, 697096}, {1000, 80000},
                              {100000, 700000}));
  uint64_t data = 0;
  uint8_t mask = 0;
  ColumnView column{&data, &mask, ReductionCostModel::kLargeRows, 8, ElementType::INT64};
  KernelRequest request;
  request.kernel = KernelId::MIN;
  request.inputs = &column;
  request.input_count = 1;
  EXPECT_FALSE(model.Estimate(request).PreferDevice());
  ReductionCostModel unknown;
  EXPECT_FALSE(unknown.Estimate(request).PreferDevice());
  EXPECT_FALSE(unknown.Calibrate(KernelId::MIN, ElementType::INT64, true, {1, 20}, {2, 20}, {1, 20}, {2, 20}));
  EXPECT_FALSE(unknown.Calibrate(KernelId::MIN, ElementType::INT64, true, {}, {1, 2}, {1, 2}, {1, 2}));
  EXPECT_FALSE(unknown.Estimate(request).PreferDevice());
}

TEST(RapidDpuCost, CalibrationUsesHostReductionKernels) {
  std::vector<int64_t> data(64, 7);
  std::vector<uint8_t> mask(8, 0);
  ColumnView column{data.data(), mask.data(), data.size(), sizeof(int64_t), ElementType::INT64};
  KernelRequest request;
  request.inputs = &column;
  request.input_count = 1;
  for (auto kernel : {KernelId::COUNT_NON_NULL, KernelId::MIN, KernelId::MAX}) {
    request.kernel = kernel;
    EXPECT_GT(BenchmarkHostReduction(request), 0);
  }
  request.kernel = KernelId::SUM;
  EXPECT_EQ(0, BenchmarkHostReduction(request));
}
}  // namespace
}  // namespace Dpu
}  // namespace ShannonBase
