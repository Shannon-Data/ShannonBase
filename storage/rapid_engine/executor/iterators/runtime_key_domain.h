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
class RuntimeKeyDomain {
 public:
  static constexpr size_t kMaxKeys = 1U << 20;

  void Reset() {
    m_keys.clear();
    m_finalized = false;
    m_disabled = false;
  }

  void Disable() {
    m_keys.clear();
    m_finalized = true;
    m_disabled = true;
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
  }

  bool IsReady() const { return m_finalized; }

  bool IsDisabled() const { return m_disabled; }

  size_t size() const { return m_keys.size(); }

  bool Contains(int64_t key) const {
    if (!m_finalized) return true;
    if (m_disabled) return true;
    return std::binary_search(m_keys.begin(), m_keys.end(), key);
  }

 private:
  std::vector<int64_t> m_keys;
  bool m_finalized{false};
  bool m_disabled{false};
};

}  // namespace Executor
}  // namespace ShannonBase
#endif  // __SHANNONBASE_RUNTIME_KEY_DOMAIN_H__
