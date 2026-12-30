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
#ifndef __SHANNONBASE_ART_ITERATOR_H__
#define __SHANNONBASE_ART_ITERATOR_H__

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "storage/rapid_engine/imcs/index/art/art.h"

namespace ShannonBase {
namespace Imcs {
namespace Index {
/**
 * Bidirectional ART cursor.
 *
 * The path stores, for every internal node on the current leaf path, the edge
 * label used to reach the child below it.  That is the ART equivalent of a
 * B+Tree cursor's parent/slot stack: successor/predecessor walks up until a
 * right/left sibling exists, then descends to the leftmost/rightmost leaf.
 *
 * `seek_ge()` and `seek_le()` use Rapid's boundary-prefix semantics.  A shorter
 * multipart boundary is treated as the whole equivalence class of full ART
 * keys having that canonical byte prefix:
 *
 *   seek_ge(prefix, inclusive=true)  -> first key with that prefix
 *   seek_ge(prefix, inclusive=false) -> first key after that prefix group
 *   seek_le(prefix, inclusive=true)  -> last key with that prefix
 *   seek_le(prefix, inclusive=false) -> last key before that prefix group
 *
 * This matches the range semantics previously implemented by scanning from the
 * left and applying prefix_compare(), but does so in O(tree height).
 *
 * The caller holds tree_mutex for every step. Path entries and leaf
 * pointers are borrowed. A writer can recycle them between steps, so
 * resync_if_changed checks the tree version before dereferencing any
 * retained position and re-seeks using the saved key/value.
 */
template <typename key_t, typename value_t>
class ARTIterator {
  struct PathEntry {
    ART::ArtNodePtr node;
    int edge_label{-1};
  };

  enum class RangeCheckResult { BELOW_START = 0, IN_RANGE, ABOVE_END };

  struct ChildResult {
    const ART::ArtNodePtr *slot{nullptr};
    int label{-1};

    const ART::ArtNodePtr &ref() const { return *slot; }

    explicit operator bool() const { return slot != nullptr && *slot != nullptr; }
  };

 public:
  // art->tree() takes ART::m_node_mutex, so it is read here, once, while the
  // caller holds no tree_mutex.  Taking it later, under tree_mutex, inverts the
  // lock order ART_tree_destroy() uses and can deadlock.
  explicit ARTIterator(ART *art) : m_art(art), m_tree(art ? art->tree() : nullptr) {}

  /** Configure a forward range and position on its first physical candidate. */
  void init_scan(const key_t *startkey, int startkey_len, bool start_inclusive, const key_t *endkey, int endkey_len,
                 bool end_inclusive) {
    set_range(startkey, startkey_len, start_inclusive, endkey, endkey_len, end_inclusive);
    seek_ge(m_start_key.data(), static_cast<uint32_t>(m_start_key.size()), m_start_incl);
  }

  /** Configure a reverse range and position on its last physical candidate. */
  void init_reverse_scan(const key_t *startkey, int startkey_len, bool start_inclusive, const key_t *endkey,
                         int endkey_len, bool end_inclusive) {
    set_range(startkey, startkey_len, start_inclusive, endkey, endkey_len, end_inclusive);
    seek_le(m_end_key.data(), static_cast<uint32_t>(m_end_key.size()), m_end_incl);
  }

  /** B+Tree-style lower_bound: position at the first key >= target. */
  bool lower_bound(const unsigned char *target, uint32_t target_len) { return seek_ge(target, target_len, true); }

  /** B+Tree-style upper_bound: position after target's complete prefix group. */
  bool upper_bound(const unsigned char *target, uint32_t target_len) { return seek_ge(target, target_len, false); }

  /** Position at the first key >= target (or strictly after target's prefix group). */
  bool seek_ge(const unsigned char *target, uint32_t target_len, bool inclusive = true) {
    return position(target, target_len, inclusive, false);
  }

  /** Position at the last key <= target (or strictly before target's prefix group). */
  bool seek_le(const unsigned char *target, uint32_t target_len, bool inclusive = true) {
    return position(target, target_len, inclusive, true);
  }

