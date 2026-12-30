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
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include "scope_guard.h"

#ifdef __i386__
#include <emmintrin.h>
#else
#ifdef __amd64__
#include <emmintrin.h>
#endif
#endif

#include "storage/innobase/include/univ.i"  // ut_a
#include "storage/rapid_engine/imcs/index/art/art.h"

namespace ShannonBase {
namespace Imcs {
namespace Index {
/*
 * Concurrency model: tree_mutex is acquired exclusively by every mutator for
 * the whole call and shared by copy readers. Raw pointer APIs may expand
 * an inline leaf and take the writer lock. Every logical mutation bumps
 * Art_tree::version so cursors that dropped the lock between steps can tell
 * their retained path may be stale and re-seek by key.
 */

// RapidKeyCodec::AppendPart frames a non-null 32-bit key as
// [marker][marker, byte] x 4 [terminator]. Preserve the actual payload
// bytes, including DESC inversion. Irregular encodings always use a leaf.
ART::ArtNodePtr ART::ArtNodePtr::Pack(const uchar *key, int len, const void *value, uint32_t width) {
  if (sizeof(uintptr_t) != 8 || width != sizeof(row_id_t)) return nullptr;
  row_id_t id;
  std::memcpy(&id, value, sizeof(id));
  if (id >= (1ULL << 30)) return nullptr;

  uint32_t payload;
  unsigned tag;
  if (len == 4) {
    tag = 1;
    std::memcpy(&payload, key, 4);
  } else if (len == 10 && (key[0] == 1 || key[0] == 254) && key[9] == (key[0] ^ 1)) {
    tag = key[0] == 1 ? 2 : 3;
    uchar bytes[4]{};
    for (int i = 0; i < 4; ++i) {
      if (key[1 + i * 2] != key[0]) return nullptr;
      bytes[i] = key[2 + i * 2];
    }
    std::memcpy(&payload, bytes, 4);
  } else {
    return nullptr;
  }
  ArtNodePtr result;
  result.m_bits = (uint64_t(payload) << 32) | (id << 2) | tag;
  return result;
}

// Reserve at most 64 KiB per slab, growing from a small first allocation
// so a tiny index does not pay for a full block in every size class.
ART::ArtNodePtr ART::NodePool::allocate(NodeType kind, size_t size) {
  auto &bin = bins[kind];
  if (bin.free) {
    auto ref = bin.free;
    bin.free = *reinterpret_cast<ArtNodePtr *>(ref.get(*this));
    return ref;
  }

  const size_t stride = (size + 7) & ~size_t{7};
  if (bin.next == bin.end) {
    if (blocks.size() >= (UINTPTR_MAX >> 16)) throw std::bad_alloc();

    const size_t count = std::min<size_t>(65536 / stride, std::max<size_t>(4, 2 * bin.end / stride));
    const auto bytes = static_cast<unsigned>(count * stride);
    blocks.push_back({std::make_unique_for_overwrite<std::byte[]>(bytes), kind});
    bin.block = blocks.size();
    bin.next = 0;
    bin.end = bytes;
  }

  ArtNodePtr ref;
  ref.m_bits = (uintptr_t{bin.block} << 16) | bin.next;
  bin.next += stride;
  return ref;
}

void ART::NodePool::recycle(ArtNodePtr ref) {
  auto &bin = bins[blocks[(ref.m_bits >> 16) - 1].kind];
  std::construct_at(reinterpret_cast<ArtNodePtr *>(ref.get(*this)), bin.free);
  bin.free = ref;
}

ART::ArtNodePtr ART::ArtNodePtr::Bigint(const uchar *key, int len, const void *value, uint32_t width) {
  if (sizeof(uintptr_t) != 8 || width != sizeof(row_id_t) || (len != 8 && len != 18)) return nullptr;

  row_id_t id;
  std::memcpy(&id, value, sizeof(id));
  if (id >= (1ULL << 56)) return nullptr;

  ArtNodePtr result;
  result.m_bits = (id << 8) | 4;
  if (len == 18) {
    if ((key[0] != 1 && key[0] != 254) || key[17] != (key[0] ^ 1)) return nullptr;

    for (int i = 1; i < 17; i += 2)
      if (key[i] != key[0]) return nullptr;
    result.m_bits |= key[0] == 1 ? 8 : 24;
  }
  return result;
}

ART::Art_leaf *ART::ArtNodePtr::read(const NodePool &pool, std::optional<Art_leaf> &scratch, const uchar *path) const {
  if (!inlined()) {
    auto *node = get(pool);
    if (node->type() == LEAF) return to_leaf(node);

    assert(node->type() == PREFIX);
    auto *prefix = static_cast<Art_prefix *>(node);
    auto id = prefix->terminal;
    if (id.path_length() == 8) return id.read(pool, scratch, prefix->bytes);

    uchar key[17]{};
    key[0] = id.terminator() ^ 1;
    for (int i = 0; i < 8; ++i) {
      key[1 + i * 2] = key[0];
      key[2 + i * 2] = prefix->bytes[i];
    }
    return id.read(pool, scratch, key);
  }

  const row_id_t id = inline_row_id();
  if (terminal()) {
    assert(path);
    if (path_length() == 8) return &scratch.emplace(path, 8, &id, sizeof(id));

    uchar key[18]{};
    std::memcpy(key, path, 17);
    key[17] = terminator();
    return &scratch.emplace(key, 18, &id, sizeof(id));
  }

  const auto tag = m_bits & 3;
  const uint32_t payload = uint64_t(m_bits) >> 32;
  const auto *bytes = reinterpret_cast<const uchar *>(&payload);
  if (tag == 1) return &scratch.emplace(bytes, 4, &id, sizeof(id));

  const uchar marker = tag == 2 ? 1 : 254;
  const uchar key[]{marker, marker,   bytes[0], marker,   bytes[1],
                    marker, bytes[2], marker,   bytes[3], static_cast<uchar>(marker ^ 1)};
  return &scratch.emplace(key, sizeof(key), &id, sizeof(id));
}

ART::ArtNodePtr ART::Make_leaf(const uchar *key, int len, const void *value, uint32_t width, int depth) {
  if (auto packed = ArtNodePtr::Pack(key, len, value, width)) return packed;

  if (auto id = ArtNodePtr::Bigint(key, len, value, width)) {
    if (depth == id.path_length()) return id;
    if (depth < id.path_length()) return make_art_node<Art_prefix>(PREFIX, key, id).first;
  }
  return make_art_node<Art_leaf>(LEAF, key, len, value, width).first;
}

// The legacy raw-pointer API and duplicate promotion need a stable leaf.
ART::Art_node *ART::Materialize(ArtNodePtr &slot, const uchar *path) const {
  auto &pool = m_tree->pool;
  if (slot.inlined() || (slot && slot.get(pool)->type() == PREFIX)) {
    std::optional<Art_leaf> scratch;
    auto *leaf = slot.read(pool, scratch, path);
    auto [ref, result] =
        make_art_node<Art_leaf>(LEAF, leaf->key(), leaf->key_length(), leaf->value_at(0), leaf->value_length());
    if (!slot.inlined()) {
      std::destroy_at(static_cast<Art_prefix *>(slot.get(pool)));
      pool.recycle(slot);
    }
    slot = ref;
    return result;
  }
  return slot.get(pool);
}

ART::Art_node *ART::root() const {
  std::shared_lock lk(m_node_mutex);
  if (!m_tree) return nullptr;

  std::unique_lock lock(m_tree->tree_mutex);
  return Materialize(m_tree->root, nullptr);
}

// Release only the node itself. During fan-out changes its children have
// already moved to the replacement. Tree teardown visits the entire subtree.
void ART::Release_node(ArtNodePtr node) {
  if (!node || node.inlined()) return;

  switch (node.get(m_tree->pool)->type()) {
    case PREFIX:
      std::destroy_at(static_cast<Art_prefix *>(node.get(m_tree->pool)));
      break;
    case LEAF:
      std::destroy_at(to_leaf(node.get(m_tree->pool)));
      break;
    case NODE4:
      std::destroy_at(static_cast<Art_node4 *>(node.get(m_tree->pool)));
      break;
    case NODE16:
      std::destroy_at(static_cast<Art_node16 *>(node.get(m_tree->pool)));
      break;
    case NODE48:
      std::destroy_at(static_cast<Art_node48 *>(node.get(m_tree->pool)));
      break;
    case NODE256:
      std::destroy_at(static_cast<Art_node256 *>(node.get(m_tree->pool)));
      break;
    default:
      std::abort();
  }
  m_tree->pool.recycle(node);
}

void ART::Destroy_subtree(ArtNodePtr node) {
  if (!node || node.inlined()) return;

  auto descend = [&](const auto &children) {
    for (auto child : children) Destroy_subtree(child);
  };
  switch (node.get(m_tree->pool)->type()) {
    case NODE4:
      descend(static_cast<Art_node4 *>(node.get(m_tree->pool))->children);
      break;
    case NODE16:
      descend(static_cast<Art_node16 *>(node.get(m_tree->pool))->children);
      break;
    case NODE48:
      descend(static_cast<Art_node48 *>(node.get(m_tree->pool))->children);
      break;
    case NODE256:
      descend(static_cast<Art_node256 *>(node.get(m_tree->pool))->children);
      break;
    case PREFIX:
    case LEAF:
      break;
    default:
      std::abort();
  }
  Release_node(node);
}

ART::InsertResult ART::Insert_locked(const unsigned char *key, int key_len, void *value, uint32_t value_len,
                                     void **old_out) {
  if (old_out) *old_out = nullptr;
  if (!key || key_len <= 0 || !value || value_len == 0 || value_len > UINT16_MAX) return InsertResult::REJECTED;

  InsertResult res{InsertResult::REJECTED};
  void *old = Recursive_insert(m_tree->root, key, key_len, value, value_len, 0, &res, 0);
  if (old_out) *old_out = old;

  if (res == InsertResult::INSERTED) m_tree->size.fetch_add(1, std::memory_order_acq_rel);
  if (res == InsertResult::INSERTED || res == InsertResult::REPLACED)
    m_tree->version.fetch_add(1, std::memory_order_release);
  return res;
}

ART::InsertResult ART::ART_try_insert(const unsigned char *key, int key_len, const void *value, uint32_t value_len) {
  if (!m_inited.load(std::memory_order_acquire)) return InsertResult::REJECTED;

  std::unique_lock tree_lock(m_tree->tree_mutex);
  return Insert_locked(key, key_len, const_cast<void *>(value), value_len, nullptr);
}

void *ART::ART_insert(const unsigned char *key, int key_len, void *value, uint value_len) {
  if (!m_inited.load(std::memory_order_acquire)) return nullptr;

  std::unique_lock tree_lock(m_tree->tree_mutex);
  void *old{nullptr};
  Insert_locked(key, key_len, value, value_len, &old);
  return old;
}

/*
 * ART_delete: removes the leaf with every value under it.  The size counter
 * drops by the number of values the leaf held, matching how insert counts.
 */
void *ART::ART_delete(const unsigned char *key, int key_len) {
  if (!key || key_len <= 0 || !m_inited.load(std::memory_order_acquire)) return nullptr;

  std::unique_lock<std::shared_mutex> tree_lock(m_tree->tree_mutex);

  void *result{nullptr};
  uint32_t removed{0};
  ArtNodePtr leaf = Recursive_delete(m_tree->root, key, key_len, 0, result, &removed);
  if (!leaf) return nullptr;

  if (leaf == m_tree->root) m_tree->root = nullptr;
  Release_node(leaf);

  m_tree->size.fetch_sub(removed, std::memory_order_acq_rel);
  m_tree->version.fetch_add(1, std::memory_order_release);
  return result;  // Non-null success marker.
}

bool ART::Delete_value_locked(const unsigned char *key, int key_len, const void *value, uint32_t value_len) {
  if (!key || key_len <= 0 || !value || value_len == 0) return false;

  int depth;
  auto *slot = Find_slot(key, key_len, &depth);
  if (!slot) return false;

  std::optional<Art_leaf> scratch;
  auto *leaf = slot->read(m_tree->pool, scratch, key);
  if (Leaf_compare(leaf, key, key_len, 0)) return false;
  if (leaf->value_count() == 1) {
    if (!leaf->has_value(value, value_len)) return false;
    void *dummy{nullptr};
    uint32_t removed{0};
    auto unhooked = Recursive_delete(m_tree->root, key, key_len, 0, dummy, &removed);
    if (unhooked == m_tree->root) m_tree->root = nullptr;
    Release_node(unhooked);
  } else {
    if (!leaf->remove_value(value, value_len)) return false;
    if (leaf->value_count() == 1) {
      auto packed = ArtNodePtr::Pack(leaf->key(), leaf->key_length(), leaf->value_at(0), leaf->value_length());
      if (!packed) {
        auto id = ArtNodePtr::Bigint(leaf->key(), leaf->key_length(), leaf->value_at(0), leaf->value_length());
        if (id && depth == id.path_length()) packed = id;
      }
      if (packed) {
        Release_node(*slot);
        *slot = packed;
      }
    }
  }
  m_tree->size.fetch_sub(1, std::memory_order_acq_rel);
  m_tree->version.fetch_add(1, std::memory_order_release);
  return true;
}

void *ART::ART_delete_value(const unsigned char *key, int key_len, const void *value, uint32_t value_len) {
  if (!key || key_len <= 0 || !value || value_len == 0 || !m_inited.load(std::memory_order_acquire)) return nullptr;

  std::unique_lock<std::shared_mutex> tree_lock(m_tree->tree_mutex);
  if (!Delete_value_locked(key, key_len, value, value_len)) return nullptr;

  return const_cast<void *>(value);  // non-null marker: caller only needs found/not-found
}

ART::InsertResult ART::ART_move_value(const unsigned char *old_key, int old_len, const unsigned char *new_key,
                                      int new_len, const void *value, uint32_t value_len) {
  if (!old_key || old_len <= 0 || !new_key || new_len <= 0 || !value || value_len == 0 ||
      !m_inited.load(std::memory_order_acquire))
    return InsertResult::REJECTED;

  std::unique_lock<std::shared_mutex> tree_lock(m_tree->tree_mutex);
  if (old_len == new_len && std::memcmp(old_key, new_key, old_len) == 0) return InsertResult::DUPLICATE;

  // Insert first: if the new entry is refused the old one must survive.
  const InsertResult r = Insert_locked(new_key, new_len, const_cast<void *>(value), value_len, nullptr);
  if (r == InsertResult::REJECTED) return r;

  Delete_value_locked(old_key, old_len, value, value_len);  // absent on replay: fine
  return r;
}

// The returned slot is borrowed under tree_mutex. Point probes verify the
// complete key, including bytes elided by prefix compression.
ART::ArtNodePtr *ART::Find_slot(const uchar *key, int len, int *depth_out) {
  auto *slot = &m_tree->root;
  int depth = 0;
  while (slot && *slot) {
    if (slot->leaf(m_tree->pool)) {
      if (depth_out) *depth_out = depth;

      if (slot->terminal()) {
        assert(depth == slot->path_length());
        if (depth == 8 ? len != 8 : (len != 18 || key[17] != slot->terminator())) return nullptr;
      }
      return slot;
    }
    auto *inner = to_inner(slot->get(m_tree->pool));
    if (inner->partial_len) {
      if (inner->partial_len >= static_cast<unsigned>(len - depth) ||
          std::memcmp(inner->partial, key + depth, std::min(MAX_PREFIX_LEN, inner->partial_len)) != 0)
        return nullptr;

      depth += inner->partial_len;
    }

    if (depth >= len) return nullptr;
    slot = Find_child_slot(inner, key[depth++]);
  }
  return nullptr;
}

const ART::Art_leaf *ART::Find_leaf(const uchar *key, int len, std::optional<Art_leaf> &scratch) {
  auto *slot = Find_slot(key, len);
  if (!slot) return nullptr;
  auto *leaf = slot->read(m_tree->pool, scratch, key);
  return Leaf_compare(leaf, key, len, 0) ? nullptr : leaf;
}

size_t ART::Search_rowids_locked(const uchar *key, int len, row_id_t *out, size_t capacity) {
  auto *slot = Find_slot(key, len);
  if (!slot) return 0;

  if (slot->inlined()) {
    // The descent can stop before the key ends. Validate all bytes,
    // including the frame, without reconstructing a temporary Art_leaf.
    const row_id_t id = slot->inline_row_id();
    if (!slot->terminal() && ArtNodePtr::Pack(key, len, &id, sizeof(id)) != *slot) return 0;

    *out = id;
    return 1;
  }
  const auto *node = slot->get(m_tree->pool);
  if (node->type() == PREFIX) {
    // Compare the sparse prefix directly. The terminal tag verifies the
    // raw/framed shape and direction, and the payload verifies all bytes.
    const auto *prefix = static_cast<const Art_prefix *>(node);
    const auto id = prefix->terminal.inline_row_id();
    if (ArtNodePtr::Bigint(key, len, &id, sizeof(id)) != prefix->terminal) return 0;

    if (len == 8) {
      if (std::memcmp(prefix->bytes, key, 8) != 0) return 0;
    } else {
      for (unsigned i = 0; i < 8; ++i)
        if (prefix->bytes[i] != key[2 + 2 * i]) return 0;
    }
    *out = id;
    return 1;
  }
  const auto *leaf = to_leaf(node);
  if (leaf->value_length() != sizeof(row_id_t) || !leaf->value_count() || Leaf_compare(leaf, key, len, 0)) return 0;

  const size_t count = std::min<size_t>(capacity, leaf->value_count());
  std::memcpy(out, leaf->value_at(0), count * sizeof(row_id_t));
  return count;
}

void ART::ART_search_batch(std::span<RowidProbe> probes) {
  if (probes.empty()) return;

  if (!m_inited.load(std::memory_order_acquire)) {
    for (auto &probe : probes) probe.count = 0;
    return;
  }

  std::shared_lock lock(m_tree->tree_mutex);
  const RowidProbe *previous = nullptr;
  for (auto &p : probes) {
    if (!p.key || p.length <= 0 || !p.out || !p.capacity) {
      p.count = 0;
      previous = nullptr;
      continue;
    }
    // Repeated join keys can share one descent under the same read lock.
    // A full previous buffer may be truncated, so re-probe for wider output.
    if (previous && previous->length == p.length &&
        (previous->count < previous->capacity || p.capacity <= previous->capacity) &&
        std::memcmp(previous->key, p.key, p.length) == 0) {
      p.count = std::min(p.capacity, previous->count);
      std::memmove(p.out, previous->out, p.count * sizeof(row_id_t));
    } else {
      p.count = Search_rowids_locked(p.key, p.length, p.out, p.capacity);
    }
    previous = &p;
  }
}

void *ART::ART_search(const unsigned char *key, int key_len) {
  if (!key || key_len <= 0 || !m_inited.load(std::memory_order_acquire)) return nullptr;

  std::unique_lock lock(m_tree->tree_mutex);
  auto *slot = Find_slot(key, key_len);
  if (!slot) return nullptr;

  std::optional<Art_leaf> scratch;
  auto *leaf = slot->read(m_tree->pool, scratch, key);
  if (Leaf_compare(leaf, key, key_len, 0) || !leaf->value_count()) return nullptr;

  leaf = to_leaf(Materialize(*slot, key));
  return leaf->mutable_value_at(leaf->value_count() - 1);
}

bool ART::ART_search_copy(const unsigned char *key, int key_len, void *out, uint32_t out_len) {
  if (!key || key_len <= 0 || !out || out_len == 0 || !m_inited.load(std::memory_order_acquire)) return false;

  std::shared_lock<std::shared_mutex> tree_lock(m_tree->tree_mutex);
  std::optional<Art_leaf> scratch;
  const auto *leaf = Find_leaf(key, key_len, scratch);
  if (!leaf || leaf->value_count() == 0 || leaf->value_length() != out_len) return false;

  std::memcpy(out, leaf->value_at(leaf->value_count() - 1), out_len);
  return true;
}

std::vector<std::vector<uint8_t>> ART::ART_search_all(const unsigned char *key, int key_len) {
  std::vector<std::vector<uint8_t>> results;
  if (!key || key_len <= 0 || !m_inited.load(std::memory_order_acquire)) return results;

  std::shared_lock<std::shared_mutex> tree_lock(m_tree->tree_mutex);
  std::optional<Art_leaf> scratch;
  const auto *leaf = Find_leaf(key, key_len, scratch);
  if (!leaf) return results;

  results.reserve(leaf->value_count());
  for (uint32_t vi = 0; vi < leaf->value_count(); ++vi) {
    const unsigned char *v = leaf->value_at(vi);
    results.emplace_back(v, v + leaf->value_length());
  }

  return results;
}

/*
 * ART_iter, acquire shared lock before iterating.  The callback runs under
 * that lock: it must not write to this tree (self-deadlock).
 */
int ART::ART_iter(ART_Func cb, void *data) {
  if (!m_inited.load(std::memory_order_acquire) || !m_tree) return 0;

  std::shared_lock<std::shared_mutex> tree_lock(m_tree->tree_mutex);
  KeyPath path;
  return Recursive_iter(m_tree->root, cb, data, path);
}

namespace {
bool copy_leaf_value(const ART::Art_leaf *leaf, void *out, uint32_t out_len, uint32_t idx) {
  if (!leaf || !out || out_len == 0) return false;

  if (leaf->value_length() != out_len) return false;

  const unsigned char *v = leaf->value_at(idx);
  if (!v) return false;

  std::memcpy(out, v, out_len);
  return true;
}
}  // namespace

bool ART::ART_minimum_copy(void *out, uint32_t out_len, uint32_t idx) {
  if (!m_inited.load(std::memory_order_acquire)) return false;

  std::shared_lock lk(m_tree->tree_mutex);
  KeyPath path;
  auto *slot = Boundary(&m_tree->root, false, &path);
  std::optional<Art_leaf> scratch;
  return slot && copy_leaf_value(slot->read(m_tree->pool, scratch, path.bytes), out, out_len, idx);
}

bool ART::ART_maximum_copy(void *out, uint32_t out_len, uint32_t idx) {
  if (!m_inited.load(std::memory_order_acquire)) return false;

  std::shared_lock lk(m_tree->tree_mutex);
  KeyPath path;
  auto *slot = Boundary(&m_tree->root, true, &path);
  std::optional<Art_leaf> scratch;
  return slot && copy_leaf_value(slot->read(m_tree->pool, scratch, path.bytes), out, out_len, idx);
}

ART::Art_leaf *ART::ART_minimum() {
  if (!m_inited.load(std::memory_order_acquire)) return nullptr;

  std::unique_lock lk(m_tree->tree_mutex);
  KeyPath path;
  auto *slot = Boundary(&m_tree->root, false, &path);
  return slot ? to_leaf(Materialize(*slot, path.bytes)) : nullptr;
}

ART::Art_leaf *ART::ART_maximum() {
  if (!m_inited.load(std::memory_order_acquire)) return nullptr;

  std::unique_lock lk(m_tree->tree_mutex);
  KeyPath path;
  auto *slot = Boundary(&m_tree->root, true, &path);
  return slot ? to_leaf(Materialize(*slot, path.bytes)) : nullptr;
}

/*
 * Recursive_insert
 *
 * Reports its outcome through *res on EVERY path (nothing falls through
 * leaving the caller to guess).  Everything that can throw (node and leaf
 * allocation) happens before the first mutation of an existing node, so a
 * bad_alloc cannot leave an inner node with a rewritten prefix and no parent.
 */
void *ART::Recursive_insert(ArtNodePtr &node, const unsigned char *key, int key_len, void *value, uint32_t value_len,
                            int depth, InsertResult *res, int replace) {
  *res = InsertResult::REJECTED;

  // 1. Empty slot: insert a new leaf
  if (!node) {
    node = Make_leaf(key, key_len, value, value_len, depth);
    *res = InsertResult::INSERTED;
    return nullptr;
  }

  // 2. Leaf node
  if (node.leaf(m_tree->pool)) {
    std::optional<Art_leaf> scratch;
    auto *leaf = node.read(m_tree->pool, scratch, key);

    if (!Leaf_compare(leaf, key, key_len, depth)) {
      // Same key -- append or replace value.
      if (replace && leaf->value_count()) {
        leaf = to_leaf(Materialize(node, key));
        if (!leaf->replace_first_value(value, value_len)) return nullptr;  // REJECTED

        *res = InsertResult::REPLACED;
        return leaf->mutable_value_at(0);
      }
      // A (key, value) the leaf already holds would make a scan return the same
      // physical row twice; a replayed index swap does exactly that.  Treat the
      // repeat as the no-op it is meant to be.
      if (leaf->has_value(value, value_len)) {
        *res = InsertResult::DUPLICATE;
        return nullptr;
      }
      if (value_len != leaf->value_length()) return nullptr;
      leaf = to_leaf(Materialize(node, key));
      // add_value refuses a width that differs from the values already stored.
      if (!leaf->add_value(value, value_len)) return nullptr;  // REJECTED

      *res = InsertResult::INSERTED;
      return nullptr;
    }

    // Different key -- split into a Node4.
    int longest_prefix = 0;
    const int limit = std::min<int>(leaf->key_length(), key_len);
    while (depth + longest_prefix < limit && leaf->key()[depth + longest_prefix] == key[depth + longest_prefix])
      ++longest_prefix;

    // Keys must be prefix-free: if one key ends where the other still has bytes
    // there is no byte to branch on, and key()[depth + lcp] would read one past
    // the end of the shorter key.
    if (depth + longest_prefix >= static_cast<int>(leaf->key_length()) || depth + longest_prefix >= key_len)
      return nullptr;  // REJECTED

    // A different terminator can split a framed key after byte 17.
    // Such a long prefix needs a full representative for Prefix_mismatch.
    const int branch_depth = depth + longest_prefix + 1;
    if (branch_depth > 17) leaf = to_leaf(Materialize(node, key));

    auto l2 = Make_leaf(key, key_len, value, value_len, depth + longest_prefix + 1);
    auto rollback = create_scope_guard([&] { Release_node(l2); });
    auto [new_node, node4] = make_art_node<Art_node4>(NODE4);
    rollback.release();
    node4->partial_len = longest_prefix;
    std::memcpy(node4->partial, key + depth, std::min(static_cast<int>(MAX_PREFIX_LEN), longest_prefix));

    auto previous = node;
    if (leaf->value_count() == 1) {
      auto id = ArtNodePtr::Bigint(leaf->key(), leaf->key_length(), leaf->value_at(0), leaf->value_length());
      if (id && branch_depth == id.path_length()) previous = id;
    }

    new_node = Add_child4(new_node, leaf->key()[depth + longest_prefix], previous);
    if (previous != node) Release_node(node);

    new_node = Add_child4(new_node, key[depth + longest_prefix], l2);
    node = new_node;
    *res = InsertResult::INSERTED;
    return nullptr;
  }

  // 3. Internal node
  Art_inner_node *inner = to_inner(node.get(m_tree->pool));
  if (inner->partial_len) {
    int prefix_diff = Prefix_mismatch(node, key, key_len, depth);

    if (static_cast<uint32_t>(prefix_diff) < inner->partial_len) {
      // Prefix mismatch -- split this node.  A key that ends inside the prefix
      // has no byte to branch on (and key[depth + prefix_diff] would be OOB).
      if (depth + prefix_diff >= key_len) return nullptr;  // REJECTED

      // Allocate first; only then touch `inner`.
      auto new_leaf = Make_leaf(key, key_len, value, value_len, depth + prefix_diff + 1);
      auto rollback = create_scope_guard([&] { Release_node(new_leaf); });
      auto [new_node, node4] = make_art_node<Art_node4>(NODE4);
      rollback.release();

      // partial_len records the true prefix length, which may exceed
      // MAX_PREFIX_LEN; only the first MAX_PREFIX_LEN bytes live in partial[].
      // Prefix_mismatch() resumes from a leaf key past that bound, so
      // prefix_diff can exceed the buffer -- clamp the copy.
      node4->partial_len = prefix_diff;
      std::memcpy(node4->partial, inner->partial, std::min(static_cast<uint32_t>(prefix_diff), MAX_PREFIX_LEN));

      if (inner->partial_len <= MAX_PREFIX_LEN) {
        new_node = Add_child4(new_node, inner->partial[prefix_diff], node);
        inner->partial_len -= (prefix_diff + 1);
        int copy_len = std::min(static_cast<int>(MAX_PREFIX_LEN), static_cast<int>(inner->partial_len));
        std::memmove(inner->partial, inner->partial + prefix_diff + 1, copy_len);
      } else {
        inner->partial_len -= (prefix_diff + 1);
        const Art_leaf *leaf = Minimum(node);
        new_node = Add_child4(new_node, leaf->key()[depth + prefix_diff], node);
        int copy_len = std::min(static_cast<int>(MAX_PREFIX_LEN), static_cast<int>(inner->partial_len));
        std::memcpy(inner->partial, leaf->key() + depth + prefix_diff + 1, copy_len);
      }

      new_node = Add_child4(new_node, key[depth + prefix_diff], new_leaf);
      node = new_node;
      *res = InsertResult::INSERTED;
      return nullptr;
    }

    depth += inner->partial_len;
  }

  if (depth >= key_len) return nullptr;  // REJECTED: key is a prefix of existing keys

  // Recurse through the parent's actual slot so the callee can replace it
  // (leaf -> Node4, say) -- safe because tree_mutex exclusive is held.
  ArtNodePtr *child_slot = Find_child_slot(node.get(m_tree->pool), key[depth]);
  if (!child_slot || !*child_slot) {
    auto new_leaf = Make_leaf(key, key_len, value, value_len, depth + 1);
    // Add_child may swap `node` for a wider fan-out, invalidating child_slot;
    // nothing reads it afterwards.
    auto rollback = create_scope_guard([&] { Release_node(new_leaf); });
    const auto original = node;
    Add_child(node, node, key[depth], new_leaf);
    rollback.release();

    if (node != original) Release_node(original);

    *res = InsertResult::INSERTED;
    return nullptr;
  }

  return Recursive_insert(*child_slot, key, key_len, value, value_len, depth + 1, res, replace);
}

ART::ArtNodePtr *ART::Find_child_slot(Art_node *n, unsigned char c) {
  if (!n || is_leaf(n)) return nullptr;

  switch (n->type()) {
    case NODE4: {
      auto *p = static_cast<Art_node4 *>(n);
      for (int i = 0; i < p->num_children; ++i) {
        if (p->keys[i] == c) return &p->children[i];
      }

      break;
    }
    case NODE16: {
      auto *p = static_cast<Art_node16 *>(n);
      for (int i = 0; i < p->num_children; ++i) {
        if (p->keys[i] == c) return &p->children[i];
      }

      break;
    }
    case NODE48: {
      auto *p = static_cast<Art_node48 *>(n);
      const int idx = p->keys[c];
      if (idx) return &p->children[idx - 1];

      break;
    }
    case NODE256: {
      auto *p = static_cast<Art_node256 *>(n);
      return &p->children[c];  // may hold nullptr; the caller checks
    }
    default:
      break;
  }

  return nullptr;
}

/*
 * Recursive_delete
 *
 * Return the unlinked slot to the caller for recycling. Set result to a
 * non-null success marker and removed to the number of deleted values.
 * Drop the edge only at the leaf's parent. Descend through the actual
 * child slot so a shrinking or collapsing node updates its parent.
 */
ART::ArtNodePtr ART::Recursive_delete(ArtNodePtr &node, const unsigned char *key, int key_len, int depth, void *&result,
                                      uint32_t *removed) {
  if (!node) return nullptr;

  // A leaf sitting at the root: nothing to unhook, the caller nulls the root.
  if (node.leaf(m_tree->pool)) {
    std::optional<Art_leaf> scratch;
    auto *leaf = node.read(m_tree->pool, scratch, key);
    if (Leaf_compare(leaf, key, key_len, depth)) return nullptr;
    // The values die with the leaf, so `result` is a found/not-found marker.
    result = this;
    *removed = leaf->value_count();
    return node;
  }

  // No per-node lock -- tree_mutex exclusive covers us.
  Art_inner_node *inner = to_inner(node.get(m_tree->pool));
  if (inner->partial_len) {
    int prefix_len = Check_prefix(inner, key, key_len, depth);
    if (prefix_len != std::min(static_cast<int>(MAX_PREFIX_LEN), static_cast<int>(inner->partial_len))) return nullptr;

    depth += inner->partial_len;
  }

  if (depth >= key_len) return nullptr;

  ArtNodePtr *child_slot = Find_child_slot(node.get(m_tree->pool), key[depth]);
  if (!child_slot || !*child_slot) return nullptr;

  if (child_slot->leaf(m_tree->pool)) {
    std::optional<Art_leaf> scratch;
    auto *leaf = child_slot->read(m_tree->pool, scratch, key);
    if (Leaf_compare(leaf, key, key_len, depth)) return nullptr;

    result = this;
    *removed = leaf->value_count();

    // The caller recycles this slot after unlinking it.
    ArtNodePtr unhooked = *child_slot;
    const auto original = node;
    Remove_child(node, key[depth], key);
    if (node != original) Release_node(original);
    return unhooked;
  }

  return Recursive_delete(*child_slot, key, key_len, depth + 1, result, removed);
}

int ART::Recursive_iter(ArtNodePtr slot, ART_Func &cb, void *data, KeyPath &path) {
  if (!slot) return 0;

  if (slot.leaf(m_tree->pool)) {
    std::optional<Art_leaf> scratch;
    auto *leaf = slot.read(m_tree->pool, scratch, path.bytes);
    for (uint32_t vi = 0; vi < leaf->value_count(); ++vi) {
      int r = cb(data, leaf->key(), leaf->key_length(), leaf->value_at(vi), leaf->value_length());
      if (r) return r;
    }

    return 0;
  }

  auto *node = slot.get(m_tree->pool);
  auto visit = [&](ArtNodePtr child, uchar edge) {
    const auto depth = path.length;
    path.append(to_inner(node), edge);
    const int rc = Recursive_iter(child, cb, data, path);
    path.length = depth;
    return rc;
  };
  int res{0};
  switch (node->type()) {
    case NODE4: {
      auto *n4 = static_cast<Art_node4 *>(node);
      for (int i = 0; i < n4->num_children; ++i) {
        res = visit(n4->children[i], n4->keys[i]);
        if (res) return res;
      }
      break;
    }
    case NODE16: {
      auto *n16 = static_cast<Art_node16 *>(node);
      for (int i = 0; i < n16->num_children; ++i) {
        res = visit(n16->children[i], n16->keys[i]);
        if (res) return res;
      }
      break;
    }
    case NODE48: {
      auto *n48 = static_cast<Art_node48 *>(node);
      for (int i = 0; i < 256; ++i) {
        int idx = n48->keys[i];
        if (!idx) continue;

        res = visit(n48->children[idx - 1], i);
        if (res) return res;
      }
      break;
    }
    case NODE256: {
      auto *n256 = static_cast<Art_node256 *>(node);
      for (int i = 0; i < 256; ++i) {
        if (!n256->children[i]) continue;

        res = visit(n256->children[i], i);
        if (res) return res;
      }
      break;
    }
    default:
      ut_a(false);
  }

  return 0;
}

ART::ArtNodePtr *ART::Boundary(ArtNodePtr *slot, bool maximum, KeyPath *path) {
  while (slot && *slot && !slot->leaf(m_tree->pool)) {
    auto *node = slot->get(m_tree->pool);
    const auto last = maximum ? to_inner(node)->num_children - 1 : 0;
    switch (node->type()) {
      case NODE4:
        if (path) path->append(to_inner(node), static_cast<Art_node4 *>(node)->keys[last]);
        slot = &static_cast<Art_node4 *>(node)->children[last];
        break;
      case NODE16:
        if (path) path->append(to_inner(node), static_cast<Art_node16 *>(node)->keys[last]);
        slot = &static_cast<Art_node16 *>(node)->children[last];
        break;
      case NODE48:
      case NODE256: {
        slot = nullptr;
        for (int i = 0; i < 256; ++i) {
          const int label = maximum ? 255 - i : i;
          if (node->type() == NODE48) {
            auto *n = static_cast<Art_node48 *>(node);
            if (n->keys[label]) slot = &n->children[n->keys[label] - 1];
          } else {
            slot = &static_cast<Art_node256 *>(node)->children[label];
          }
          if (slot && *slot) {
            if (path) path->append(to_inner(node), label);
            break;
          }
        }
        break;
      }
      default:
        std::abort();
    }
  }
  return slot && *slot ? slot : nullptr;
}

// Used only to recover a compressed prefix longer than MAX_PREFIX_LEN.
// BIGINT terminals end by depth 17, before a longer prefix can branch.
const ART::Art_leaf *ART::Minimum(ArtNodePtr root) {
  auto *slot = Boundary(&root, false);
  return slot ? to_leaf(slot->get(m_tree->pool)) : nullptr;
}

// Add_child*  — no per-node locks needed (caller holds tree exclusive)
ART::ArtNodePtr ART::Add_child256(ArtNodePtr old_node, unsigned char c, const ArtNodePtr &child) {
  ut_a(old_node.get(m_tree->pool)->type() == NODE256);
  auto *n = static_cast<Art_node256 *>(old_node.get(m_tree->pool));
  n->children[c] = child;
  n->num_children++;
  return old_node;
}

ART::ArtNodePtr ART::Add_child48(ArtNodePtr old_node, unsigned char c, const ArtNodePtr &child) {
  ut_a(old_node.get(m_tree->pool)->type() == NODE48);
  auto *n = static_cast<Art_node48 *>(old_node.get(m_tree->pool));

  if (n->num_children < 48) {
    int pos{0};
    while (pos < 48 && n->children[pos]) pos++;
    n->children[pos] = child;
    n->keys[c] = static_cast<unsigned char>(pos + 1);
    n->num_children++;
    return old_node;
  }

  // Upgrade to NODE256
  auto [ref, node256] = make_art_node<Art_node256>(NODE256);
  if (!node256) return old_node;

  Copy_header(node256, n);
  for (int i = 0; i < 256; ++i) {
    if (n->keys[i]) node256->children[i] = n->children[n->keys[i] - 1];
  }

  node256->num_children = n->num_children;
  return Add_child256(ref, c, child);
}

ART::ArtNodePtr ART::Add_child16(ArtNodePtr old_node, unsigned char c, const ArtNodePtr &child) {
  ut_a(old_node.get(m_tree->pool)->type() == NODE16);
  auto *n = static_cast<Art_node16 *>(old_node.get(m_tree->pool));

  if (n->num_children < 16) {
    int idx{0};
    for (; idx < n->num_children; ++idx) {
      if (c < n->keys[idx]) break;
    }

    std::memmove(n->keys + idx + 1, n->keys + idx, n->num_children - idx);
    for (int i = n->num_children; i > idx; --i) n->children[i] = n->children[i - 1];

    n->keys[idx] = c;
    n->children[idx] = child;
    n->num_children++;
    return old_node;
  }

  // Upgrade to NODE48
  auto [ref, node48] = make_art_node<Art_node48>(NODE48);
  if (!node48) return old_node;

  Copy_header(node48, n);
  for (int i = 0; i < n->num_children; ++i) {
    node48->children[i] = n->children[i];
    node48->keys[n->keys[i]] = static_cast<unsigned char>(i + 1);
  }

  node48->num_children = n->num_children;
  return Add_child48(ref, c, child);
}

ART::ArtNodePtr ART::Add_child4(ArtNodePtr old_node, unsigned char c, const ArtNodePtr &child) {
  ut_a(old_node.get(m_tree->pool)->type() == NODE4);
  auto *n = static_cast<Art_node4 *>(old_node.get(m_tree->pool));

  if (n->num_children < 4) {
    int idx{0};
    for (; idx < n->num_children; ++idx) {
      if (c < n->keys[idx]) break;
    }

    std::memmove(n->keys + idx + 1, n->keys + idx, n->num_children - idx);
    for (int i = n->num_children; i > idx; --i) n->children[i] = n->children[i - 1];

    n->keys[idx] = c;
    n->children[idx] = child;
    n->num_children++;
    return old_node;
  }

  // Upgrade to NODE16
  auto [ref, node16] = make_art_node<Art_node16>(NODE16);
  if (!node16) return old_node;

  Copy_header(node16, n);
  for (int i = 0; i < 4; ++i) {
    node16->children[i] = n->children[i];
    node16->keys[i] = n->keys[i];
  }

  node16->num_children = n->num_children;
  return Add_child16(ref, c, child);
}

void ART::Add_child(ArtNodePtr &new_node, ArtNodePtr &old_node, unsigned char c, const ArtNodePtr &child) {
  if (!old_node) return;

  ut_a(!is_leaf(old_node.get(m_tree->pool)));
  switch (old_node.get(m_tree->pool)->type()) {
    case NODE4:
      new_node = Add_child4(old_node, c, child);
      break;
    case NODE16:
      new_node = Add_child16(old_node, c, child);
      break;
    case NODE48:
      new_node = Add_child48(old_node, c, child);
      break;
    case NODE256:
      new_node = Add_child256(old_node, c, child);
      break;
    default:
      std::abort();
  }
}

void ART::Remove_child256(ArtNodePtr &node, unsigned char c) {
  ut_a(node.get(m_tree->pool)->type() == NODE256);
  auto *n = static_cast<Art_node256 *>(node.get(m_tree->pool));

  if (!n->children[c]) return;

  n->children[c] = nullptr;
  n->num_children--;
  if (n->num_children == 37) {
    auto [ref, new_node] = Try_shrink<Art_node48>(NODE48);
    if (!new_node) return;

    auto *n48 = new_node;
    int pos{0};
    for (int i = 0; i < 256; ++i) {
      if (n->children[i]) {
        n48->children[pos] = n->children[i];
        n48->keys[i] = static_cast<unsigned char>(pos + 1);
        pos++;
      }
    }

    n48->num_children = pos;
    Copy_header(new_node, n);
    node = ref;
  }
}

void ART::Remove_child48(ArtNodePtr &node, unsigned char c) {
  ut_a(node.get(m_tree->pool)->type() == NODE48);
  auto *n = static_cast<Art_node48 *>(node.get(m_tree->pool));

  unsigned char pos = n->keys[c];
  if (!pos) return;

  n->children[pos - 1] = nullptr;
  n->keys[c] = 0;
  n->num_children--;
  if (n->num_children == 12) {
    auto [ref, new_node] = Try_shrink<Art_node16>(NODE16);
    if (!new_node) return;

    Copy_header(new_node, n);
    auto *n16 = new_node;
    int slot{0};
    for (int i = 0; i < 256 && slot < 16; ++i) {
      if (n->keys[i]) {
        n16->keys[slot] = static_cast<unsigned char>(i);
        n16->children[slot] = n->children[n->keys[i] - 1];
        slot++;
      }
    }
    // Without this the replacement reports zero children and every later
    // Find_child on it fails, silently orphaning the whole subtree.
    n16->num_children = static_cast<uint8_t>(slot);
    node = ref;
  }
}

void ART::Remove_child16(ArtNodePtr &node, uchar c) {
  ut_a(node.get(m_tree->pool)->type() == NODE16);
  auto *n = static_cast<Art_node16 *>(node.get(m_tree->pool));

  int idx{0};
  for (; idx < n->num_children; ++idx) {
    if (n->keys[idx] == c) break;
  }

  if (idx < n->num_children) {
    std::memmove(n->keys + idx, n->keys + idx + 1, n->num_children - idx - 1);
    for (int i = idx; i < n->num_children - 1; ++i) n->children[i] = n->children[i + 1];
    n->children[n->num_children - 1] = nullptr;
    n->num_children--;
  }

  if (n->num_children == 3) {
    auto [ref, new_node] = Try_shrink<Art_node4>(NODE4);
    if (!new_node) return;

    Copy_header(new_node, n);
    auto *n4 = new_node;
    for (int i = 0; i < n->num_children; ++i) {
      n4->keys[i] = n->keys[i];
      n4->children[i] = n->children[i];
    }

    n4->num_children = n->num_children;
    node = ref;
  }
}

void ART::Remove_child4(ArtNodePtr &node, uchar c, const uchar *key) {
  ut_a(node.get(m_tree->pool)->type() == NODE4);
  auto *n = static_cast<Art_node4 *>(node.get(m_tree->pool));

  int idx{0};
  for (; idx < n->num_children; ++idx) {
    if (n->keys[idx] == c) break;
  }

  if (idx < n->num_children) {
    std::memmove(n->keys + idx, n->keys + idx + 1, n->num_children - idx - 1);
    for (int i = idx; i < n->num_children - 1; ++i) n->children[i] = n->children[i + 1];
    n->children[n->num_children - 1] = nullptr;
    n->num_children--;
  }

  if (n->num_children == 1) {
    ArtNodePtr remaining = n->children[0];
    if (remaining.terminal()) {
      // Retain the sole surviving edge as an explicit prefix. Reuse the
      // Node4 block so deletion cannot fail allocating a replacement.
      static_assert(sizeof(Art_prefix) <= sizeof(Art_node4));
      uchar bytes[17]{};
      const int last = remaining.path_length() - 1;
      std::memcpy(bytes, key, last);
      bytes[last] = n->keys[0];
      std::destroy_at(n);
      std::construct_at(reinterpret_cast<Art_prefix *>(n), bytes, remaining);
      return;
    }
    if (!remaining.leaf(m_tree->pool)) {
      auto *child = to_inner(remaining.get(m_tree->pool));
      // Build combined prefix: parent_partial + edge_byte + child_partial.
      // partial[] only materialises the first MAX_PREFIX_LEN bytes of it, but
      // partial_len must record the *true* combined length -- clamping it to
      // MAX_PREFIX_LEN, which is what this did, shortens the compressed path
      // and makes every key below the collapsed node unreachable once the
      // prefixes involved are long enough to overflow the buffer.
      const uint32_t merged_len = n->partial_len + 1 + child->partial_len;

      unsigned char buf[MAX_PREFIX_LEN];
      uint32_t filled = std::min(n->partial_len, MAX_PREFIX_LEN);
      std::memcpy(buf, n->partial, filled);

      if (n->partial_len < MAX_PREFIX_LEN) {
        buf[filled++] = n->keys[0];  // the single remaining edge byte
        if (filled < MAX_PREFIX_LEN) {
          const uint32_t sub = std::min(child->partial_len, MAX_PREFIX_LEN - filled);
          std::memcpy(buf + filled, child->partial, sub);
          filled += sub;
        }
      }

      std::memcpy(child->partial, buf, filled);
      child->partial_len = merged_len;

      // do NOT call Copy_header here — it would silently overwrite
      // remaining->partial and remaining->partial_len with the shorter parent
      // values, discarding the combined prefix we just computed.
    }

    node = std::move(remaining);
  }
}

void ART::Remove_child(ArtNodePtr &node, unsigned char c, const uchar *key) {
  if (!node) return;

  switch (node.get(m_tree->pool)->type()) {
    case NODE4:
      Remove_child4(node, c, key);
      break;
    case NODE16:
      Remove_child16(node, c);
      break;
    case NODE48:
      Remove_child48(node, c);
      break;
    case NODE256:
      Remove_child256(node, c);
      break;
    default:
      std::abort();
  }
}

int ART::Check_prefix(const Art_inner_node *n, const unsigned char *key, int key_len, int depth) {
  int min_tmp = static_cast<int>(std::min(n->partial_len, MAX_PREFIX_LEN));
  int max_cmp = std::min(min_tmp, key_len - depth);
  for (int i = 0; i < max_cmp; ++i) {
    if (n->partial[i] != key[depth + i]) return i;
  }

  return max_cmp;
}

int ART::Prefix_mismatch(ArtNodePtr ref, const unsigned char *key, int key_len, int depth) {
  const auto *n = to_inner(ref.get(m_tree->pool));
  int min_tmp = static_cast<int>(std::min(n->partial_len, MAX_PREFIX_LEN));
  int max_cmp = std::min(min_tmp, key_len - depth);
  int idx{0};

  for (; idx < max_cmp; ++idx) {
    if (n->partial[idx] != key[depth + idx]) return idx;
  }

  if (n->partial_len > MAX_PREFIX_LEN) {
    const Art_leaf *l = Minimum(ref);
    if (!l) return idx;

    int mkcmp = std::min(static_cast<int>(l->key_length()), key_len) - depth;
    for (; idx < mkcmp; ++idx) {
      if (l->key()[idx + depth] != key[depth + idx]) return idx;
    }
  }

  return idx;
}

int ART::Leaf_compare(const Art_leaf *n, const unsigned char *key, int key_len, int /*depth*/) {
  if (n->key_length() != static_cast<uint32_t>(key_len)) return 1;

  return std::memcmp(n->key(), key, key_len);
}

int ART::Leaf_partial_matches(const Art_leaf *n, const unsigned char *key, int key_len, int depth) {
  int max_cmp = static_cast<int>(std::min(n->key_length(), static_cast<uint32_t>(key_len))) - depth;
  if (max_cmp < 0) return 1;

  return std::memcmp(n->key() + depth, key + depth, max_cmp);
}

void ART::Copy_header(Art_inner_node *dest, const Art_inner_node *src) {
  dest->partial_len = src->partial_len;
  std::memcpy(dest->partial, src->partial, std::min(MAX_PREFIX_LEN, src->partial_len));
}
}  // namespace Index
}  // namespace Imcs
}  // namespace ShannonBase
