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

   Copyright (c) 2026, Shannon Data AI and/or its affiliates.

   Data processing unit: the backend interface every accelerator implements.
*/

#ifndef __SHANNONBASE_DPU_COST_MODEL_H__
#define __SHANNONBASE_DPU_COST_MODEL_H__

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <mutex>

#include "storage/rapid_engine/dpu/kernel.h"

namespace ShannonBase {
namespace Dpu {
struct DispatchCost {
  double cpu_ns{0};
  double device_ns{0};

  // Require headroom for estimation error and contention. Unknown, non-finite,
  // or non-positive estimates never justify crossing the device boundary.
  bool PreferDevice(size_t active_calls = 0) const {
    return std::isfinite(cpu_ns) && std::isfinite(device_ns) && cpu_ns > 0 && device_ns > 0 &&
           device_ns * (1.0 + static_cast<double>(active_calls)) * 1.25 < cpu_ns;
  }
};

// Runtime contention fades even when the cost gate sends every request to the CPU.
class DeviceSlowdown {
 public:
  using Clock = std::chrono::steady_clock;

  double factor(Clock::time_point now) const {
    std::lock_guard lock(m_mutex);
    return factor_at(now);
  }

  void observe(double ratio, Clock::time_point now) {
    if (!std::isfinite(ratio)) return;
    std::lock_guard lock(m_mutex);
    now = std::max(now, m_last_sample);
    m_factor = std::max({1.0, ratio, factor_at(now) * 0.98});
    m_last_sample = now;
  }

 private:
  double factor_at(Clock::time_point now) const {
    const double seconds = std::chrono::duration<double>(std::max(now, m_last_sample) - m_last_sample).count();
    return 1.0 + (m_factor - 1.0) * std::exp2(-seconds / 5.0);
  }

  mutable std::mutex m_mutex;
  double m_factor{1.0};
  Clock::time_point m_last_sample{};
};

// The callback benchmarks the SAME CPU SIMD kernels as the executor. CUDA is
// compiled separately and must not substitute a slower scalar CPU reference.
using HostBenchmark = double (*)(const KernelRequest &);
double BenchmarkHostReduction(const KernelRequest &request);

struct ReductionSample {
  double cpu_ns{0};
  double device_ns{0};

  bool valid() const { return std::isfinite(cpu_ns) && std::isfinite(device_ns) && cpu_ns > 0 && device_ns > 0; }
};

/** Calibrated per operation, element type and NULL-bitmap layout. Device time
 * includes allocation/free, input/bitmap/selection copies, kernel, synchronous
 * result copy and host finalization. The source column and selected work are
 * separate: a sparse gather still transfers the complete source column.
 * Immutable after startup; no query data is sampled or retained. */
class ReductionCostModel {
 public:
  static constexpr size_t kSmallRows = 4096;
  static constexpr size_t kLargeRows = 1U << 20;
  static constexpr size_t kSelectionStride = 8;

  bool Calibrate(KernelId kernel, ElementType type, bool nullable, ReductionSample small_dense,
                 ReductionSample large_dense, ReductionSample small_sparse, ReductionSample large_sparse) {
    if (!Supported(kernel, type) || !small_dense.valid() || !large_dense.valid() || !small_sparse.valid() ||
        !large_sparse.valid())
      return false;

    auto &profile = m_profiles[Index(kernel, type, nullable)];
    const double range = kLargeRows - kSmallRows;
    const double dense_slope = std::max(0.0, (large_dense.device_ns - small_dense.device_ns) / range);
    const double sparse_slope = std::max(0.0, (large_sparse.device_ns - small_sparse.device_ns) / range);
    const double density = 1.0 / kSelectionStride;
    const double source_rate = std::min(dense_slope, sparse_slope);
    // Flat or inverted measurements cannot establish a transfer cost.
    if (source_rate <= 0) return false;

    profile.device_per_selected = std::max({0.0, dense_slope - source_rate, (sparse_slope - source_rate) / density});
    const double bytes_per_row = SourceBytesPerRow(kernel, type, nullable);

    if (bytes_per_row == 0) return false;  // COUNT without a bitmap is O(1) on the host.

    profile.device_per_source_byte = source_rate / bytes_per_row;
    profile.device_fixed =
        std::max({0.0, small_dense.device_ns - kSmallRows * (source_rate + profile.device_per_selected),
                  large_dense.device_ns - kLargeRows * (source_rate + profile.device_per_selected),
                  small_sparse.device_ns - kSmallRows * (source_rate + density * profile.device_per_selected),
                  large_sparse.device_ns - kLargeRows * (source_rate + density * profile.device_per_selected)});

    // Optimistic CPU estimates make uncertain crossovers stay on the host.
    profile.cpu_per_dense = std::min(small_dense.cpu_ns / kSmallRows, large_dense.cpu_ns / kLargeRows);
    profile.cpu_per_sparse = std::min(small_sparse.cpu_ns / (kSmallRows / kSelectionStride),
                                      large_sparse.cpu_ns / (kLargeRows / kSelectionStride));
    profile.valid = true;
    return true;
  }

  DispatchCost Estimate(const KernelRequest &request) const {
    if (!request.inputs || request.input_count != 1 || !request.inputs[0].Usable()) return {};

    const auto &column = request.inputs[0];
    if (!Supported(request.kernel, column.type)) return {};

    const bool nullable = column.null_mask != nullptr;
    const auto &profile = m_profiles[Index(request.kernel, column.type, nullable)];

    if (!profile.valid) return {};

    const size_t selected = request.selection.Sparse() ? request.selection.count : column.rows;
    const double input_bytes = column.rows * SourceBytesPerRow(request.kernel, column.type, nullable);
    return {
        selected * (request.selection.Sparse() ? profile.cpu_per_sparse : profile.cpu_per_dense),
        profile.device_fixed + input_bytes * profile.device_per_source_byte + selected * profile.device_per_selected};
  }

 private:
  struct Profile {
    double cpu_per_dense{0}, cpu_per_sparse{0};
    double device_fixed{0}, device_per_source_byte{0}, device_per_selected{0};
    bool valid{false};
  };

  static bool Supported(KernelId kernel, ElementType type) {
    return (kernel == KernelId::COUNT_NON_NULL && ElementSize(type) != 0) ||
           ((kernel == KernelId::MIN || kernel == KernelId::MAX) &&
            (type == ElementType::INT32 || type == ElementType::UINT32 || type == ElementType::INT64 ||
             type == ElementType::UINT64));
  }

  static double SourceBytesPerRow(KernelId kernel, ElementType type, bool nullable) {
    return (kernel == KernelId::COUNT_NON_NULL ? 0.0 : static_cast<double>(ElementSize(type))) +
           (nullable ? 0.125 : 0.0);
  }

  static size_t Index(KernelId kernel, ElementType type, bool nullable) {
    // COUNT reads the bitmap, never the value column; its cost is independent
    // of the SQL element width.
    if (kernel == KernelId::COUNT_NON_NULL) type = ElementType::UINT8;
    return (static_cast<size_t>(kernel) * static_cast<size_t>(ElementType::COUNT) + static_cast<size_t>(type)) * 2 +
           nullable;
  }

  std::array<Profile, static_cast<size_t>(KernelId::COUNT) * static_cast<size_t>(ElementType::COUNT) * 2> m_profiles{};
};
}  // namespace Dpu
}  // namespace ShannonBase
#endif