  bool first() { return seek_ge(nullptr, 0); }
  bool last() { return seek_le(nullptr, 0); }

 private:
  // A public seek supersedes any previous result. Save its exact target
  // until the first emission, even when it differs from the scan bounds.
  bool position(const unsigned char *target, uint32_t len, bool inclusive, bool reverse) {
    m_has_last = false;
    m_reverse = reverse;
    m_seek_inclusive = inclusive;
    if (target && len)
      m_last_key.assign(target, target + len);
    else
      m_last_key.clear();
    return reposition(reverse, inclusive);
  }

  bool reposition(bool reverse, bool inclusive) {
    clear_position();
    if (m_last_key.empty()) {
      auto root = tree_root();
      return root && (reverse ? descend_rightmost(root, true) : descend_leftmost(root, true));
    }
    const auto len = static_cast<uint32_t>(m_last_key.size());
    return reverse ? seek_le_impl(m_last_key.data(), len, inclusive) : seek_ge_impl(m_last_key.data(), len, inclusive);
  }

  bool seek_ge_impl(const unsigned char *target, uint32_t target_len, bool inclusive) {
    ART::ArtNodePtr current = tree_root();
    if (!current) return false;
    uint32_t depth{0};

    while (current && !current.leaf(m_tree->pool)) {
      const PrefixDecision prefix_decision =
          compare_target_with_node_prefix(current.get(m_tree->pool), target, target_len, depth);
      if (prefix_decision == PrefixDecision::TARGET_SMALLER) {
        return descend_leftmost(std::move(current), true);
      }

      if (prefix_decision == PrefixDecision::TARGET_GREATER) {
        return move_to_successor_subtree(true);
      }

      if (prefix_decision == PrefixDecision::TARGET_EXHAUSTED) {
        return inclusive ? descend_leftmost(std::move(current), true) : move_to_successor_subtree(true);
      }

      depth += ART::to_inner(current.get(m_tree->pool))->partial_len;
      if (depth >= target_len) {
        return inclusive ? descend_leftmost(std::move(current), true) : move_to_successor_subtree(true);
      }

      const unsigned char target_byte = target[depth];
      ChildResult cr = find_child_ge(current.get(m_tree->pool), target_byte);
      if (!cr) return move_to_successor_subtree(true);

      ART::ArtNodePtr child = cr.ref();
      m_path.push_back({std::move(current), cr.label});
      if (cr.label > static_cast<int>(target_byte)) return descend_leftmost(std::move(child), true);

      current = std::move(child);
      ++depth;
    }

    if (!current || !current.leaf(m_tree->pool)) return false;

    auto leaf = read_leaf(current);
    const int cmp = boundary_compare(leaf->key(), leaf->key_length(), target, target_len);
    if (cmp > 0 || (cmp == 0 && inclusive)) return set_leaf(leaf, false, true);

    return move_to_successor_subtree(true);
  }

  bool seek_le_impl(const unsigned char *target, uint32_t target_len, bool inclusive) {
    ART::ArtNodePtr current = tree_root();
    if (!current) return false;
    uint32_t depth{0};

    while (current && !current.leaf(m_tree->pool)) {
      const PrefixDecision prefix_decision =
          compare_target_with_node_prefix(current.get(m_tree->pool), target, target_len, depth);
      if (prefix_decision == PrefixDecision::TARGET_SMALLER) {
        return move_to_predecessor_subtree(true);
      }

      if (prefix_decision == PrefixDecision::TARGET_GREATER) {
        return descend_rightmost(std::move(current), true);
      }

      if (prefix_decision == PrefixDecision::TARGET_EXHAUSTED) {
        return inclusive ? descend_rightmost(std::move(current), true) : move_to_predecessor_subtree(true);
      }

      depth += ART::to_inner(current.get(m_tree->pool))->partial_len;
      if (depth >= target_len) {
        return inclusive ? descend_rightmost(std::move(current), true) : move_to_predecessor_subtree(true);
      }

      const unsigned char target_byte = target[depth];
      ChildResult cr = find_child_le(current.get(m_tree->pool), target_byte);
      if (!cr) return move_to_predecessor_subtree(true);

      ART::ArtNodePtr child = cr.ref();
      m_path.push_back({std::move(current), cr.label});
      if (cr.label < static_cast<int>(target_byte)) return descend_rightmost(std::move(child), true);

      current = std::move(child);
      ++depth;
    }

    if (!current || !current.leaf(m_tree->pool)) return false;

    auto leaf = read_leaf(current);
    const int cmp = boundary_compare(leaf->key(), leaf->key_length(), target, target_len);

    if (cmp < 0 || (cmp == 0 && inclusive)) return set_leaf(leaf, true, true);
    return move_to_predecessor_subtree(true);
  }

