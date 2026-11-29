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

#ifndef __SHANNONBASE_DPU_CUDA_BACKEND_H__
#define __SHANNONBASE_DPU_CUDA_BACKEND_H__

#include <memory>
#include "storage/rapid_engine/dpu/backend.h"

namespace ShannonBase {
namespace Dpu {
// Returns nullptr when CUDA cannot see an operational device. Link only in
// builds configured with WITH_RAPID_DPU_CUDA.
std::unique_ptr<DeviceBackend> CreateCudaBackend(int device = 0, HostBenchmark benchmark = nullptr);

}  // namespace Dpu
}  // namespace ShannonBase
#endif  // __SHANNONBASE_DPU_CUDA_BACKEND_H__
