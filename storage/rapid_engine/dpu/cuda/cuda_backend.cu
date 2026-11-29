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

#include "storage/rapid_engine/dpu/cuda/cuda_backend.h"

#include <cuda_runtime.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

namespace ShannonBase {
namespace Dpu {
namespace {
constexpr size_t kThreads = 256;
constexpr size_t kMaxRows = 1U << 22;

template <class T>
struct Partial {
  T value;
  uint64_t count;
};

template <class T, bool Minimum>
__global__ void Reduce(const T *data, const uint8_t *nulls, const uint32_t *selection, size_t count,
                       Partial<T> *partials) {
  __shared__ Partial<T> shared[kThreads];
  Partial<T> value{};
  for (size_t i = blockIdx.x * blockDim.x + threadIdx.x; i < count; i += gridDim.x * blockDim.x) {
    const size_t row = selection ? selection[i] : i;
    if (nulls && (nulls[row / 8] & (1U << (row % 8)))) continue;
    const T next = data[row];
    if (!value.count || (Minimum ? next < value.value : next > value.value)) value.value = next;
    ++value.count;
  }

  shared[threadIdx.x] = value;
  __syncthreads();

  for (unsigned step = blockDim.x / 2; step; step /= 2) {
    if (threadIdx.x < step) {
      auto &left = shared[threadIdx.x];
      const auto right = shared[threadIdx.x + step];
      if (right.count && (!left.count || (Minimum ? right.value < left.value : right.value > left.value)))
        left.value = right.value;
      left.count += right.count;
    }
    __syncthreads();
  }

  if (!threadIdx.x) partials[blockIdx.x] = shared[0];
}

__global__ void Count(const uint8_t *nulls, const uint32_t *selection, size_t count, uint64_t *partials) {
  __shared__ uint64_t shared[kThreads];
  uint64_t value = 0;
  for (size_t i = blockIdx.x * blockDim.x + threadIdx.x; i < count; i += gridDim.x * blockDim.x) {
    const size_t row = selection ? selection[i] : i;
    value += !nulls || !(nulls[row / 8] & (1U << (row % 8)));
  }

  shared[threadIdx.x] = value;
  __syncthreads();

  for (unsigned step = blockDim.x / 2; step; step /= 2) {
    if (threadIdx.x < step) shared[threadIdx.x] += shared[threadIdx.x + step];
    __syncthreads();
  }

  if (!threadIdx.x) partials[blockIdx.x] = shared[0];
}

// Kernel scratch is a single allocation. Copy back at most 256 fixed-size
// partials and finalize in block order; no device-side allocator or library
// scratch allocation escapes the caller's charge.
class CudaBackend final : public DeviceBackend {
 public:
  explicit CudaBackend(int device, const cudaDeviceProp &properties) : m_device(device), m_name(properties.name) {
    m_cap.kind = BackendKind::CUDA;
    m_cap.name = m_name.c_str();
    m_cap.device_memory_bytes = properties.totalGlobalMem;
    m_cap.max_allocation_bytes = properties.totalGlobalMem;
    m_cap.max_rows_per_dispatch = kMaxRows;
  }
  const Capabilities &capabilities() const override { return m_cap; }

  bool Supports(const KernelRequest &request) const override {
    if (!request.inputs || request.input_count != 1 || !request.inputs[0].Usable()) return false;
    const auto &column = request.inputs[0];
    if (column.rows > kMaxRows || request.selection.count > kMaxRows ||
        ((request.selection.rows == nullptr) != (request.selection.count == 0)))
      return false;

    if (request.kernel == KernelId::COUNT_NON_NULL) return request.result_type == ElementType::UINT64;
    if (request.kernel != KernelId::MIN && request.kernel != KernelId::MAX) return false;

    return request.result_type == column.type &&
           (column.type == ElementType::INT32 || column.type == ElementType::UINT32 ||
            column.type == ElementType::INT64 || column.type == ElementType::UINT64);
  }