 public:
  /** Emit current on the first call after positioning, then advance forward. */
  bool next(const key_t **key_out, uint32_t *key_len_out, value_t *value_out) {
    if (!key_out || !key_len_out || !value_out || !m_leaf) return false;
    if (!resync_if_changed(/*forward=*/true)) return false;

    for (;;) {
      if (m_pending_current) {
        m_pending_current = false;
      } else if (!advance_forward()) {
        return false;
      }

      if (!m_leaf) return false;
      if (m_leaf->key_length() == 0) continue;

      const RangeCheckResult rc = leaf_range_status();
      if (rc == RangeCheckResult::ABOVE_END) return false;
      if (rc == RangeCheckResult::BELOW_START) continue;
      if (emit_current(key_out, key_len_out, value_out)) return true;
    }
  }

  /** Emit current on the first call after positioning, then advance backward. */
  bool prev(const key_t **key_out, uint32_t *key_len_out, value_t *value_out) {
    if (!key_out || !key_len_out || !value_out || !m_leaf) return false;
    if (!resync_if_changed(/*forward=*/false)) return false;

    for (;;) {
      if (m_pending_current) {
        m_pending_current = false;
      } else if (!advance_backward()) {
        return false;
      }

      if (!m_leaf) return false;
      if (m_leaf->key_length() == 0) continue;

      const RangeCheckResult rc = leaf_range_status();
      if (rc == RangeCheckResult::BELOW_START) return false;
      if (rc == RangeCheckResult::ABOVE_END) continue;
      if (emit_current(key_out, key_len_out, value_out)) return true;
    }
  }

  // The caller holds the shared tree lock for this window. Once the
  // first row is in range, take its remaining duplicates in one copy.
  // Save the final row as the resume position before releasing the lock.
  size_t read_rowids(value_t *out, size_t capacity, bool reverse) {
    const key_t *key{nullptr};
    uint32_t length{0};
    size_t n{0};
    while (n < capacity && (reverse ? prev(&key, &length, out + n) : next(&key, &length, out + n))) {
      ++n;
      if (n == capacity || m_leaf->value_count() == 1 || m_leaf->value_length() != sizeof(value_t)) continue;
      const size_t index = static_cast<size_t>(m_value_idx);
      const size_t available = reverse ? index : m_leaf->value_count() - index - 1;
      const size_t take = std::min(available, capacity - n);
      if (!take) continue;
      const size_t first = reverse ? index - take : index + 1;
      std::memcpy(out + n, m_leaf->value_at(static_cast<uint32_t>(first)), take * sizeof(value_t));
      if (reverse) std::reverse(out + n, out + n + take);
      n += take;
      m_value_idx = static_cast<int64_t>(reverse ? first : index + take);
      remember_position(out + n - 1);
    }
    return n;
  }

 private:
  enum class PrefixDecision { MATCHED = 0, TARGET_SMALLER, TARGET_GREATER, TARGET_EXHAUSTED };

