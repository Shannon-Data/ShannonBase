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

   The fundmental code for imcs.

   Copyright (c) 2023, Shannon Data AI and/or its affiliates.
*/
#include "storage/rapid_engine/utils/memory_pool.h"
#include "storage/innobase/include/os0thread-create.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <thread>

#ifdef SHANNON_POSIX_PLATFORM
#include <pthread.h>  // For pthread_setname_np
#else
#include <Windows.h>  // For SetThreadDescription
#endif

#include "mysqld_error.h"
#include "sql/log.h"

namespace ShannonBase {
namespace Utils {
namespace {
std::atomic<int> g_monitor_thread_counter{0};

constexpr size_t MIN_SUBPOOL_RESERVE_SIZE = 16 * SHANNON_MB;
}  // namespace

MemoryPool::PoolStats::Snapshot MemoryPool::PoolStats::snapshot() const noexcept {
  size_t cap = total_capacity.load(std::memory_order_relaxed);
  size_t used = used_bytes.load(std::memory_order_relaxed);
  size_t alloc = allocated_bytes.load(std::memory_order_relaxed);

  // Calculate fragmentation ratio: wasted space due to alignment and free blocks
  double frag_ratio{0.0};
  if (alloc > 0 && used > 0) {
    frag_ratio = 1.0 - ((double)used / (double)alloc);
  }

  return {cap,
          alloc,
          used,
          peak_usage.load(std::memory_order_relaxed),
          allocation_count.load(std::memory_order_relaxed),
          deallocation_count.load(std::memory_order_relaxed),
          expansion_count.load(std::memory_order_relaxed),
          defragmentation_count.load(std::memory_order_relaxed),
          failed_allocations.load(std::memory_order_relaxed),
          cap > 0 ? (double)used * 100.0 / cap : 0.0,
          frag_ratio};
}

MemoryPool::TenantConfig::TenantConfig(const std::string &n, size_t q) : name(n), quota(q) {}

MemoryPool::SubPool::SubPool(size_t size, size_t alignment)
    : memory_base(nullptr), total_size(size), current_offset(0), is_from_parent(false), parent_ref() {
  if (size == 0) return;
  memory_base = aligned_alloc_portable(alignment, size);
  if (!memory_base) total_size = 0;
}

MemoryPool::SubPool::SubPool(void *base, size_t size)
    : memory_base(base), total_size(size), current_offset(0), is_from_parent(true), parent_ref() {
  // Use memory provided by parent pool (no allocation)
}

MemoryPool::SubPool::~SubPool() {
  if (memory_base && !is_from_parent) {
    // Only free memory if it was allocated by this pool
    free_aligned_portable(memory_base);
  }
  // If is_from_parent=true, memory will be freed by parent pool
}

MemoryPool::MemoryPool(const Config &config) : m_config(config), m_shutdown(false) {
  if (!validate_config()) return;

  if (!m_config.is_sub_pool) {
    // Root pool: allocate new memory
    initialize_pools(m_config.initial_size);

    // Start background monitoring thread
    if (m_config.allow_expansion || m_config.auto_defragmentation) m_monitor_thread.start([this] { monitor_loop(); });
  }
  // Sub-pool initialization is deferred to initialize_as_sub_pool()
}

MemoryPool::~MemoryPool() noexcept {
  m_shutdown.store(true, std::memory_order_release);
  m_monitor_thread.join();

  if (m_config.is_sub_pool && m_subpool_base) {
    if (auto parent = m_config.parent_pool.lock()) {
      const size_t subpool_size = m_stats.total_capacity.load(std::memory_order_relaxed);

      // Step 1: check
      size_t remaining_allocs{0};
      {
        std::scoped_lock lock(parent->m_alloc_mutex);
        const char *subpool_start = static_cast<const char *>(m_subpool_base);
        const char *subpool_end = subpool_start + subpool_size;
        for (const auto &[ptr, info] : parent->m_allocations) {
          if (ptr >= subpool_start && ptr < subpool_end) remaining_allocs++;
        }
      }
      if (remaining_allocs > 1) {
        log(LogLevel::WARNING, "Sub-pool destroyed with " + std::to_string(remaining_allocs) +
                                   " unreleased allocations inside it. Possible memory leak!");
      }

      // Step 2: using parent deallocate
      auto res = parent->deallocate(m_subpool_base, subpool_size);
      if (res != Result::OK) log(LogLevel::ERROR, "Failed to return sub-pool memory via deallocate");

      // Step 3: remove itself from parent child list
      {
        std::scoped_lock lock(parent->m_child_pools_mutex);
        auto &children = parent->m_child_pools;
        children.erase(std::remove_if(children.begin(), children.end(),
                                      [this](const std::weak_ptr<MemoryPool> &wp) {
                                        auto sp = wp.lock();
                                        return !sp || sp.get() == this;
                                      }),
                       children.end());
      }
    } else {
      log(LogLevel::WARNING,
          "Parent pool expired, sub-pool memory leaked: " + format_size(m_stats.total_capacity.load()));
    }
  }
  cleanup();
}

MemoryPool::Result MemoryPool::reinitialize(const Config &new_config) {
  if (m_config.is_sub_pool) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "reinitialize() not allowed on sub-pool");
    return MemoryPool::Result::FAILED_SUBPOOL_RECURSIVE;
  }