  Status Execute(const KernelRequest &request, const KernelResult &result) override {
    if (!Supports(request)) return Status::UNCLAIMED;
    if (!result.out || result.out_bytes < ElementSize(request.result_type) || !request.memory.acquire ||
        !request.memory.release)
      return Status::ERROR;

    const auto &column = request.inputs[0];
    const size_t count = request.selection.Sparse() ? request.selection.count : column.rows;
    if (request.selection.Sparse()) {
      for (size_t i = 0; i < count; ++i)
        if (request.selection.rows[i] >= column.rows) return Status::ERROR;
    }

    const size_t blocks = std::min<size_t>((count + kThreads - 1) / kThreads, 256);
    const bool counting = request.kernel == KernelId::COUNT_NON_NULL;
    const size_t data_bytes = counting ? 0 : column.rows * column.stride;
    const size_t data_aligned = (data_bytes + 7) & ~size_t(7);
    const size_t mask_bytes = column.null_mask ? (column.rows + 7) / 8 : 0;
    const size_t mask_aligned = (mask_bytes + 7) & ~size_t(7);
    const size_t selection_bytes = request.selection.Sparse() ? count * sizeof(uint32_t) : 0;
    const size_t selection_aligned = (selection_bytes + 7) & ~size_t(7);
    const size_t partial_offset = data_aligned + mask_aligned + selection_aligned;
    const size_t bytes = partial_offset + blocks * sizeof(Partial<uint64_t>);

    if (!request.memory.acquire(request.memory.context, bytes)) return Status::ERROR;

    struct Charge {
      MemoryCharge memory;
      ~Charge() { memory.release(memory.context); }
    } charge{request.memory};

    void *allocation = Allocate(bytes);
    if (!allocation) return Status::ERROR;

    struct Buffer {
      CudaBackend *owner;
      void *pointer;
      ~Buffer() { owner->Deallocate(pointer); }
    } buffer{this, allocation};

    auto *base = static_cast<uint8_t *>(allocation);
    auto *mask = mask_bytes ? base + data_aligned : nullptr;
    auto *selection = selection_bytes ? reinterpret_cast<uint32_t *>(base + data_aligned + mask_aligned) : nullptr;
    if ((data_bytes && !CopyIn(base, column.data, data_bytes)) ||
        (mask_bytes && !CopyIn(mask, column.null_mask, mask_bytes)) ||
        (selection_bytes && !CopyIn(selection, request.selection.rows, selection_bytes)))
      return Status::ERROR;

    void *partials = base + partial_offset;

    if (counting) {
      Count<<<blocks, kThreads>>>(mask, selection, count, static_cast<uint64_t *>(partials));
      uint64_t values[256], answer = 0;
      if (cudaGetLastError() != cudaSuccess || !CopyOut(values, partials, blocks * sizeof(uint64_t)))
        return Status::ERROR;

      for (size_t i = 0; i < blocks; ++i) answer += values[i];

      std::memcpy(result.out, &answer, sizeof(answer));
      if (result.is_null) *result.is_null = false;
      return Status::OK;
    }

    switch (column.type) {
      case ElementType::INT32:
        return Run<int32_t>(request, result, base, mask, selection, count, blocks, partials);
      case ElementType::UINT32:
        return Run<uint32_t>(request, result, base, mask, selection, count, blocks, partials);
      case ElementType::INT64:
        return Run<int64_t>(request, result, base, mask, selection, count, blocks, partials);
      case ElementType::UINT64:
        return Run<uint64_t>(request, result, base, mask, selection, count, blocks, partials);
      default:
        return Status::ERROR;
    }
  }

  void *Allocate(size_t bytes) override {
    void *result = nullptr;
    return cudaSetDevice(m_device) == cudaSuccess && cudaMalloc(&result, bytes) == cudaSuccess ? result : nullptr;
  }

  void Deallocate(void *pointer) override {
    if (cudaSetDevice(m_device) == cudaSuccess) cudaFree(pointer);
  }

  bool CopyIn(void *device, const void *host, size_t bytes) override {
    return cudaSetDevice(m_device) == cudaSuccess &&
           cudaMemcpy(device, host, bytes, cudaMemcpyHostToDevice) == cudaSuccess;
  }

  bool CopyOut(void *host, const void *device, size_t bytes) override {
    return cudaSetDevice(m_device) == cudaSuccess &&
           cudaMemcpy(host, device, bytes, cudaMemcpyDeviceToHost) == cudaSuccess;
  }

  bool Synchronize() override {
    return cudaSetDevice(m_device) == cudaSuccess && cudaDeviceSynchronize() == cudaSuccess;
  }

 private:
  template <class T>
  Status Run(const KernelRequest &request, const KernelResult &result, const void *data, const uint8_t *mask,
             const uint32_t *selection, size_t count, size_t blocks, void *scratch) {
    auto *partials = static_cast<Partial<T> *>(scratch);
    const bool minimum = request.kernel == KernelId::MIN;
    if (minimum)
      Reduce<T, true><<<blocks, kThreads>>>(static_cast<const T *>(data), mask, selection, count, partials);
    else
      Reduce<T, false><<<blocks, kThreads>>>(static_cast<const T *>(data), mask, selection, count, partials);

    Partial<T> values[256], answer{};
    if (cudaGetLastError() != cudaSuccess || !CopyOut(values, partials, blocks * sizeof(Partial<T>)))
      return Status::ERROR;

    for (size_t i = 0; i < blocks; ++i) {
      const auto value = values[i];
      if (value.count && (!answer.count || (minimum ? value.value < answer.value : value.value > answer.value)))
        answer.value = value.value;
      answer.count += value.count;
    }
    std::memcpy(result.out, &answer.value, sizeof(T));
    if (result.is_null) *result.is_null = answer.count == 0;
    return Status::OK;
  }
  int m_device;
  std::string m_name;
  Capabilities m_cap;
};
}  // namespace

std::unique_ptr<DeviceBackend> CreateCudaBackend(int device) {
  int devices = 0;
  cudaDeviceProp properties{};
  if (cudaGetDeviceCount(&devices) != cudaSuccess || device < 0 || device >= devices ||
      cudaSetDevice(device) != cudaSuccess || cudaGetDeviceProperties(&properties, device) != cudaSuccess)
    return nullptr;
  return std::make_unique<CudaBackend>(device, properties);
}
}  // namespace Dpu
}  // namespace ShannonBase