  void set_range(const key_t *startkey, int startkey_len, bool start_inclusive, const key_t *endkey, int endkey_len,
                 bool end_inclusive) {
    if (startkey && startkey_len > 0) {
      m_start_key.assign(reinterpret_cast<const unsigned char *>(startkey),
                         reinterpret_cast<const unsigned char *>(startkey) + startkey_len);
      m_start_incl = start_inclusive;
    } else {
      m_start_key.clear();
      m_start_incl = false;
    }

    if (endkey && endkey_len > 0) {
      m_end_key.assign(reinterpret_cast<const unsigned char *>(endkey),
                       reinterpret_cast<const unsigned char *>(endkey) + endkey_len);
      m_end_incl = end_inclusive;
    } else {
      m_end_key.clear();
      m_end_incl = false;
    }
  }

  void clear_position() {
    m_seen_version = m_tree ? m_tree->version.load(std::memory_order_acquire) : 0;
    m_path.clear();
    m_leaf = nullptr;
    m_value_idx = -1;
    m_pending_current = false;
    m_range_leaf = nullptr;
  }

  const ART::ArtNodePtr &tree_root_ref() const {
    static const ART::ArtNodePtr kNull;
    return m_tree ? m_tree->root : kNull;  // m_tree cached at construction: see ctor
  }

  /**
   * If a writer ran since the last step, rebuild the position from the last
   * emitted (key, value) rather than from the retained path.  Returns false
   * when that leaves the cursor at EOF.  Caller holds tree_mutex shared.
   */
  bool resync_if_changed(bool forward) {
    if (!m_tree) return m_leaf != nullptr;

    const uint64_t v = m_tree->version.load(std::memory_order_acquire);
    if (v == m_seen_version) return true;

    if (!m_has_last) return reposition(m_reverse, m_seek_inclusive);
    if (!reposition(!forward, true)) return false;
    const auto &key = m_last_key;

    // Landed on a neighbouring key (ours was deleted): the seek left it pending,
    // so it is emitted next.  Landed on our own key: continue after our value.
    const bool same = m_leaf->key_length() == key.size() && std::memcmp(m_leaf->key(), key.data(), key.size()) == 0;
    if (!same) return true;

    const int64_t cnt = static_cast<int64_t>(m_leaf->value_count());
    int64_t pos{-1};
    if (m_leaf->value_length() == sizeof(value_t)) {
      for (int64_t i = 0; i < cnt; ++i) {
        if (std::memcmp(m_leaf->value_at(static_cast<uint32_t>(i)), &m_last_val, sizeof(value_t)) == 0) {
          pos = i;
          break;
        }
      }
    }

    if (pos >= 0) {
      m_value_idx = pos;
      m_pending_current = false;
    } else {
      // Deletion compacts duplicate values and insertion appends. Match
      // the surviving prefix in order, since several earlier values may
      // have disappeared along with our anchor between lock acquisitions.
      int64_t boundary = 0;
      if (m_leaf->value_length() == sizeof(value_t)) {
        for (const auto &prior : m_before) {
          if (boundary == cnt) break;
          if (!std::memcmp(m_leaf->value_at(static_cast<uint32_t>(boundary)), &prior, sizeof(value_t))) ++boundary;
        }
      }
      m_value_idx = forward ? boundary : boundary - 1;
      m_pending_current = m_value_idx >= 0 && m_value_idx < cnt;
      if (!m_pending_current) m_value_idx = forward ? cnt - 1 : 0;
    }
    return true;
  }

  ART::ArtNodePtr tree_root() const { return tree_root_ref(); }

  // Compare a full ART key against a possibly-shorter range boundary. If the
  // boundary is a prefix of the ART key, treat them as equal so inclusive/
  // exclusive controls the entire multipart-prefix equivalence class.
  static int boundary_compare(const unsigned char *key, uint32_t key_len, const unsigned char *boundary,
                              uint32_t boundary_len) {
    const uint32_t common = std::min(key_len, boundary_len);
    const int cmp = common == 0 ? 0 : std::memcmp(key, boundary, common);
    if (cmp != 0) return cmp;
    if (key_len < boundary_len) return -1;
    return 0;
  }