  // Step 1:reset status.
  reset();

  // Step 2: stop monitor thread
  m_shutdown.store(true, std::memory_order_release);
  m_monitor_thread.join();

  // Step 3: release old allocated mem
  for (auto &subpool : m_subpools) {
    if (subpool && subpool->memory_base && !subpool->is_from_parent) {
      free_aligned_portable(subpool->memory_base);
      subpool->memory_base = nullptr;
      subpool->total_size = 0;
    }
  }
  m_subpools.clear();

  // Step 4: update config and reinit
  m_config = new_config;
  initialize_pools(m_config.initial_size);

  // start monitor thread
  if (m_config.allow_expansion || m_config.auto_defragmentation) {
    m_shutdown.store(false, std::memory_order_release);
    m_monitor_thread.start([this] { monitor_loop(); });
  }

  // Step 5: initialize_pools() already stored the capacity it actually
  // reserved, which may be less than m_config.initial_size if the host could
  // not satisfy the full request. Do not overwrite it with the request.
  return MemoryPool::Result::OK;
}

void *MemoryPool::allocate(size_t size, SubPoolType pool_type, const std::string &tenant_id) {
  if (unlikely(size == 0)) size = m_config.alignment;

  // we do The sub-pool does not distinguish between small/large and use of index 0.
  // subpool dont use tow-sub[small, large] mechanisms.
  if (m_config.is_sub_pool) pool_type = SubPoolType::SMALL_BLOCK;

  // Check tenant quota
  if (!tenant_id.empty() && !check_tenant_quota(tenant_id, size)) {
    log(LogLevel::WARNING, "Tenant " + tenant_id + " quota exceeded");
    m_stats.failed_allocations.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }

  size_t aligned_size = align_up(size, m_config.alignment);
  int pool_idx = (pool_type == SubPoolType::SMALL_BLOCK) ? 0 : 1;
  void *ptr = allocate_from_pool(pool_idx, aligned_size, size, tenant_id);
  if (!ptr && !m_config.is_sub_pool && m_config.allow_expansion) {
    // The background monitor thread only expands the pool proactively once
    // usage crosses a high-water mark (see monitor_loop()); a single request
    // larger than the currently-free space -- e.g. creating a whole table's
    // sub-pool at once while loading a multi-partition table -- can still
    // fail synchronously even though growth is allowed and the process has
    // plenty of memory to spare. Grow the specific sub-pool that just failed
    // to satisfy this request, then retry once, before giving up.
    size_t needed = std::max(aligned_size, m_config.min_expansion_size);
    if (expand_subpool(pool_idx, needed)) {
      ptr = allocate_from_pool(pool_idx, aligned_size, size, tenant_id);
    }
  }
  if (!ptr) {
    m_stats.failed_allocations.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  return ptr;
}

void *MemoryPool::allocate_auto(size_t size, const std::string &tenant_id) {
  SubPoolType type = (size < 64 * 1024) ? SubPoolType::SMALL_BLOCK : SubPoolType::LARGE_BLOCK;
  return allocate(size, type, tenant_id);
}

MemoryPool::Result MemoryPool::deallocate(void *ptr, size_t size [[maybe_unused]]) noexcept {
  MemoryPool::Result res{MemoryPool::Result::OK};
  if (!ptr) return res;

  AllocationInfo info;
  {
    std::scoped_lock lock(m_alloc_mutex);
    auto it = m_allocations.find(ptr);
    if (it == m_allocations.end()) return res;
    info = std::move(it->second);
    m_allocations.erase(it);
  }
  // Allocation holds the subpool lock before recording its metadata. Never
  // acquire that lock while holding m_alloc_mutex: concurrent worker allocation
  // and release would deadlock. Retire metadata/accounting before publishing the
  // free block, so another worker cannot reuse this address prematurely.

  // Reverse exactly what record_allocation() booked. The caller's `size` is
  // advisory and routinely differs from it (align_up on the way in, a
  // recomputed sizeof on the way out), so trusting it made used_bytes drift --
  // and used_bytes drives both usage_percentage and the expansion trigger.
  // allocated_bytes was never reversed at all, which drove the reported
  // fragmentation ratio monotonically toward 1.0.
  if (!info.tenant_id.empty()) update_tenant_usage(info.tenant_id, -static_cast<ssize_t>(info.actual_size));

  m_stats.used_bytes.fetch_sub(info.actual_size, std::memory_order_relaxed);
  m_stats.allocated_bytes.fetch_sub(info.aligned_size, std::memory_order_relaxed);
  m_stats.deallocation_count.fetch_add(1, std::memory_order_relaxed);
  auto &subpool = m_subpools[info.pool_index];
  {
    std::scoped_lock pool_lock(subpool->mutex);
    insert_free_block(subpool.get(), FreeBlock{info.offset, info.aligned_size});
  }

  return res;
}

bool MemoryPool::expand(size_t additional_size) {
  if (!m_config.allow_expansion || m_config.is_sub_pool) return false;

  if (additional_size < m_config.min_expansion_size) return false;

  size_t small_pool_addition = static_cast<size_t>(additional_size * m_config.small_pool_ratio);
  size_t large_pool_addition = additional_size - small_pool_addition;

  bool success{true};
  if (small_pool_addition > 0) success &= expand_subpool(0, small_pool_addition);

  if (large_pool_addition > 0) success &= expand_subpool(1, large_pool_addition);

  if (success) {
    m_stats.expansion_count.fetch_add(1, std::memory_order_relaxed);
    log(LogLevel::INFO, "Expanded by " + format_size(additional_size));
  }
  return success;
}

bool MemoryPool::defragment() {
  if (!m_config.auto_defragmentation) return false;

  bool success{true};
  for (size_t i = 0; i < m_subpools.size(); ++i) success &= defragment_subpool(i);

  if (success) {
    m_stats.defragmentation_count.fetch_add(1, std::memory_order_relaxed);
    log(LogLevel::INFO, "Defragmentation completed");
  }

  return success;
}

void MemoryPool::reset() noexcept {
  // clean expired sub pool children.
  cleanup_expired_children();

  {
    std::scoped_lock lock(m_child_pools_mutex);
    if (!m_child_pools.empty()) return;
  }

  // reset all subpool.
  for (auto &subpool : m_subpools) {
    std::scoped_lock lock(subpool->mutex);
    subpool->current_offset = 0;
    subpool->free_blocks.clear();
  }

  // cleanup allocated track
  {
    std::scoped_lock lock(m_alloc_mutex);
    m_allocations.clear();
  }

  // reset the statistics
  {
    std::scoped_lock lock(m_tenant_mutex);
    for (auto &[_, tenant] : m_tenants) {
      tenant->current_usage.store(0, std::memory_order_relaxed);
      tenant->peak_usage.store(0, std::memory_order_relaxed);
      tenant->allocation_count.store(0, std::memory_order_relaxed);
    }
  }

  // reset pool statistics.
  m_stats.allocated_bytes.store(0, std::memory_order_relaxed);
  m_stats.used_bytes.store(0, std::memory_order_relaxed);
  m_stats.peak_usage.store(0, std::memory_order_relaxed);
  m_stats.allocation_count.store(0, std::memory_order_relaxed);
  m_stats.deallocation_count.store(0, std::memory_order_relaxed);
}

void MemoryPool::set_tenant_quota(const std::string &tenant_id, size_t quota) {
  std::scoped_lock lock(m_tenant_mutex);
  auto it = m_tenants.find(tenant_id);
  if (it != m_tenants.end())
    it->second->quota = quota;
  else
    m_tenants[tenant_id] = std::make_unique<TenantConfig>(tenant_id, quota);
}

size_t MemoryPool::get_tenant_usage(const std::string &tenant_id) const {
  std::scoped_lock lock(m_tenant_mutex);
  auto it = m_tenants.find(tenant_id);
  if (it != m_tenants.end()) return it->second->current_usage.load(std::memory_order_relaxed);
  return 0;
}

std::shared_ptr<MemoryPool> MemoryPool::create_sub_pool(size_t sub_pool_size, const std::string &tenant_name) {
  if (m_config.is_sub_pool) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Cannot create sub-pool from another sub-pool");
    return nullptr;
  }

  Config sub_config = m_config;
  sub_config.tenant_name = tenant_name;
  sub_config.initial_size = sub_pool_size;
  sub_config.is_sub_pool = true;
  sub_config.allow_expansion = false;
  // ===== set parent_pool =====
  sub_config.parent_pool = shared_from_this();

  auto sub_pool = std::make_shared<MemoryPool>(sub_config);
  void *sub_memory = allocate(sub_pool_size, SubPoolType::LARGE_BLOCK, tenant_name);
  if (!sub_memory) {
    log(LogLevel::WARNING, "Cannot create sub-pool '" + tenant_name + "' of " + format_size(sub_pool_size));
    return nullptr;
  }

  sub_pool->m_subpool_base = sub_memory;
  sub_pool->initialize_as_sub_pool(sub_memory, sub_pool_size);
  {
    std::scoped_lock lock(m_child_pools_mutex);
    m_child_pools.push_back(sub_pool);
  }

  log(LogLevel::INFO, "Created sub-pool '" + tenant_name + "' size: " + format_size(sub_pool_size));
  return sub_pool;
}

