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

   Data processing unit: the no-device backend, built on every platform.
*/

#include "storage/rapid_engine/dpu/cost_model.h"

#include <atomic>
#include <chrono>
#include <limits>

#include "storage/rapid_engine/utils/SIMD.h"

namespace ShannonBase {
namespace Dpu {
namespace {
template <class T>
uint64_t HostReduction(const KernelRequest &request) {
  const auto &column = request.inputs[0];
  const auto *data = static_cast<const T *>(column.data);
  if (!request.selection.Sparse()) {
    if (request.kernel == KernelId::COUNT_NON_NULL) return Utils::SIMD::count_non_null(column.null_mask, column.rows);
    return static_cast<uint64_t>(request.kernel == KernelId::MIN
                                     ? Utils::SIMD::min(data, column.null_mask, column.rows)
                                     : Utils::SIMD::max(data, column.null_mask, column.rows));
  }

  uint64_t count = 0;
  T value{};
  for (size_t i = 0; i < request.selection.count; ++i) {
    const size_t row = request.selection.rows[i];
    if (column.null_mask && (column.null_mask[row / 8] & (1U << (row % 8)))) continue;
    if (request.kernel != KernelId::COUNT_NON_NULL) {
      const T next = data[row];
      if (!count || (request.kernel == KernelId::MIN ? next < value : next > value)) value = next;
    }
    ++count;
  }

  return request.kernel == KernelId::COUNT_NON_NULL ? count : static_cast<uint64_t>(value);
}
}  // namespace

double BenchmarkHostReduction(const KernelRequest &request) {
  if (!request.inputs || request.input_count != 1 || !request.inputs[0].Usable()) return 0;

  uint64_t (*reduce)(const KernelRequest &) = nullptr;

  if (request.kernel == KernelId::COUNT_NON_NULL) {
    reduce = HostReduction<uint8_t>;
  } else if (request.kernel == KernelId::MIN || request.kernel == KernelId::MAX) {
    switch (request.inputs[0].type) {
      case ElementType::INT32:
        reduce = HostReduction<int32_t>;
        break;
      case ElementType::UINT32:
        reduce = HostReduction<uint32_t>;
        break;
      case ElementType::INT64:
        reduce = HostReduction<int64_t>;
        break;
      case ElementType::UINT64:
        reduce = HostReduction<uint64_t>;
        break;
      default:
        return 0;
    }
  }

  if (!reduce) return 0;

  using Clock = std::chrono::steady_clock;
  volatile uint64_t sink = reduce(request);
  double best = std::numeric_limits<double>::max();

  for (unsigned sample = 0; sample < 3; ++sample) {
    const auto start = Clock::now();

    for (unsigned repeat = 0; repeat < 8; ++repeat) {
      std::atomic_signal_fence(std::memory_order_seq_cst);
      sink = reduce(request);
    }

    best = std::min(best, std::chrono::duration<double, std::nano>(Clock::now() - start).count() / 8);
  }

  (void)sink;
  return best;
}
}  // namespace Dpu
}  // namespace ShannonBase