  // A leaf's key does not change while values from it are emitted, so the
  // boundary comparisons are cached until the cursor moves to another leaf.
  RangeCheckResult leaf_range_status() {
    if (m_range_leaf != m_leaf) {
      m_range_leaf = m_leaf;
      m_range_status = key_in_range(m_leaf->key(), m_leaf->key_length());
    }
    return m_range_status;
  }

  RangeCheckResult key_in_range(const unsigned char *key, uint32_t key_len) const {
    if (!key || key_len == 0) return RangeCheckResult::BELOW_START;

    if (!m_start_key.empty()) {
      const int cmp = boundary_compare(key, key_len, m_start_key.data(), static_cast<uint32_t>(m_start_key.size()));
      if (cmp < 0 || (cmp == 0 && !m_start_incl)) return RangeCheckResult::BELOW_START;
    }

    if (!m_end_key.empty()) {
      const int cmp = boundary_compare(key, key_len, m_end_key.data(), static_cast<uint32_t>(m_end_key.size()));
      if (cmp > 0 || (cmp == 0 && !m_end_incl)) return RangeCheckResult::ABOVE_END;
    }

    return RangeCheckResult::IN_RANGE;
  }

  // Only long prefixes need a representative. Their keys cannot be inline.
  const ART::Art_leaf *representative_leaf(const ART::Art_node *node) const {
    const ART::Art_node *current = node;
    while (current && !ART::is_leaf(current)) {
      ChildResult first_child = find_child_ge(current, 0);
      if (!first_child) return nullptr;
      current = first_child.ref().get(m_tree->pool);
    }
    return ART::to_leaf(current);
  }

  PrefixDecision compare_target_with_node_prefix(const ART::Art_node *node, const unsigned char *target,
                                                 uint32_t target_len, uint32_t depth) const {
    const ART::Art_inner_node *inner = ART::to_inner(node);
    if (!inner || inner->partial_len == 0) return PrefixDecision::MATCHED;

    const ART::Art_leaf *representative{nullptr};
    if (inner->partial_len > ART::MAX_PREFIX_LEN) representative = representative_leaf(node);

    for (uint32_t i = 0; i < inner->partial_len; ++i) {
      if (depth + i >= target_len) return PrefixDecision::TARGET_EXHAUSTED;

      const unsigned char prefix_byte =
          (i < ART::MAX_PREFIX_LEN)
              ? inner->partial[i]
              : (representative && depth + i < representative->key_length() ? representative->key()[depth + i] : 0);

      if (target[depth + i] < prefix_byte) return PrefixDecision::TARGET_SMALLER;
      if (target[depth + i] > prefix_byte) return PrefixDecision::TARGET_GREATER;
    }
    return PrefixDecision::MATCHED;
  }

  ChildResult find_child_ge(const ART::Art_node *node, int target_label) const {
    if (!node || ART::is_leaf(node) || target_label > 255) return {};
    const int begin = std::max(0, target_label);

    switch (node->type()) {
      case ART::NODE4: {
        auto *n = static_cast<const ART::Art_node4 *>(node);
        for (int i = 0; i < n->num_children; ++i) {
          if (n->keys[i] >= begin) return {&n->children[i], static_cast<int>(n->keys[i])};
        }
        break;
      }
      case ART::NODE16: {
        auto *n = static_cast<const ART::Art_node16 *>(node);
        for (int i = 0; i < n->num_children; ++i) {
          if (n->keys[i] >= begin) return {&n->children[i], static_cast<int>(n->keys[i])};
        }
        break;
      }
      case ART::NODE48: {
        auto *n = static_cast<const ART::Art_node48 *>(node);
        for (int label = begin; label < 256; ++label) {
          const uint8_t idx = n->keys[label];
          if (idx) return {&n->children[idx - 1], label};
        }
        break;
      }
      case ART::NODE256: {
        auto *n = static_cast<const ART::Art_node256 *>(node);
        for (int label = begin; label < 256; ++label) {
          if (n->children[label]) return {&n->children[label], label};
        }
        break;
      }
      default:
        break;
    }
    return {};
  }