std::shared_ptr<MemoryPool> MemoryPool::create_from_parent(const std::shared_ptr<MemoryPool> &parent_pool,
                                                           const std::string &tenant_name, size_t sub_pool_size) {
  if (!parent_pool) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Parent pool cannot be null");
    return nullptr;
  }

  return parent_pool->create_sub_pool(sub_pool_size, tenant_name);
}

void MemoryPool::print_stats() const noexcept {
  auto s = m_stats.snapshot();

  auto format_fixed = [](double size, const std::string &unit) -> std::string {
    std::ostringstream oss;
    if (size < 10.0) {
      oss << std::fixed << std::setprecision(2) << size;
    } else if (size < 100.0) {
      oss << std::fixed << std::setprecision(1) << size;
    } else {
      oss << std::fixed << std::setprecision(0) << size;
    }
    oss << " " << unit;

    std::string result = oss.str();
    if (result.length() < 12) {
      return std::string(12 - result.length(), ' ') + result;
    }
    return result;
  };

  std::string total_capacity = format_fixed(s.total_capacity / (1024.0 * 1024.0), "MB");
  std::string allocated_bytes = format_fixed(s.allocated_bytes / (1024.0 * 1024.0), "MB");
  std::string used_bytes = format_fixed(s.used_bytes / (1024.0 * 1024.0), "MB");
  std::string peak_usage = format_fixed(s.peak_usage / (1024.0 * 1024.0), "MB");

  auto format_percent = [](double percent) -> std::string {
    std::ostringstream oss;
    if (percent == 0.0) {
      oss << " 0.0%";
    } else if (percent < 10.0) {
      oss << std::fixed << std::setprecision(1) << percent << "%";
    } else {
      oss << std::fixed << std::setprecision(0) << percent << "%";
    }
    std::string result = oss.str();
    if (result.length() < 4) result = " " + result;
    return result;
  };

  std::string usage_percent = format_percent(s.usage_percentage);
  std::string fragmentation = format_percent(s.fragmentation_ratio * 100);

  std::cout << "\n╔═══════════════════════════════════════════════════════════╗\n";
  std::cout << "║              MemoryPool Statistics                        ║\n";
  std::cout << "╠═══════════════════════════════════════════════════════════╣\n";
  std::cout << "║ Total Capacity:     " << total_capacity << "                      ║\n";
  std::cout << "║ Allocated:          " << allocated_bytes << "                      ║\n";
  std::cout << "║ Used:               " << used_bytes << " (" << usage_percent << ")                 ║\n";
  std::cout << "║ Peak Usage:         " << peak_usage << "                      ║\n";
  std::cout << "║ Fragmentation:      " << fragmentation << "                                ║\n";
  std::cout << "║                                                           ║\n";
  std::cout << "║ Allocations:        " << std::setw(10) << std::right << s.allocation_count
            << "                          ║\n";
  std::cout << "║ Deallocations:      " << std::setw(10) << std::right << s.deallocation_count
            << "                          ║\n";
  std::cout << "║ Failed Allocations: " << std::setw(10) << std::right << s.failed_allocations
            << "                          ║\n";
  std::cout << "║ Expansions:         " << std::setw(10) << std::right << s.expansion_count
            << "                          ║\n";
  std::cout << "║ Defragmentations:   " << std::setw(10) << std::right << s.defragmentation_count
            << "                          ║\n";
  std::cout << "╚═══════════════════════════════════════════════════════════╝\n";

  // Sub-pool details
  std::cout << "\n╔═══════════════════════════════════════════════════════════╗\n";
  std::cout << "║                    SubPool Details                        ║\n";
  std::cout << "╠═══════════════════════════════════════════════════════════╣\n";

  const char *pool_names[] = {"SMALL_BLOCK (64KB)", "LARGE_BLOCK (1MB)"};
  for (size_t i = 0; i < m_subpools.size(); ++i) {
    auto &subpool = m_subpools[i];
    std::scoped_lock lock(subpool->mutex);

    size_t used = subpool->current_offset;
    size_t free_blocks_size{0};
    for (const auto &fb : subpool->free_blocks) {
      free_blocks_size += fb.size;
    }

    double usage_pct = subpool->total_size > 0 ? (double)used * 100.0 / subpool->total_size : 0.0;

    std::string total_str = format_fixed(subpool->total_size / (1024.0 * 1024.0), "MB");
    std::string used_str = format_fixed(used / (1024.0 * 1024.0), "MB");
    std::string free_blocks_str = format_fixed(free_blocks_size / (1024.0 * 1024.0), "MB");
    std::string usage_pct_str = format_percent(usage_pct);

    std::cout << "║ " << std::setw(20) << std::left << pool_names[i] << "                                   ║\n";
    std::cout << "║   Total:          " << total_str << "                      ║\n";
    std::cout << "║   Used:           " << used_str << " (" << usage_pct_str << ")                 ║\n";
    std::cout << "║   Free Blocks:    " << std::setw(3) << std::right << subpool->free_blocks.size() << " ("
              << free_blocks_str << ")                ║\n";

    if (i < m_subpools.size() - 1) {
      std::cout << "║                                                           ║\n";
    }
  }
  std::cout << "╚═══════════════════════════════════════════════════════════╝\n";

  // Tenant statistics (if any)
  {
    std::scoped_lock lock(m_tenant_mutex);
    if (!m_tenants.empty()) {
      std::cout << "\n╔═══════════════════════════════════════════════════════════╗\n";
      std::cout << "║                    Tenant Usage                           ║\n";
      std::cout << "╠═══════════════════════════════════════════════════════════╣\n";

      size_t tenant_count{0};
      for (const auto &[id, tenant] : m_tenants) {
        tenant_count++;
        size_t usage = tenant->current_usage.load(std::memory_order_relaxed);
        size_t peak = tenant->peak_usage.load(std::memory_order_relaxed);

        std::string usage_str = format_fixed(usage / (1024.0 * 1024.0), "MB");
        std::string peak_str = format_fixed(peak / (1024.0 * 1024.0), "MB");
        std::string quota_str = format_fixed(tenant->quota / (1024.0 * 1024.0), "MB");

        std::string tenant_label = "Tenant " + id;
        std::cout << "║ " << std::setw(15) << std::left << tenant_label;

        if (tenant->quota > 0) {
          double pct = (double)usage * 100.0 / tenant->quota;
          std::string pct_str = format_percent(pct);

          std::cout << usage_str << " / " << quota_str << " (" << pct_str << ")            ║\n";
        } else {
          std::cout << usage_str << " (no quota)                     ║\n";
        }

        std::cout << "║   Peak:         " << peak_str << "                      ║\n";
        std::cout << "║   Allocations:  " << std::setw(10) << std::right
                  << tenant->allocation_count.load(std::memory_order_relaxed) << "                          ║\n";

        if (tenant_count < m_tenants.size()) {
          std::cout << "║                                                           ║\n";
        }
      }

      std::cout << "╚═══════════════════════════════════════════════════════════╝\n";
    }
  }

  std::cout << std::endl;
}

