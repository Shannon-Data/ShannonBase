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

#ifndef __SHANNONBASE_DPU_OPERATOR_H__
#define __SHANNONBASE_DPU_OPERATOR_H__

#include "my_sys.h"
#include "storage/rapid_engine/dpu/dispatch.h"
#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"

namespace ShannonBase {
namespace Dpu {
/** Borrow an existing operator grant. Destruction order in the backend frees
 * device memory before this charge is returned to the operator. */
inline Status ExecuteWithBudget(KernelRequest request, const KernelResult &result,
                                ResMgmt::BoundedMemoryResource &memory) {
  if (!DispatchEnabled()) return Status::UNCLAIMED;
  struct Context {
    ResMgmt::BoundedMemoryResource *memory;
    ResMgmt::BoundedMemoryResource::Reservation charge;
  } context{&memory, {}};

  request.memory = {&context,
                    [](void *pointer, size_t bytes) {
                      auto &ctx = *static_cast<Context *>(pointer);
                      return ctx.charge.try_acquire(ctx.memory, bytes);
                    },
                    [](void *pointer) { static_cast<Context *>(pointer)->charge.reset(); }};
  return DeviceDispatcher::Instance().Execute(request, result);
}

// COUNT only reads the NULL bitmap, so a byte view of the batch is enough.
inline Status DeviceCount(const Executor::ColumnChunk &chunk, size_t rows, size_t &answer,
                          ResMgmt::BoundedMemoryResource &memory) {
  if (!DispatchEnabled() || !rows || !chunk.valid() || !chunk.get_null_mask() ||
      !DeviceDispatcher::Instance().Allows(rows))
    return Status::UNCLAIMED;

  ColumnView column{chunk.data_fast(0), chunk.get_null_mask()->data, rows, 1, ElementType::UINT8};
  KernelRequest request;
  request.kernel = KernelId::COUNT_NON_NULL;
  request.inputs = &column;
  request.input_count = 1;
  request.result_type = ElementType::UINT64;
  uint64_t result{0};
  const auto status = ExecuteWithBudget(request, {&result, sizeof(result)}, memory);

  if (status == Status::OK) answer = result;

  if (status == Status::ERROR) ::my_error(ER_INTERNAL_ERROR, MYF(0), "Rapid device COUNT failed");
  return status;
}

// Only signed raw LONG/LONGLONG batches are offloaded; all other encodings stay on
// the host conversion and comparison path.
template <class T>
Status DeviceMinMax(const Executor::ColumnChunk &chunk, size_t rows, bool minimum, T &answer,
                    ResMgmt::BoundedMemoryResource &memory) {
  if (!DispatchEnabled() || !rows || !chunk.valid() || !chunk.source_field() || chunk.source_field()->is_unsigned() ||
      chunk.width() != sizeof(T) || !DeviceDispatcher::Instance().Allows(rows))
    return Status::UNCLAIMED;

  ColumnView column{chunk.data_fast(0), chunk.get_null_mask() ? chunk.get_null_mask()->data : nullptr, rows, sizeof(T),
                    sizeof(T) == 4 ? ElementType::INT32 : ElementType::INT64};
  KernelRequest request;

  request.kernel = minimum ? KernelId::MIN : KernelId::MAX;
  request.inputs = &column;
  request.input_count = 1;
  request.result_type = column.type;

  const auto status = ExecuteWithBudget(request, {&answer, sizeof(answer)}, memory);
  if (status == Status::ERROR) ::my_error(ER_INTERNAL_ERROR, MYF(0), "Rapid device MIN/MAX failed");
  return status;
}
}  // namespace Dpu
}  // namespace ShannonBase

#endif
