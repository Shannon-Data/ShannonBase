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

#include "storage/rapid_engine/dpu/dispatch.h"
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
}  // namespace Dpu
}  // namespace ShannonBase

#endif