MemoryPool::PoolStats::Snapshot MemoryPool::stats() const noexcept { return m_stats.snapshot(); }

void MemoryPool::set_log_level(LogLevel level) { m_config.log_level = level; }

bool MemoryPool::validate_config() {
  if (m_config.small_pool_ratio < 0.0 || m_config.small_pool_ratio > 0.5) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Small pool ratio must be between 0.0 and 0.5");
    return false;
  }
  if (m_config.expansion_trigger_threshold <= 0.0 || m_config.expansion_trigger_threshold > 1.0) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Expansion trigger must be between 0.0 and 1.0");
    return false;
  }
  return true;
}

void MemoryPool::initialize_pools(size_t total_size) {
  if (total_size == 0) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "initialize_pools called with total_size=0");
    return;
  }

  // Clamp ratio defensively even though validate_config checks it
  double ratio = std::clamp(m_config.small_pool_ratio, 0.0, 0.5);
  size_t small_pool_size = static_cast<size_t>(static_cast<double>(total_size) * ratio);
  size_t large_pool_size = total_size - small_pool_size;

  // Sanity check: neither pool should exceed total
  assert(small_pool_size <= total_size);
  assert(large_pool_size <= total_size);

  auto reserve = [this](size_t requested) -> std::unique_ptr<SubPool> {
    for (size_t size = requested; size >= MIN_SUBPOOL_RESERVE_SIZE; size /= 2) {
      auto pool = std::make_unique<SubPool>(size, m_config.alignment);
      if (pool->memory_base) {
        if (size != requested) {
          log(LogLevel::WARNING, "Could not reserve " + format_size(requested) + ", settled for " + format_size(size) +
                                     ". Rapid capacity is reduced for the lifetime of this server.");
        }
        return pool;
      }
    }
    return nullptr;
  };

  auto small_pool = reserve(small_pool_size);
  auto large_pool = reserve(large_pool_size);
  if ((small_pool_size > 0 && !small_pool) || (large_pool_size > 0 && !large_pool)) {
    log(LogLevel::ERROR, "Failed to reserve " + format_size(total_size) +
                             " of memory; the Rapid engine will reject every table load. Lower "
                             "rapid_memory_size_max or free memory on the host.");
  }

  // total_capacity must describe the memory actually held, not what was asked
  // for -- expansion decisions and the usage percentages read it.
  const size_t small_actual = small_pool ? small_pool->total_size : 0;
  const size_t large_actual = large_pool ? large_pool->total_size : 0;

  m_subpools.push_back(small_pool ? std::move(small_pool) : std::make_unique<SubPool>(size_t{0}, m_config.alignment));
  m_subpools.push_back(large_pool ? std::move(large_pool) : std::make_unique<SubPool>(size_t{0}, m_config.alignment));

  m_stats.total_capacity.store(small_actual + large_actual, std::memory_order_relaxed);
}

