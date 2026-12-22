/**
   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is also distributed with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link them to the applicable exception.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

   Copyright (c) 2023, 2026, Shannon Data AI and/or its affiliates.
*/
#ifndef __SHANNONBASE_RUNTIME_KEY_DOMAIN_H__
#define __SHANNONBASE_RUNTIME_KEY_DOMAIN_H__

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ShannonBase {
namespace Executor {

// Exact integer key set populated from a join build side and read by a probe
// aggregate, so the aggregate only groups keys the outer join can match.
class RuntimeJoinKeySet {
 public:
  static constexpr size_t kMaxKeys = 1U << 20;
  static constexpr uint64_t kMaxBitsetBits = 4ull * 1024 * 1024;
  static constexpr size_t kMaxHashSlots = 1u << 22;

  void Reset() {
    m_keys.clear();
    m_bitset.clear();
    m_hash_slots.clear();
    m_min_key = 0;
    m_max_key = 0;
    m_finalized = false;
    m_disabled = false;
    m_use_bitset = false;
    m_use_hash = false;
  }

  void Disable() {
    m_keys.clear();
    m_bitset.clear();
    m_hash_slots.clear();
    m_finalized = true;
    m_disabled = true;
    m_use_bitset = false;
    m_use_hash = false;
  }

  bool Add(int64_t key) {
    if (m_disabled || m_keys.size() >= kMaxKeys) {
      Disable();
      return false;
    }
    m_keys.push_back(key);
    return true;
  }

  void Finalize() {
    if (m_disabled) return;
    std::sort(m_keys.begin(), m_keys.end());
    m_keys.erase(std::unique(m_keys.begin(), m_keys.end()), m_keys.end());
    m_finalized = true;
    m_use_bitset = false;
    m_use_hash = false;
    m_bitset.clear();
    m_hash_slots.clear();
    if (m_keys.empty()) return;

    m_min_key = m_keys.front();
    m_max_key = m_keys.back();
    const uint64_t span = static_cast<uint64_t>(m_max_key) - static_cast<uint64_t>(m_min_key);
    if (span < kMaxBitsetBits) {
      const size_t bytes = static_cast<size_t>((span + 8) / 8);
      m_bitset.assign(bytes, 0);
      for (int64_t key : m_keys) {
        const uint64_t bit = static_cast<uint64_t>(key) - static_cast<uint64_t>(m_min_key);
        m_bitset[bit >> 3] |= static_cast<uint8_t>(1u << (bit & 7));
      }
      m_use_bitset = true;
      return;
    }

    size_t slots{16};
    const size_t wanted = m_keys.size() * 2;
    while (slots < wanted && slots < kMaxHashSlots) slots <<= 1;
    if (slots < wanted) return;  // large sparse set: keep sorted binary search fallback.
    m_hash_slots.assign(slots, 0);
    const size_t mask = slots - 1;
    for (size_t i = 0; i < m_keys.size(); ++i) {
      uint64_t h = static_cast<uint64_t>(m_keys[i]);
      h ^= h >> 33;
      h *= 0xff51afd7ed558ccdULL;
      h ^= h >> 33;
      h *= 0xc4ceb9fe1a85ec53ULL;
      h ^= h >> 33;
      size_t slot = h & mask;
      while (m_hash_slots[slot] != 0) slot = (slot + 1) & mask;
      m_hash_slots[slot] = static_cast<uint32_t>(i + 1);
    }
    m_use_hash = true;
  }

  bool IsReady() const { return m_finalized; }

  bool IsDisabled() const { return m_disabled; }

  size_t size() const { return m_keys.size(); }

  bool Contains(int64_t key) const {
    if (!m_finalized || m_disabled) return true;
    if (m_keys.empty()) return false;
    if (m_use_bitset) {
      if (key < m_min_key || key > m_max_key) return false;
      const uint64_t bit = static_cast<uint64_t>(key) - static_cast<uint64_t>(m_min_key);
      return (m_bitset[bit >> 3] & static_cast<uint8_t>(1u << (bit & 7))) != 0;
    }
    if (m_use_hash) {
      uint64_t h = static_cast<uint64_t>(key);
      h ^= h >> 33;
      h *= 0xff51afd7ed558ccdULL;
      h ^= h >> 33;
      h *= 0xc4ceb9fe1a85ec53ULL;
      h ^= h >> 33;
      const size_t mask = m_hash_slots.size() - 1;
      for (size_t slot = h & mask; m_hash_slots[slot] != 0; slot = (slot + 1) & mask) {
        if (m_keys[m_hash_slots[slot] - 1] == key) return true;
      }
      return false;
    }
    return std::binary_search(m_keys.begin(), m_keys.end(), key);
  }

 private:
  std::vector<int64_t> m_keys;
  std::vector<uint8_t> m_bitset;
  std::vector<uint32_t> m_hash_slots;

  int64_t m_min_key{0};
  int64_t m_max_key{0};
  bool m_finalized{false};
  bool m_disabled{false};
  bool m_use_bitset{false};
  bool m_use_hash{false};
};

}  // namespace Executor
}  // namespace ShannonBase
#endif  // __SHANNONBASE_RUNTIME_KEY_DOMAIN_H__