  ChildResult find_child_le(const ART::Art_node *node, int target_label) const {
    if (!node || ART::is_leaf(node) || target_label < 0) return {};
    const int begin = std::min(255, target_label);

    switch (node->type()) {
      case ART::NODE4: {
        auto *n = static_cast<const ART::Art_node4 *>(node);
        for (int i = static_cast<int>(n->num_children) - 1; i >= 0; --i) {
          if (n->keys[i] <= begin) return {&n->children[i], static_cast<int>(n->keys[i])};
        }
        break;
      }
      case ART::NODE16: {
        auto *n = static_cast<const ART::Art_node16 *>(node);
        for (int i = static_cast<int>(n->num_children) - 1; i >= 0; --i) {
          if (n->keys[i] <= begin) return {&n->children[i], static_cast<int>(n->keys[i])};
        }
        break;
      }
      case ART::NODE48: {
        auto *n = static_cast<const ART::Art_node48 *>(node);
        for (int label = begin; label >= 0; --label) {
          const uint8_t idx = n->keys[label];
          if (idx) return {&n->children[idx - 1], label};
        }
        break;
      }
      case ART::NODE256: {
        auto *n = static_cast<const ART::Art_node256 *>(node);
        for (int label = begin; label >= 0; --label) {
          if (n->children[label]) return {&n->children[label], label};
        }
        break;
      }
      default:
        break;
    }
    return {};
  }

  ART::Art_leaf *read_leaf(ART::ArtNodePtr slot) {
    ART::KeyPath path;
    if (slot.terminal()) {
      for (const auto &entry : m_path) path.append(ART::to_inner(entry.node.get(m_tree->pool)), entry.edge_label);
      assert(path.length == static_cast<unsigned>(slot.path_length()));
    }
    return slot.read(m_tree->pool, m_inline_leaf, path.bytes);
  }

  bool set_leaf(ART::Art_leaf *leaf, bool use_last_value, bool pending_current) {
    if (!leaf || leaf->value_count() == 0) return false;

    m_leaf = leaf;
    m_new_leaf = true;
    m_range_leaf = nullptr;
    m_value_idx = use_last_value ? static_cast<int64_t>(m_leaf->value_count()) - 1 : 0;
    m_pending_current = pending_current;
    return true;
  }

  bool descend_leftmost(ART::ArtNodePtr node, bool pending_current) {
    if (!node) return false;
    while (!node.leaf(m_tree->pool)) {
      ChildResult child = find_child_ge(node.get(m_tree->pool), 0);
      if (!child) return false;

      ART::ArtNodePtr next = child.ref();
      m_path.push_back({std::move(node), child.label});
      node = std::move(next);
    }
    return set_leaf(read_leaf(node), false, pending_current);
  }

  bool descend_rightmost(ART::ArtNodePtr node, bool pending_current) {
    if (!node) return false;

    while (!node.leaf(m_tree->pool)) {
      ChildResult child = find_child_le(node.get(m_tree->pool), 255);
      if (!child) return false;

      ART::ArtNodePtr next = child.ref();
      m_path.push_back({std::move(node), child.label});
      node = std::move(next);
    }
    return set_leaf(read_leaf(node), true, pending_current);
  }

  // `m_path` already describes the ancestors of the subtree/leaf being
  // skipped. Walk up to the first parent having a greater sibling.
  bool move_to_successor_subtree(bool pending_current) {
    // Inspect ancestors without destroying the current position.  If no
    // successor exists, EOF is non-destructive and a subsequent prev() can
    // reverse direction from the current key.
    for (size_t i = m_path.size(); i > 0; --i) {
      PathEntry &parent = m_path[i - 1];
      ChildResult sibling = find_child_ge(parent.node.get(m_tree->pool), parent.edge_label + 1);
      if (!sibling) continue;

      ART::ArtNodePtr subtree = sibling.ref();
      m_path.resize(i);
      m_path.back().edge_label = sibling.label;
      m_leaf = nullptr;
      m_value_idx = -1;
      m_pending_current = false;
      return descend_leftmost(std::move(subtree), pending_current);
    }
    return false;
  }