void MemoryPool::initialize_as_sub_pool(void *parent_memory, size_t size) {
  m_subpool_base = parent_memory;
  m_subpools.clear();

  // create ONLY ONE pool for subpool. using whole size.
  auto single_subpool = std::make_unique<SubPool>(parent_memory, size);
  single_subpool->parent_ref = m_config.parent_pool;
  m_subpools.push_back(std::move(single_subpool));  // only index 0

  m_stats.total_capacity.store(size, std::memory_order_relaxed);

  log(LogLevel::INFO, "Sub-pool initialized with " + format_size(size));
}

void *MemoryPool::allocate_from_pool(int pool_idx, size_t aligned_size, size_t actual_size,
                                     const std::string &tenant_id) {
  if (unlikely(aligned_size == 0)) aligned_size = m_config.alignment;
  if (aligned_size == 0) return nullptr;

  if (pool_idx < 0 || pool_idx >= static_cast<int>(m_subpools.size())) return nullptr;

  auto &subpool = m_subpools[pool_idx];
  if (!subpool) return nullptr;

  std::scoped_lock lock(subpool->mutex);
  if (!subpool->memory_base) return nullptr;

  if (subpool->current_offset > subpool->total_size) return nullptr;

  void *ptr = try_allocate_from_free_blocks(subpool.get(), aligned_size);
  if (ptr) {
#ifndef NDEBUG
    const size_t req_align = std::max(m_config.alignment, sizeof(void *));
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    if (addr % req_align != 0) {
      log(LogLevel::ERROR, "BUG: Unaligned pointer from free_blocks: " + std::to_string(addr));
      assert(false && "Alignment violation");
      return nullptr;
    }
#endif
    record_allocation(ptr, aligned_size, actual_size, pool_idx, tenant_id);
    return ptr;
  }

  // allocate from consective memory space.
  const size_t required_alignment = std::max(m_config.alignment, sizeof(void *));
  const uintptr_t tail_addr = reinterpret_cast<uintptr_t>(subpool->memory_base) + subpool->current_offset;
  const uintptr_t aligned_tail = align_up(tail_addr, required_alignment);
  const size_t padding = aligned_tail - tail_addr;
  const size_t total_needed = padding + aligned_size;

  //  space check.
  if (subpool->current_offset + total_needed > subpool->total_size) {
    return nullptr;
  }

#ifndef NDEBUG
  assert(padding < required_alignment && "Padding overflow");
  assert(aligned_tail >= tail_addr && "Alignment regression");
  assert(total_needed >= aligned_size && "Size underflow");
#endif

  // update offset
  subpool->current_offset += total_needed;
  ptr = reinterpret_cast<void *>(aligned_tail);

#ifndef NDEBUG
  assert(reinterpret_cast<uintptr_t>(ptr) % required_alignment == 0 && "Final alignment failed");
  assert(ptr >= subpool->memory_base && ptr < static_cast<char *>(subpool->memory_base) + subpool->total_size);
  assert(static_cast<char *>(ptr) + aligned_size <=
         static_cast<char *>(subpool->memory_base) + subpool->current_offset);
#endif

  record_allocation(ptr, aligned_size, actual_size, pool_idx, tenant_id);
  return ptr;
}

