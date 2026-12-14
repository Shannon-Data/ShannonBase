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

   Copyright (c) 2023, Shannon Data AI and/or its affiliates.

   The fundmental code for imcs.
*/
#ifndef __SHANNONBASE_INDEX_H__
#define __SHANNONBASE_INDEX_H__

#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "storage/rapid_engine/imcs/index/art/art.h"

namespace ShannonBase {
namespace Imcs {
namespace Index {
template <typename key_t, typename value_t>
class Index {
 public:
  enum class IndexType { ART = 0, B_TREE };

  explicit Index() : m_type(IndexType::ART) { init_impl(); }

  explicit Index(std::string name) : m_name(std::move(name)), m_type(IndexType::ART) { init_impl(); }

  explicit Index(std::string name, IndexType type) : m_name(std::move(name)), m_type(type) {
    if (m_type == IndexType::ART) init_impl();
  }

  virtual ~Index() {
    if (m_impl) {
      m_impl->ART_tree_destroy();
      m_impl.reset();
    }
  }

  Index(Index &&) = delete;
  Index &operator=(Index &&) = delete;

  inline bool initialized() const { return m_inited; }

  bool has_versioned_keys() const { return m_versioned_keys.load(std::memory_order_acquire); }

  void retain_versioned_keys() { m_versioned_keys.store(true, std::memory_order_release); }

  inline void set_name(const std::string &name) { m_name = name; }

  inline ART::Art_node *root() const { return m_impl ? m_impl->root() : nullptr; }

  inline ART *impl() const { return m_impl.get(); }

  /**
   * Insert @a value under @a key.  Returns 0 on success, non-zero when the
   * entry was NOT inserted.
   *
   * Uses ART_try_insert(), which distinguishes inserted / duplicate (a no-op
   * that counts as success) / rejected.  Reporting rejection is what lets a
   * caller notice an index that never got its entry (see Table::build_index()).
   */
  int insert(key_t *key, size_t key_len, value_t *value, size_t value_len) {
    if (!initialized() || key == nullptr || key_len == 0 || value == nullptr || value_len == 0) return 1;
    // ART_try_insert reports what actually happened.  The old code could not
    // tell "inserted" from "silently dropped", so a refused insert (value width
    // mismatch, value too large, key that is a prefix of another) looked like
    // success.  A repeat of an existing (key, value) is a deliberate no-op.
    const auto r = m_impl->ART_try_insert(reinterpret_cast<const unsigned char *>(key), static_cast<int>(key_len),
                                          value, static_cast<uint32_t>(value_len));
    return r == ART::InsertResult::REJECTED ? 1 : 0;
  }

  /**
   * Move one value from old_key to new_key atomically (single exclusive lock),
   * so concurrent readers never see the row under neither key.  Use this for
   * index-key updates instead of remove() + insert().  Returns 0 on success,
   * 1 if the new entry was refused (the old entry is then left in place).
   */
  int move(key_t *old_key, size_t old_len, key_t *new_key, size_t new_len, value_t *value, size_t value_len) {
    if (!initialized() || !old_key || !old_len || !new_key || !new_len || !value || !value_len) return 1;
    const auto r = m_impl->ART_move_value(reinterpret_cast<const unsigned char *>(old_key), static_cast<int>(old_len),
                                          reinterpret_cast<const unsigned char *>(new_key), static_cast<int>(new_len),
                                          value, static_cast<uint32_t>(value_len));
    return r == ART::InsertResult::REJECTED ? 1 : 0;
  }

  int remove(key_t *key, size_t key_len) {
    if (!initialized()) return 1;
    void *p = m_impl->ART_delete(reinterpret_cast<const unsigned char *>(key), static_cast<int>(key_len));
    return p ? 0 : 1;
  }

  /**
   * Remove one value from the leaf addressed by `key` (non-unique indexes may
   * hold several values per key).  Use this for rollback paths so undoing one
   * row never drops the whole key entry and its sibling rowids.
   */
  int remove(key_t *key, size_t key_len, value_t *value, size_t value_len) {
    if (!initialized()) return 1;
    void *p = m_impl->ART_delete_value(reinterpret_cast<const unsigned char *>(key), static_cast<int>(key_len), value,
                                       static_cast<uint32_t>(value_len));
    return p ? 0 : 1;
  }

  /**
   * Look up `key` and copy its row id into *out; true when the key was found.
   *
   * The value is copied while the tree lock is held rather than borrowed from
   * the leaf. Returning a pointer into the tree, which this used to do, hands
   * the caller an address that is already unprotected: a concurrent writer may
   * free the leaf between the lookup and the caller's read.
   */
  bool lookup(key_t *key, size_t key_len, value_t *out) {
    if (!initialized() || !key || !key_len || !out) return false;
    return m_impl->ART_search_copy(reinterpret_cast<const unsigned char *>(key), static_cast<int>(key_len), out,
                                   static_cast<uint32_t>(sizeof(value_t)));
  }

  /**
   * maximum — write the idx-th value of the maximum-key leaf into *out.
   * Returns 0 on success, 1 on failure.
   */
  int maximum(value_t *out, size_t /*value_len*/, uint idx) {
    if (!initialized() || !out) return 1;
    // Copy under the tree lock.  Reading through a leaf pointer the lock no
    // longer covers is a use-after-free the moment a writer runs.
    return m_impl->ART_maximum_copy(out, static_cast<uint32_t>(sizeof(value_t)), idx) ? 0 : 1;
  }

  /**
   * minimum — write the idx-th value of the minimum-key leaf into *out.
   * Returns 0 on success, 1 on failure.
   */
  int minimum(value_t *out, size_t /*value_len*/, uint idx) {
    if (!initialized() || !out) return 1;
    return m_impl->ART_minimum_copy(out, static_cast<uint32_t>(sizeof(value_t)), idx) ? 0 : 1;
  }

  IndexType type() const { return m_type; }

 private:
  void init_impl() {
    if (m_type != IndexType::ART) return;
    m_impl = std::make_unique<ART>();
    m_impl->ART_tree_init();
    m_inited = m_impl->Art_initialized();
  }

  bool m_inited{false};
  std::atomic<bool> m_versioned_keys{false};
  std::string m_name;
  IndexType m_type{IndexType::ART};
  std::unique_ptr<ART> m_impl{nullptr};
};
}  // namespace Index
}  // namespace Imcs
}  // namespace ShannonBase
#endif  // __SHANNONBASE_INDEX_H__