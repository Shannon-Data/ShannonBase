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
*/
#include "storage/rapid_engine/resource_management/io_scheduler.h"

#ifdef SHANNON_LINUX_PLATFORM
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdio>
#include <unordered_map>

#include "my_sys.h"
#include "mysqld_error.h"
#include "sql/sql_class.h"
#include "storage/rapid_engine/include/rapid_arch_inf.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace ResMgmt {
namespace {
// The shared spill depth follows the effective AP limit, capped conservatively.
constexpr size_t kMaxSpillIoDepth = 8;
IoDepthGovernor spill_governor;
std::mutex temp_mutex;
TempSpaceUsage temp_usage{};
// Live bytes per statement, so one query cannot take the whole instance budget.
std::unordered_map<const void *, uint64_t> query_bytes;

// A statement may hold at most half of the instance budget.
uint64_t statement_share() { return temp_space_limit / 2; }

bool exceeds(uint64_t used, uint64_t limit, uint64_t bytes) { return used > limit || bytes > limit - used; }
}  // namespace

unsigned long long temp_space_limit = 16ULL << 30;

TempSpaceUsage temp_space_usage() {
  std::lock_guard lock(temp_mutex);
  return temp_usage;
}

TempFile::TempFile(const char *prefix, const void *query)
    : m_stream(Utils::Util::create_spill_file(prefix)), m_query(query) {}

void TempFile::close() {
  if (!m_stream) return;
  Utils::Util::close_spill_file(std::exchange(m_stream, nullptr));
  std::lock_guard lock(temp_mutex);
  release_locked(m_reserved);
}

void TempFile::release_locked(uint64_t bytes) {
  if (!bytes) return;
  auto it = query_bytes.find(m_query);
  assert(it != query_bytes.end() && bytes <= it->second && bytes <= m_reserved && bytes <= temp_usage.current);
  it->second -= bytes;
  if (!it->second) query_bytes.erase(it);
  temp_usage.current -= bytes;
  m_reserved -= bytes;
}

void TempFile::release(uint64_t bytes) {
  if (!bytes) return;
  std::lock_guard lock(temp_mutex);
  release_locked(bytes);
}

bool TempFile::reserve(uint64_t bytes) {
  std::unique_lock lock(temp_mutex);
  const auto it = query_bytes.find(m_query);
  const uint64_t used = it == query_bytes.end() ? 0 : it->second;
  const bool instance_full = exceeds(temp_usage.current, temp_space_limit, bytes);

  if (instance_full || exceeds(used, statement_share(), bytes)) {
    ++temp_usage.rejected;
    lock.unlock();
    char message[160];
    snprintf(message, sizeof(message), "Rapid %s exhausted (rapid_temp_space_limit=%llu bytes)",
             instance_full ? "temporary space budget" : "statement temporary space share", temp_space_limit);
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), message);
    return false;
  }

  try {
    query_bytes[m_query] = used + bytes;
  } catch (const std::bad_alloc &) {
    ++temp_usage.rejected;
    lock.unlock();
    my_error(ER_OUT_OF_RESOURCES, MYF(0));
    return false;
  }

  temp_usage.current += bytes;
  temp_usage.peak = std::max(temp_usage.peak, temp_usage.current);
  m_reserved += bytes;
  return true;
}

bool TempFile::append(std::initializer_list<Part> parts) {
  uint64_t bytes = 0;
  for (const auto &part : parts) {
    if (part.bytes > UINT64_MAX - bytes) {
      my_error(ER_OUT_OF_RESOURCES, MYF(0));
      return false;
    }
    bytes += part.bytes;
  }
  if (!bytes) return true;
  if (!m_stream) {
    my_error(ER_OUT_OF_RESOURCES, MYF(0));
    return false;
  }
  if (!reserve(bytes)) return false;
  for (const auto &part : parts) {
    if (!part.bytes) continue;
    const auto written = std::fwrite(part.data, 1, part.bytes, m_stream);
    bytes -= written;
    if (written < part.bytes) {
      release(bytes);
      return false;
    }
  }
  return true;
}

SpillIoScope::SpillIoScope(THD *thd, FILE *file) {
  if (work_governor().mode() != IsolationMode::AUTO || !file) return;

  uint64_t device = 0;
#ifdef SHANNON_LINUX_PLATFORM
  struct stat state;
  if (!fstat(fileno(file), &state)) device = static_cast<uint64_t>(state.st_dev);
#endif

  // The shared depth follows the effective AP limit, capped conservatively.
  // No throughput is inferred from buffered stdio or uncalibrated storage.
  // AP retains statement MDL: fail fast rather than add a resource wait.
  const size_t depth = std::min<size_t>(kMaxSpillIoDepth, work_governor().limit(WorkClass::AP));
  m_lease = spill_governor.acquire(device, depth, std::chrono::milliseconds(0),
                                   [thd] { return work_governor().stopping() || (thd && thd->killed); });
  m_allowed = static_cast<bool>(m_lease);
  if (!m_allowed && thd) {
    if (thd->killed)
      thd->send_kill_message();
    else
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid spill I/O admission is busy or stopping");
  }
}

IoDepthGovernor::Snapshot spill_io_snapshot() { return spill_governor.snapshot(); }
}  // namespace ResMgmt
}  // namespace ShannonBase