void *MemoryPool::try_allocate_from_free_blocks(SubPool *subpool, size_t aligned_size) {
  const size_t required_alignment = std::max(m_config.alignment, sizeof(void *));
  const uintptr_t base_addr = reinterpret_cast<uintptr_t>(subpool->memory_base);

  for (auto it = subpool->free_blocks.begin(); it != subpool->free_blocks.end(); ++it) {
    const uintptr_t block_addr = base_addr + it->offset;
    const uintptr_t aligned_addr = align_up(block_addr, required_alignment);
    const size_t head_padding = static_cast<size_t>(aligned_addr - block_addr);

    if (it->size < head_padding || it->size - head_padding < aligned_size) continue;

    const size_t block_offset = it->offset;
    const size_t block_size = it->size;
    subpool->free_blocks.erase(it);

    const size_t alloc_offset = block_offset + head_padding;
    const size_t tail_size = block_size - head_padding - aligned_size;

    // Hand both ends back to the free list. The previous version shrank the
    // block past its alignment padding and erased whatever tail was smaller
    // than one alignment unit, so every reuse quietly retired up to
    // 2 * CACHE_LINE_SIZE of pool capacity -- unrecoverable, because
    // deallocate() only ever returns the exact [alloc_offset, aligned_size)
    // span it was given. insert_free_block() re-merges with the neighbours.
    if (head_padding > 0) insert_free_block(subpool, FreeBlock{block_offset, head_padding});
    if (tail_size > 0) insert_free_block(subpool, FreeBlock{alloc_offset + aligned_size, tail_size});

    return static_cast<char *>(subpool->memory_base) + alloc_offset;
  }
  return nullptr;
}

void MemoryPool::record_allocation(void *ptr, size_t aligned_size, size_t actual_size, int pool_index,
                                   const std::string &tenant_id) {
  size_t offset = static_cast<char *>(ptr) - static_cast<char *>(m_subpools[pool_index]->memory_base);
  // Record allocation metadata
  {
    std::scoped_lock lock(m_alloc_mutex);
    m_allocations[ptr] = AllocationInfo{offset, aligned_size, actual_size, pool_index, tenant_id};
  }

  // Update tenant usage
  if (!tenant_id.empty()) {
    update_tenant_usage(tenant_id, actual_size);

    std::scoped_lock lock(m_tenant_mutex);
    auto it = m_tenants.find(tenant_id);
    if (it != m_tenants.end()) it->second->allocation_count.fetch_add(1, std::memory_order_relaxed);
  }

  // Update pool statistics
  m_stats.allocated_bytes.fetch_add(aligned_size, std::memory_order_relaxed);
  m_stats.used_bytes.fetch_add(actual_size, std::memory_order_relaxed);
  m_stats.allocation_count.fetch_add(1, std::memory_order_relaxed);
  update_peak_usage();
}

