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
#include "sql/mysqld.h"  // mysql_tmpdir
#include "sql/sql_class.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"

namespace ShannonBase {
namespace ResMgmt {
unsigned long long &temp_space_limit() noexcept {
  static unsigned long long limit{16ULL << 30};
  return limit;
}

namespace {
// The shared spill depth follows the effective AP limit, capped conservatively.
constexpr size_t kMaxSpillIoDepth{8};
IoDepthGovernor spill_governor;
std::mutex temp_mutex;
TempSpaceUsage temp_usage{};
// Live bytes per statement, so one query cannot take the whole instance budget.
std::unordered_map<const void *, uint64_t> query_bytes;

// A statement may hold at most half of the instance budget.
uint64_t statement_share() { return temp_space_limit() / 2; }

bool exceeds(uint64_t used, uint64_t limit, uint64_t bytes) { return used > limit || bytes > limit - used; }
}  // namespace

TempSpaceUsage temp_space_usage() {
  std::lock_guard lock(temp_mutex);
  return temp_usage;
}

TempFile::TempFile(const char *prefix, const void *query, size_t buffer_bytes)
    : m_query(query), m_buffer_bytes(buffer_bytes) {
  if (open(prefix, query, buffer_bytes)) close();
}

// A spill file's IO_CACHE buffer is a cache, not a requirement: a tight
// workspace gets a smaller one instead of failing to open the file.
size_t TempFile::BufferBytesFor(size_t limit, size_t used) {
  constexpr size_t kBufferShareDivisor{4};
  const size_t available = used < limit ? limit - used : 0;

  size_t bytes = available / kBufferShareDivisor;
  if (bytes > kDefaultBufferBytes) return kDefaultBufferBytes;
  if (bytes < IO_SIZE) return available < IO_SIZE ? available : IO_SIZE;
  return bytes;
}

bool TempFile::open(const char *prefix, const void *query, size_t buffer_bytes) {
  close();

  m_query = query;
  m_buffer_bytes = buffer_bytes;

  // Same call filesort makes: the file is created in mysql_tmpdir on the first
  // flush and unlinked immediately, so close() is all the cleanup needed.
  if (open_cached_file(&m_cache, mysql_tmpdir, prefix != nullptr ? prefix : "rpdspill", buffer_bytes, MYF(MY_WME))) {
    m_buffer_bytes = 0;
    return true;
  }

  m_position = 0;
  m_end = 0;
  return false;
}

void TempFile::close() {
  if (!valid()) return;

  close_cached_file(&m_cache);
  m_cache = IO_CACHE{};
  m_buffer_bytes = 0;
  m_position = 0;
  m_end = 0;

  std::lock_guard lock(temp_mutex);
  release_locked(m_reserved);
}

bool TempFile::flush() {
  if (!valid() || m_cache.type != WRITE_CACHE) return false;
  return my_b_flush_io_cache(&m_cache, 0) != 0;
}

bool TempFile::rewind() {
  if (!valid()) return true;

  if (m_cache.type == WRITE_CACHE) {
    if (my_b_flush_io_cache(&m_cache, 0)) return true;
    if (reinit_io_cache(&m_cache, READ_CACHE, 0, false, false)) return true;
  } else if (m_cache.type == READ_CACHE) {
    // A reader that already consumed the file restarts from its first record.
    my_b_seek(&m_cache, 0);
  } else {
    return true;
  }

  m_position = 0;
  return false;
}

bool TempFile::begin_append(uint64_t offset) {
  if (!valid()) return true;

  if (m_cache.type == WRITE_CACHE) {
    // Appends already go to the end; only the bookkeeping needs adjusting.
    m_position = offset;
    m_end = std::max(m_end, offset);
    return false;
  }

  if (reinit_io_cache(&m_cache, WRITE_CACHE, static_cast<my_off_t>(offset), false, false)) return true;

  m_position = offset;
  m_end = std::max(m_end, offset);
  return false;
}

bool TempFile::seek(uint64_t offset) {
  if (!valid() || m_cache.type != READ_CACHE) return true;
  my_b_seek(&m_cache, static_cast<my_off_t>(offset));
  m_position = offset;
  return false;
}

size_t TempFile::read(void *data, size_t bytes) {
  if (!valid() || m_cache.type != READ_CACHE || data == nullptr || bytes == 0) return 0;

  // An empty or fully consumed file has no fd yet (IO_CACHE creates it lazily).
  if (at_eof()) return 0;

  if (my_b_read(&m_cache, static_cast<uchar *>(data), bytes) == 0) {
    m_position += bytes;
    return bytes;
  }

  // On a short read the cache reports how many bytes it copied; -1 is an error.
  const size_t got = m_cache.error > 0 ? static_cast<size_t>(m_cache.error) : 0;
  m_position += got;
  return got;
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
  const bool instance_full = exceeds(temp_usage.current, temp_space_limit(), bytes);

  if (instance_full || exceeds(used, statement_share(), bytes)) {
    ++temp_usage.rejected;
    lock.unlock();
    char message[160];
    snprintf(message, sizeof(message), "Rapid %s exhausted (rapid_temp_space_limit=%llu bytes)",
             instance_full ? "temporary space budget" : "statement temporary space share", temp_space_limit());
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
  uint64_t bytes{0};
  for (const auto &part : parts) {
    if (part.bytes > UINT64_MAX - bytes) {
      my_error(ER_OUT_OF_RESOURCES, MYF(0));
      return false;
    }
    bytes += part.bytes;
  }

  if (!bytes) return true;

  if (!valid()) {
    my_error(ER_OUT_OF_RESOURCES, MYF(0));
    return false;
  }

  if (!reserve(bytes)) return false;

  uint64_t remaining = bytes;
  for (const auto &part : parts) {
    if (!part.bytes) continue;

    if (my_b_write(&m_cache, static_cast<const uchar *>(part.data), part.bytes) != 0) {
      release(remaining);
      return false;
    }
    remaining -= part.bytes;
  }

  m_position += bytes;
  m_end = std::max(m_end, m_position);
  return true;
}

SpillIoScope::SpillIoScope(THD *thd, File file) {
  if (work_governor().mode() != IsolationMode::AUTO || file < 0) return;

  uint64_t device{0};
#ifdef SHANNON_LINUX_PLATFORM
  struct stat state;
  if (!fstat(file, &state)) device = static_cast<uint64_t>(state.st_dev);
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
