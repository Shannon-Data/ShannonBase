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
#ifndef SHANNON_ROW_IMAGE_BUFFER_H
#define SHANNON_ROW_IMAGE_BUFFER_H
#include <array>
#include <memory>
#include <mutex>
#include <new>

namespace ShannonBase {
// Producer-local cache; ownership follows the record across asynchronous apply
// and producer exit. Returning a buffer never allocates. Large rows bypass it.
class RowImageBufferPool {
 public:
  using Buffer = unsigned char[];

  // Never throws: a failed allocation returns an empty buffer, so the caller can
  // report OOM instead of unwinding through the SQL layer.
  static std::shared_ptr<Buffer> acquire(size_t bytes) {
    if (!bytes) return {};
    if (bytes > kMaxBuffer) return std::shared_ptr<Buffer>(new (std::nothrow) unsigned char[bytes]);
    thread_local std::shared_ptr<RowImageBufferPool> pool(new (std::nothrow) RowImageBufferPool());
    if (!pool) return std::shared_ptr<Buffer>(new (std::nothrow) unsigned char[bytes]);
    size_t capacity = 256;
    while (capacity < bytes) capacity *= 2;
    // Reused bytes are not zeroed: callers must initialize and track the valid length.
    auto buffer = pool->take(capacity);
    if (!buffer) buffer = std::unique_ptr<Buffer>(new (std::nothrow) unsigned char[capacity]);
    if (!buffer) return {};
    return std::shared_ptr<Buffer>(buffer.release(), [owner = pool, capacity](unsigned char *data) {
      owner->put(std::unique_ptr<Buffer>(data), capacity);
    });
  }

 private:
  static constexpr size_t kMaxBuffer = 64 * 1024;
  static constexpr size_t kMaxCachedBytes = 1024 * 1024;

  struct Slot {
    std::unique_ptr<Buffer> buffer;
    size_t capacity{0};
  };

  std::unique_ptr<Buffer> take(size_t capacity) {
    std::lock_guard guard(m_mutex);
    for (size_t i = m_count; i > 0; --i) {
      auto &slot = m_slots[i - 1];
      if (slot.capacity == capacity) {
        m_cached_bytes -= capacity;
        auto buffer = std::move(slot.buffer);
        --m_count;
        if (i - 1 != m_count) slot = std::move(m_slots[m_count]);
        return buffer;
      }
    }
    return {};
  }

  void put(std::unique_ptr<Buffer> buffer, size_t capacity) {
    std::lock_guard guard(m_mutex);
    if (m_cached_bytes + capacity > kMaxCachedBytes || m_count == m_slots.size()) return;
    auto &slot = m_slots[m_count++];
    slot.capacity = capacity;
    slot.buffer = std::move(buffer);
    m_cached_bytes += capacity;
  }

  std::mutex m_mutex;
  std::array<Slot, 256> m_slots;
  size_t m_count{0};
  size_t m_cached_bytes{0};
};

}  // namespace ShannonBase
#endif