bool MemoryPool::expand_subpool(int pool_index, size_t additional_size) {
  auto &subpool = m_subpools[pool_index];
  std::scoped_lock lock(subpool->mutex);

  // Growing means moving: there is no way to extend an aligned_alloc block in
  // place, so this has to allocate a new region and copy. Every pointer this
  // sub-pool has already handed out points into the OLD region, and nothing
  // hands those pointers back to be fixed up -- CU::m_data holds one for the
  // life of the CU, and a child sub-pool's m_subpool_base holds another. So
  // the copy-and-free below is a use-after-free of every live allocation the
  // moment there is one, and the sub-pool destructor's "is this pointer inside
  // my region" scan silently stops matching as well.
  //
  // Refuse to move a region that anything is still using. Growth is only safe
  // while the region is untouched, which in practice means never -- expansion
  // is triggered *because* the region filled up. Making the pool genuinely
  // growable needs SubPool to own a list of regions and allocations to be
  // addressed by (region, offset) rather than a single base plus offset; until
  // then a full pool is a full pool, and rapid_memory_size_max is the knob.
  if (subpool->current_offset != 0) {
    log(LogLevel::WARNING,
        "Refusing to grow sub-pool " + std::to_string(pool_index) + ": " + format_size(subpool->current_offset) +
            " is already handed out and moving the region would invalidate it. Raise rapid_memory_size_max instead.");
    return false;
  }

  size_t new_size = subpool->total_size + additional_size;
  void *new_memory = aligned_alloc_portable(m_config.alignment, new_size);
  if (!new_memory) return false;

  free_aligned_portable(subpool->memory_base);

  subpool->memory_base = new_memory;
  subpool->total_size = new_size;
  subpool->free_blocks.clear();

  m_stats.total_capacity.fetch_add(additional_size, std::memory_order_relaxed);
  return true;
}

bool MemoryPool::defragment_subpool(int pool_index) {
  auto &subpool = m_subpools[pool_index];
  std::scoped_lock lock(subpool->mutex);

  if (subpool->free_blocks.empty()) return true;  // Nothing to defragment
  merge_adjacent_free_blocks(subpool.get());
  return true;
}

void MemoryPool::insert_free_block(SubPool *subpool, FreeBlock block) {
  // The free list is kept sorted by offset and free of adjacent pairs, so a
  // release only has to find its slot and touch its two neighbours. It used to
  // push_back and then re-sort the entire list on every single deallocate --
  // O(n log n) per free, so tearing down a sub-pool with n blocks cost
  // O(n^2 log n) and got slower the more there was to release.
  auto &blocks = subpool->free_blocks;
  auto pos = std::lower_bound(blocks.begin(), blocks.end(), block.offset,
                              [](const FreeBlock &b, size_t offset) { return b.offset < offset; });

  // Merge into the preceding block when they touch, then check whether that
  // closed the gap to the following one as well.
  if (pos != blocks.begin()) {
    auto prev = std::prev(pos);
    if (prev->offset + prev->size == block.offset) {
      prev->size += block.size;
      auto next = std::next(prev);
      if (next != blocks.end() && prev->offset + prev->size == next->offset) {
        prev->size += next->size;
        blocks.erase(next);
      }
      return;
    }
  }

  // Otherwise extend the following block downwards, if it starts where this
  // one ends.
  if (pos != blocks.end() && block.offset + block.size == pos->offset) {
    pos->offset = block.offset;
    pos->size += block.size;
    return;
  }

  blocks.insert(pos, block);
}

void MemoryPool::merge_adjacent_free_blocks(SubPool *subpool) {
  if (subpool->free_blocks.size() < 2) return;  // Need at least 2 blocks to merge

  std::sort(subpool->free_blocks.begin(), subpool->free_blocks.end(),
            [](const FreeBlock &a, const FreeBlock &b) constexpr { return a.offset < b.offset; });

  std::vector<FreeBlock> merged;
  merged.reserve(subpool->free_blocks.size());

  FreeBlock current = subpool->free_blocks[0];
  for (size_t i = 1; i < subpool->free_blocks.size(); ++i) {
    const auto &next = subpool->free_blocks[i];

    if (current.offset + current.size == next.offset) {
      current.size += next.size;
    } else {
      merged.push_back(current);
      current = next;
    }
  }
  merged.push_back(current);
  subpool->free_blocks = std::move(merged);
}

bool MemoryPool::check_tenant_quota(const std::string &tenant_id, size_t size) {
  std::scoped_lock lock(m_tenant_mutex);
  auto it = m_tenants.find(tenant_id);
  if (it == m_tenants.end()) return true;  // No quota configured, allow allocation

  auto &tenant = it->second;
  if (tenant->quota == 0) return false;  // Tenant disabled

  size_t current = tenant->current_usage.load(std::memory_order_relaxed);
  return (current + size <= tenant->quota);
}

void MemoryPool::update_tenant_usage(const std::string &tenant_id, ssize_t delta) {
  std::scoped_lock lock(m_tenant_mutex);
  auto it = m_tenants.find(tenant_id);
  if (it != m_tenants.end()) {
    if (delta > 0) {
      size_t new_usage = it->second->current_usage.fetch_add(delta, std::memory_order_relaxed) + delta;
      size_t peak = it->second->peak_usage.load(std::memory_order_relaxed);
      while (new_usage > peak &&
             !it->second->peak_usage.compare_exchange_weak(peak, new_usage, std::memory_order_relaxed)) {
      }
    } else {
      it->second->current_usage.fetch_sub(-delta, std::memory_order_relaxed);
    }
  }
}