  // Symmetric predecessor walk: first smaller sibling, then rightmost descent.
  bool move_to_predecessor_subtree(bool pending_current) {
    for (size_t i = m_path.size(); i > 0; --i) {
      PathEntry &parent = m_path[i - 1];
      ChildResult sibling = find_child_le(parent.node.get(m_tree->pool), parent.edge_label - 1);
      if (!sibling) continue;

      ART::ArtNodePtr subtree = sibling.ref();
      m_path.resize(i);
      m_path.back().edge_label = sibling.label;
      m_leaf = nullptr;
      m_value_idx = -1;
      m_pending_current = false;
      return descend_rightmost(std::move(subtree), pending_current);
    }
    return false;
  }

  bool advance_forward() {
    if (!m_leaf) return false;

    if (m_value_idx >= 0 && static_cast<uint32_t>(m_value_idx + 1) < m_leaf->value_count()) {
      ++m_value_idx;
      return true;
    }
    return move_to_successor_subtree(false);
  }

  bool advance_backward() {
    if (!m_leaf) return false;

    if (m_leaf->value_count() && m_value_idx > 0) {
      m_value_idx = std::min<int64_t>(m_value_idx - 1, static_cast<int64_t>(m_leaf->value_count()) - 1);
      return true;
    }
    return move_to_predecessor_subtree(false);
  }

  bool emit_current(const key_t **key_out, uint32_t *key_len_out, value_t *value_out) {
    if (!m_leaf || m_value_idx < 0) return false;

    if (static_cast<uint32_t>(m_value_idx) >= m_leaf->value_count()) return false;
    if (m_leaf->value_length() < sizeof(value_t)) return false;

    *key_out = reinterpret_cast<const key_t *>(m_leaf->key());
    *key_len_out = m_leaf->key_length();
    std::memcpy(value_out, m_leaf->value_at(static_cast<uint32_t>(m_value_idx)), sizeof(value_t));

    remember_position(value_out);
    return true;
  }

  void remember_position(const value_t *value_out) {
    if (m_new_leaf) {
      m_last_key.assign(m_leaf->key(), m_leaf->key() + m_leaf->key_length());
      m_before.clear();
      m_new_leaf = false;
    }

    if (m_leaf->value_length() == sizeof(value_t)) {
      const size_t prefix = static_cast<size_t>(m_value_idx);
      const size_t saved = m_before.size();
      m_before.resize(prefix);
      if (prefix > saved)
        std::memcpy(m_before.data() + saved, m_leaf->value_at(static_cast<uint32_t>(saved)),
                    (prefix - saved) * sizeof(value_t));
    }

    std::memcpy(&m_last_val, value_out, sizeof(value_t));
    m_has_last = true;
  }

  ART *m_art{nullptr};
  ART::Art_tree *m_tree{nullptr};
  std::vector<PathEntry> m_path;
  std::optional<ART::Art_leaf> m_inline_leaf;
  ART::Art_leaf *m_leaf{nullptr};
  int64_t m_value_idx{-1};
  bool m_pending_current{false};

  // Resynchronisation state (see resync_if_changed).
  uint64_t m_seen_version{0};
  const ART::Art_leaf *m_range_leaf{nullptr};
  RangeCheckResult m_range_status{RangeCheckResult::IN_RANGE};
  bool m_reverse{false};
  bool m_has_last{false};
  std::vector<unsigned char> m_last_key;
  value_t m_last_val{};
  bool m_new_leaf{true};
  bool m_seek_inclusive{false};
  std::vector<value_t> m_before;

  std::vector<unsigned char> m_start_key;
  bool m_start_incl{false};
  std::vector<unsigned char> m_end_key;
  bool m_end_incl{false};
};

}  // namespace Index
}  // namespace Imcs
}  // namespace ShannonBase
#endif  // __SHANNONBASE_ART_ITERATOR_H__