void MemoryPool::update_peak_usage() noexcept {
  size_t cur = m_stats.used_bytes.load(std::memory_order_relaxed);
  size_t peak = m_stats.peak_usage.load(std::memory_order_relaxed);
  while (cur > peak && !m_stats.peak_usage.compare_exchange_weak(peak, cur, std::memory_order_relaxed)) {
  }
}

void MemoryPool::monitor_loop() {
  int thread_id = g_monitor_thread_counter.fetch_add(1, std::memory_order_relaxed);
#ifdef SHANNON_POSIX_PLATFORM
  char tname[16] = {0};
  snprintf(tname, sizeof(tname), "rpd_mem_mon_%d", thread_id);
  pthread_setname_np(pthread_self(), tname);
#else
  wchar_t tname[16] = {0};
  _snwprintf(tname, sizeof(tname) / sizeof(wchar_t), L"rpd_mem_mon_%d", thread_id);
  SetThreadDescription(GetCurrentThread(), tname);
#endif

  bool expansion_attempted{false};
  while (!m_shutdown.load(std::memory_order_acquire)) {
    cleanup_expired_children();

    auto s = m_stats.snapshot();
    if (m_config.allow_expansion && s.usage_percentage >= 85.0) {
      // Once only. expand_subpool() refuses to move a region anything is
      // still using, which is every region that has ever served an
      // allocation, so retrying on each tick just reprints the same warning
      // forever. Reset the latch if usage drops back down.
      if (!expansion_attempted) {
        expansion_attempted = true;
        expand(std::max(m_config.initial_size / 4, m_config.min_expansion_size));
      }
    } else {
      expansion_attempted = false;
    }
    if (m_config.auto_defragmentation && s.fragmentation_ratio >= 0.3) {
      defragment();
    }

    // Sleep in 1-second slices so shutdown is noticed within ~1s.
    for (int i = 0; i < 5 && !m_shutdown.load(std::memory_order_acquire); i++) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
  }
}

void MemoryPool::cleanup() noexcept {
  m_subpools.clear();
  m_allocations.clear();
  m_tenants.clear();
  m_child_pools.clear();
}

void MemoryPool::cleanup_expired_children() noexcept {
  std::scoped_lock lock(m_child_pools_mutex);
  size_t old_size = m_child_pools.size();
  m_child_pools.erase(std::remove_if(m_child_pools.begin(), m_child_pools.end(),
                                     [](const std::weak_ptr<MemoryPool> &wp) { return wp.expired(); }),
                      m_child_pools.end());

  if (m_child_pools.size() < old_size) {
    log(LogLevel::DEBUG, "Cleaned " + std::to_string(old_size - m_child_pools.size()) + " expired sub-pools");
  }
}

void *MemoryPool::aligned_alloc_portable(size_t alignment, size_t size) noexcept {
  constexpr size_t MAX_POOL_ALLOC = size_t(1) << 40;  // 1TB
  if (size == 0 || size > MAX_POOL_ALLOC) return nullptr;
  size_t min_alignment = std::max(alignment, sizeof(void *));
  size_t adjusted_size = ((size + min_alignment - 1) / min_alignment) * min_alignment;

#if defined(_MSC_VER)
  return _aligned_malloc(adjusted_size, min_alignment);
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(SHANNON_MACOS_PLATFORM)
  return std::aligned_alloc(min_alignment, adjusted_size);
#else
  void *ptr{nullptr};
  if (posix_memalign(&ptr, min_alignment, adjusted_size) != 0) return nullptr;
  return ptr;
#endif
}

void MemoryPool::free_aligned_portable(void *ptr) noexcept {
#if defined(_MSC_VER)
  _aligned_free(ptr);
#else
  std::free(ptr);
#endif
}

std::string MemoryPool::format_size(size_t bytes) {
  const char *units[] = {"B", "KB", "MB", "GB", "TB"};
  int unit{0};
  double size = static_cast<double>(bytes);
  while (size >= 1024.0 && unit < 4) {
    size /= 1024.0;
    unit++;
  }
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2) << size << " " << units[unit];
  return oss.str();
}

void MemoryPool::log(LogLevel level, const std::string &message) const {
  DBUG_PRINT("memory_pool", ("[%d] %s", static_cast<int>(level), message.c_str()));

  if (level < LogLevel::WARNING) return;

  // This used to build `line` and drop it, so every pool warning and error --
  // reservation failures, sub-pools destroyed with live allocations, refused
  // growth -- was invisible in a release build.
  const std::string line = "Rapid MemoryPool[" + get_tenant_name() + "]: " + message;
  if (level >= LogLevel::ERROR)
    sql_print_error("%s", line.c_str());
  else
    sql_print_warning("%s", line.c_str());
}
}  // namespace Utils
}  // namespace ShannonBase
