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
/** Adaptive Radix Tree from https://github.com/armon/libart, which's in c.
 *  re-impl in c++.
 */
#ifndef __SHANNONBASE_ART_H__
#define __SHANNONBASE_ART_H__

#include <assert.h>
#include <stdint.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <vector>

#include "include/my_inttypes.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/utils/memory_pool.h"

namespace ShannonBase {
namespace Imcs {
namespace Index {
// Forward declare
class ART;

class ART {
 public:
  ART() : m_tree(nullptr), m_inited(false) {}

  ~ART() {
    if (m_inited.load()) ART_tree_destroy();
  }

  ART(const ART &) = delete;
  ART &operator=(const ART &) = delete;

  ART(ART &&other) noexcept : m_tree(std::move(other.m_tree)), m_inited(other.m_inited.load()) {
    other.m_inited = false;
  }

  ART &operator=(ART &&other) noexcept {
    if (this != &other) {
      if (m_inited.load()) ART_tree_destroy();
      m_tree = std::move(other.m_tree);
      m_inited = other.m_inited.load();
      other.m_inited = false;
    }
    return *this;
  }

  enum NodeType { UNKNOWN = 0, NODE4 = 1, NODE16, NODE48, NODE256, LEAF, PREFIX };

  // Inlined prefix bytes per inner node. Path compression stays correct beyond
  // this bound -- partial_len keeps the true length and the search paths fall
  // back to a leaf key (see Prefix_mismatch) -- so this trades a rare extra key
  // probe for a much smaller index. 16 covers the composite keys in practice
  // (TPC-H's widest primary key encodes to 12 bytes). Leaves do not carry it.
  static constexpr uint32_t MAX_PREFIX_LEN{16};

  using ART_Func =
      std::function<int(void *data, const void *key, uint32_t key_len, const void *value, uint32_t value_len)>;

  // The tree uses this tag to destroy the concrete type in its pool.
  struct Art_node {
    explicit Art_node(NodeType t) : node_type(static_cast<uint8_t>(t)) {}

    Art_node(const Art_node &) = default;
    Art_node &operator=(const Art_node &) = default;

    NodeType type() const { return static_cast<NodeType>(node_type); }

    uint8_t node_type{UNKNOWN};
  };

  /**
   * Base of the four inner-node fan-outs.  Only inner nodes own a compressed
   * path prefix and a child count; leaves used to inherit both, plus a
   * shared_mutex nothing ever locked, at a cost of 76 bytes per indexed row.
   *
   * Concurrency is the tree-wide Art_tree::tree_mutex, not per node.  The
   * eventual Optimistic Lock Coupling migration wants a version counter here,
   * not a mutex, so no lock word is reserved.
   */
  struct Art_inner_node : public Art_node {
    explicit Art_inner_node(NodeType t) : Art_node(t) { std::memset(partial, 0, MAX_PREFIX_LEN); }

    // 16 bits: a full Node256 has 256 children, which wrapped a uint8_t to 0.
    uint16_t num_children{0};
    uint32_t partial_len{0};
    unsigned char partial[MAX_PREFIX_LEN];
  };

  /**
   * ART leaf: one key and the values stored under it.
   *
   * Rapid's indexes are non-unique, so a key can carry several row ids.  This
   * is the classic ART leaf shape -- the key bytes live inside the node rather
   * than behind a std::vector -- with a small inline buffer that holds the key
   * and the first values together:
   *
   *     buffer: [ key_len bytes of key ][ value_count * value_len bytes ]
   *
   * A framed BIGINT and its row ID fit in the pooled leaf, as do a framed
   * INT and two row IDs.
   * Larger payloads spill into a single heap block.
   *
   * All values under one key share a width: they are row ids.  The width is
   * taken from the first value stored and a later value of a different width
   * is refused rather than silently packed wrong.
   *
   * Not thread-safe on its own.  Every mutation runs under Art_tree::tree_mutex
   * held exclusively and every read under it held at least shared; the leaf's
   * own shared_mutex was redundant with that and has been removed.  Callers
   * that walk leaves outside ART's own methods -- ARTIterator -- must hold that
   * lock themselves.
   */
  struct Art_leaf : public Art_node {
    // Bytes of the node reserved for key + values before spilling to the heap.
    static constexpr uint32_t INLINE_CAPACITY{32};

    Art_leaf() : Art_node(LEAF) { m_inline[0] = 0; }

    Art_leaf(const unsigned char *key_data, int key_length, const void *value_data, uint32_t value_length)
        : Art_node(LEAF) {
      m_inline[0] = 0;  // makes m_inline the active union member
      const uint32_t klen = (key_data && key_length > 0) ? static_cast<uint32_t>(key_length) : 0;
      const uint32_t vlen = (value_data && value_length && value_length <= UINT16_MAX) ? value_length : 0;
      Grow_to(static_cast<uint64_t>(klen) + vlen);  // throws bad_alloc, as the vector leaf did
      if (klen) std::memcpy(Buffer(), key_data, klen);
      m_key_len = klen;
      if (vlen) {
        std::memcpy(Buffer() + klen, value_data, vlen);
        m_value_len = static_cast<uint16_t>(vlen);
        Set_count(1);
      }
    }

    ~Art_leaf() {
      if (!Is_inline()) ::operator delete(m_heap.data);
    }

    // A leaf owns its overflow buffer.
    Art_leaf(const Art_leaf &) = delete;
    Art_leaf &operator=(const Art_leaf &) = delete;

    const unsigned char *key() const { return m_key_len ? Buffer() : nullptr; }

    uint32_t key_length() const { return m_key_len; }

    uint32_t value_count() const { return Is_inline() ? m_inline_count : m_heap.count; }

    uint32_t value_length() const { return m_value_len; }

    const unsigned char *value_at(uint32_t index) const {
      return (index < value_count()) ? Buffer() + m_key_len + index * m_value_len : nullptr;
    }

    unsigned char *mutable_value_at(uint32_t index) {
      if (!Is_inline()) m_heap.sorted_ids = false;
      return (index < value_count()) ? Buffer() + m_key_len + index * m_value_len : nullptr;
    }

    /**
     * Append one value under this key.  False when the width does not match
     * the values already stored, or when the leaf would exceed 4GB; throws
     * std::bad_alloc out of memory, which is what the vector leaf did.
     */
    bool add_value(const void *value, uint32_t value_len) {
      if (!value || value_len == 0 || value_len > UINT16_MAX) return false;

      const uint32_t count = value_count();
      if (count == 0) m_value_len = static_cast<uint16_t>(value_len);
      if (value_len != m_value_len) return false;

      const uint64_t need = uint64_t(m_key_len) + (uint64_t(count) + 1) * m_value_len;
      if (need > Capacity()) {
        // Grow large posting lists by 50% to limit unused capacity.
        const uint64_t slots = uint64_t(count) + std::max(1u, count < 32 ? count : count / 2);
        if (!Grow_to(uint64_t(m_key_len) + slots * m_value_len)) return false;
      }

      if (!Is_inline() && m_heap.sorted_ids && count && m_value_len == sizeof(row_id_t))
        m_heap.sorted_ids = Row_id(value_at(count - 1)) <= Row_id(value);
      std::memcpy(Buffer() + m_key_len + count * m_value_len, value, m_value_len);
      Set_count(count + 1);
      return true;
    }

    /** True when `value` is already stored under this key. */
    bool has_value(const void *value, uint32_t value_len) const {
      if (!value || value_count() == 0 || value_len != m_value_len) return false;

      // Bulk loads usually append increasing IDs. Reject an absent ID
      // beyond the tail in O(1), without sorting or changing scan order.
      if (!Is_inline() && m_heap.sorted_ids && value_len == sizeof(row_id_t)) {
        const auto target = Row_id(value);
        if (target > Row_id(value_at(value_count() - 1))) return false;
        uint32_t lo = 0, hi = value_count();
        while (lo < hi) {
          const uint32_t mid = lo + (hi - lo) / 2;
          const auto id = Row_id(value_at(mid));
          if (id == target) return true;
          if (id < target)
            lo = mid + 1;
          else
            hi = mid;
        }
        return false;
      }
      const unsigned char *base = Buffer() + m_key_len;
      for (uint32_t i = 0; i < value_count(); ++i) {
        if (std::memcmp(base + i * m_value_len, value, m_value_len) == 0) return true;
      }
      return false;
    }

    /** Remove the first value equal to `value`. False when there is no match. */
    bool remove_value(const void *value, uint32_t value_len) {
      if (!value || value_count() == 0 || value_len != m_value_len) return false;

      unsigned char *base = Buffer() + m_key_len;
      for (uint32_t i = 0; i < value_count(); ++i) {
        if (std::memcmp(base + i * m_value_len, value, m_value_len) != 0) continue;

        const uint32_t tail = (value_count() - i - 1) * m_value_len;
        if (tail) std::memmove(base + i * m_value_len, base + (i + 1) * m_value_len, tail);

        const auto left = value_count() - 1;
        Set_count(left);
        if (left == 0) m_value_len = 0;
        if (!Is_inline() && m_key_len + left * m_value_len <= INLINE_CAPACITY) {
          auto *old = m_heap.data;
          m_inline[0] = 0;
          std::memcpy(m_inline, old, m_key_len + left * m_value_len);
          m_inline_count = static_cast<uint8_t>(left);
          ::operator delete(old);
        }
        return true;
      }
      return false;
    }

    /** Overwrite the first value in place (the `replace` insert mode). */
    bool replace_first_value(const void *value, uint32_t value_len) {
      if (!value || value_count() == 0 || value_len != m_value_len) return false;

      if (!Is_inline()) m_heap.sorted_ids = false;
      std::memcpy(Buffer() + m_key_len, value, m_value_len);
      return true;
    }

    // Release any overflow storage.
    void clear() {
      if (!Is_inline()) ::operator delete(m_heap.data);

      m_key_len = 0;
      m_inline_count = 0;
      m_value_len = 0;
      m_inline[0] = 0;
    }

   private:
    static row_id_t Row_id(const void *bytes) {
      row_id_t id;
      std::memcpy(&id, bytes, sizeof(id));
      return id;
    }

    bool Is_inline() const { return m_inline_count != EXTERNAL; }
    uint32_t Capacity() const { return Is_inline() ? INLINE_CAPACITY : m_heap.capacity; }

    void Set_count(uint32_t count) {
      if (Is_inline()) {
        assert(count <= INLINE_CAPACITY);
        m_inline_count = static_cast<uint8_t>(count);
      } else {
        m_heap.count = count;
      }
    }

    unsigned char *Buffer() { return Is_inline() ? m_inline : m_heap.data; }
    const unsigned char *Buffer() const { return Is_inline() ? m_inline : m_heap.data; }

    bool Grow_to(uint64_t need) {
      if (need <= Capacity()) return true;
      if (need > UINT32_MAX) return false;

      auto *fresh = static_cast<unsigned char *>(::operator new(static_cast<size_t>(need)));
      const uint32_t count = value_count();
      const uint32_t keep = m_key_len + count * m_value_len;
      if (keep) std::memcpy(fresh, Buffer(), keep);
      bool sorted = true;
      if (!Is_inline()) {
        sorted = m_heap.sorted_ids;
        ::operator delete(m_heap.data);
      } else if (m_value_len == sizeof(row_id_t)) {
        for (uint32_t i = 1; i < count; ++i)
          if (Row_id(value_at(i - 1)) > Row_id(value_at(i))) sorted = false;
      }

      m_heap = Overflow{fresh, count, static_cast<uint32_t>(need), sorted};
      m_inline_count = EXTERNAL;
      return true;
    }

    // A resident payload needs at most one count byte. Keep the wider
    // count and capacity with the overflow pointer to preserve the 40-byte leaf.
    static constexpr uint8_t EXTERNAL = UINT8_MAX;
    static_assert(INLINE_CAPACITY < EXTERNAL);
    uint8_t m_inline_count{0};
    uint16_t m_value_len{0};
    uint32_t m_key_len{0};
    struct Overflow {
      unsigned char *data;
      uint32_t count;
      uint32_t capacity;
      bool sorted_ids;
    };
    union {
      Overflow m_heap;
      unsigned char m_inline[INLINE_CAPACITY];
    };
  };

  struct NodePool;
  // Low bits 01/10/11 carry the original INT encodings. 100 carries a
  // 56-bit row ID and BIGINT framing metadata. 000 addresses a pool block.
  class ArtNodePtr {
   public:
    ArtNodePtr() = default;
    ArtNodePtr(std::nullptr_t) {}
    bool operator==(const ArtNodePtr &) const = default;
    explicit operator bool() const { return m_bits != 0; }
    bool inlined() const { return (m_bits & 7) != 0; }
    bool terminal() const { return (m_bits & 7) == 4; }
    bool leaf(const NodePool &pool) const;
    Art_node *get(const NodePool &pool) const;
    static ArtNodePtr Pack(const uchar *key, int len, const void *value, uint32_t width);
    static ArtNodePtr Bigint(const uchar *key, int len, const void *value, uint32_t width);
    row_id_t inline_row_id() const {
      assert(inlined());
      return terminal() ? m_bits >> 8 : static_cast<uint32_t>(m_bits) >> 2;
    }
    // The final frame terminator is implicit in the tag.
    int path_length() const { return (m_bits & 8) ? 17 : 8; }
    uchar terminator() const { return (m_bits & 16) ? 255 : 0; }
    Art_leaf *read(const NodePool &pool, std::optional<Art_leaf> &scratch, const uchar *path) const;

   private:
    friend struct NodePool;
    uintptr_t m_bits{0};
  };
  static_assert(sizeof(ArtNodePtr) == sizeof(void *));

  // Sparse BIGINT keys terminate before all eight bytes appear on edges.
  // Store their compressed prefix without the codec's repeated markers.
  // Keeping all eight bytes makes this node independent of ancestor splits.
  struct Art_prefix : Art_node {
    Art_prefix(const uchar *key, ArtNodePtr id) : Art_node(PREFIX), terminal(id) {
      for (int i = 0; i < 8; ++i) bytes[i] = key[id.path_length() == 8 ? i : 2 + 2 * i];
    }
    uchar bytes[8];
    ArtNodePtr terminal;
  };

  // Accumulate the first 17 path bytes for callbacks, boundaries and scans.
  // A terminal is never below a truncated inner prefix.
  struct KeyPath {
    uchar bytes[18]{};
    unsigned length{0};
    void append(const Art_inner_node *inner, uchar edge) {
      const unsigned n = inner->partial_len;
      if (n > MAX_PREFIX_LEN || length + n >= sizeof(bytes)) return;
      std::memcpy(bytes + length, inner->partial, n);
      length += n;
      bytes[length++] = edge;
    }
  };

  struct Art_node4 : public Art_inner_node {
    Art_node4() : Art_inner_node(NODE4) {
      std::memset(keys, 0, sizeof(keys));
      children.fill(nullptr);
    }

    unsigned char keys[4];
    std::array<ArtNodePtr, 4> children;
  };

  struct Art_node16 : public Art_inner_node {
    Art_node16() : Art_inner_node(NODE16) {
      std::memset(keys, 0, sizeof(keys));
      children.fill(nullptr);
    }

    unsigned char keys[16];
    std::array<ArtNodePtr, 16> children;
  };

  struct Art_node48 : public Art_inner_node {
    Art_node48() : Art_inner_node(NODE48) {
      std::memset(keys, 0, sizeof(keys));
      children.fill(nullptr);
    }

    unsigned char keys[256];
    std::array<ArtNodePtr, 48> children;
  };

  struct Art_node256 : public Art_inner_node {
    Art_node256() : Art_inner_node(NODE256) { children.fill(nullptr); }

    std::array<ArtNodePtr, 256> children;
  };

  // References contain a one-based block number and a byte offset. A
  // block directory can move without rebasing any edges. Only tree writers
  // change it. The free list uses the storage of destroyed nodes.
  struct NodePool {
    struct Block {
      std::unique_ptr<std::byte[]> bytes;
      NodeType kind;
    };
    struct Bin {
      ArtNodePtr free;
      unsigned next{0}, end{0};
      uintptr_t block{0};
    };
    std::vector<Block> blocks;
    std::array<Bin, PREFIX + 1> bins{};

    ArtNodePtr allocate(NodeType kind, size_t size);
    void recycle(ArtNodePtr ref);
    void release() {
      std::vector<Block>().swap(blocks);
      bins = {};
    }
  };

  struct Art_tree {
    NodePool pool;
    ArtNodePtr root;
    std::atomic<size_t> size{0};  // number of (key, value) entries
    // Bumped (under the exclusive lock) by every mutation.  A cursor that
    // released the shared lock between steps compares it to detect that the
    // path it retained may be stale and re-seeks by key (see ARTIterator).
    std::atomic<uint64_t> version{0};
    mutable std::shared_mutex tree_mutex;
  };

  using ArtTreePtr = std::unique_ptr<Art_tree>;

  static bool is_leaf(const Art_node *node) { return node && node->type() == LEAF; }

  static const Art_leaf *to_leaf(const Art_node *node) {
    return is_leaf(node) ? static_cast<const Art_leaf *>(node) : nullptr;
  }

  static Art_leaf *to_leaf(Art_node *node) { return is_leaf(node) ? static_cast<Art_leaf *>(node) : nullptr; }

  /** Narrow to the inner-node base, which alone owns partial[]/num_children. */
  static Art_inner_node *to_inner(Art_node *node) {
    return (node && node->type() != LEAF) ? static_cast<Art_inner_node *>(node) : nullptr;
  }

  static const Art_inner_node *to_inner(const Art_node *node) {
    return (node && node->type() != LEAF) ? static_cast<const Art_inner_node *>(node) : nullptr;
  }

  // Lock order is always m_node_mutex -> tree_mutex.  Nothing may take
  // m_node_mutex while holding tree_mutex (ARTIterator caches the Art_tree*
  // up front for exactly that reason).
  inline int ART_tree_init() {
    std::unique_lock lk(m_node_mutex);
    if (!m_tree) {
      m_tree = std::make_unique<Art_tree>();
    } else {
      std::unique_lock tree_lock(m_tree->tree_mutex);
      Destroy_subtree(m_tree->root);
      m_tree->root = nullptr;
      m_tree->pool.release();
      m_tree->version.fetch_add(1, std::memory_order_release);
    }
    m_tree->size.store(0, std::memory_order_release);
    m_inited.store(true, std::memory_order_release);
    return 0;
  }

  /**
   * Tear the tree down.  The caller must have quiesced the index first: this
   * destroys the very mutex writers synchronise on, so no amount of locking
   * here can make a concurrent ART_insert() safe. Dropping the root under
   * tree_mutex at least keeps a writer that is already inside from walking a
   * half-freed tree.
   */
  inline int ART_tree_destroy() {
    std::unique_ptr<Art_tree> doomed;
    {
      std::unique_lock lk(m_node_mutex);
      m_inited.store(false, std::memory_order_release);
      if (m_tree) {
        {
          std::unique_lock tree_lock(m_tree->tree_mutex);
          Destroy_subtree(m_tree->root);
          m_tree->root = nullptr;
        }
        doomed = std::move(m_tree);
      }
    }
    // Release the pool chunks outside both locks.
    doomed.reset();
    return 0;
  }

  inline bool Art_initialized() const {
    std::shared_lock lk(m_node_mutex);
    return m_inited.load(std::memory_order_acquire);
  }

  inline Art_tree *tree() const {
    std::shared_lock lk(m_node_mutex);
    return m_tree.get();
  }

  Art_node *root() const;

  /** Outcome of an insert; REJECTED is the only failure. */
  enum class InsertResult : uint8_t {
    INSERTED = 0,  // a new (key, value) entry now exists
    DUPLICATE,     // that exact (key, value) was already present: no-op
    REPLACED,      // an existing value was overwritten (replace mode)
    REJECTED       // bad args, value width mismatch, value > 64KB, or the key is a
                   // prefix of / has a prefix among existing keys (keys must be
                   // prefix-free, which RapidKeyCodec's terminators guarantee)
  };

  /** Insert reporting what happened.  Prefer this over ART_insert(). */
  InsertResult ART_try_insert(const unsigned char *key, int key_len, const void *value, uint32_t value_len);

  /**
   * Atomically move `value` from `old_key` to `new_key` under ONE exclusive
   * lock, so a concurrent reader never observes the row under neither key.
   * Idempotent for replays (a missing old entry is not an error).  Returns
   * REJECTED, leaving the old entry untouched, when the new entry is refused.
   */
  InsertResult ART_move_value(const unsigned char *old_key, int old_len, const unsigned char *new_key, int new_len,
                              const void *value, uint32_t value_len);

  /** Legacy form: returns the previous value on replace, else nullptr.  Cannot report REJECTED. */
  void *ART_insert(const unsigned char *key, int key_len, void *value, uint32_t value_len);
  /**
   * Remove the leaf addressed by `key` with every value under it.  Returns a
   * non-null marker when the key was present, nullptr otherwise -- the value
   * bytes are gone with the leaf, so there is nothing to hand back.
   */
  void *ART_delete(const unsigned char *key, int key_len);
  /**
   * Remove a single value from the leaf addressed by `key`, leaving the leaf
   * (and its other duplicate values) in place.  The leaf is removed only when
   * its last value is deleted.  Returns a non-null marker when a matching
   * value was found and removed, nullptr otherwise.
   */
  void *ART_delete_value(const unsigned char *key, int key_len, const void *value, uint32_t value_len);
  /**
   * Address of the last value stored under `key`, or nullptr.
   *
   * The pointer is into the leaf and stops being safe the moment this call
   * returns: the tree lock it took is released, and a concurrent writer may
   * free the leaf.  Prefer ART_search_copy unless the caller can prove no
   * writer can run.
   */
  void *ART_search(const unsigned char *key, int key_len);
  /**
   * Copy the last value stored under `key` into `out`, under the tree lock.
   * False when the key is absent or the stored values are not `out_len` wide.
   */
  bool ART_search_copy(const unsigned char *key, int key_len, void *out, uint32_t out_len);
  // A full key identifies one leaf. Copy its inline row IDs in insertion
  // order under the tree lock. A full buffer signals possible truncation
  // to the caller, which can replay with a resumable cursor.
  size_t ART_search_rowids(const unsigned char *key, int key_len, row_id_t *out, size_t capacity) {
    if (!key || key_len <= 0 || !out || !capacity || !m_inited.load(std::memory_order_acquire)) return 0;
    std::shared_lock lock(m_tree->tree_mutex);
    return Search_rowids_locked(key, key_len, out, capacity);
  }

  struct RowidProbe {
    const uchar *key;
    int length;
    row_id_t *out;
    size_t capacity;
    size_t count;
  };
  void ART_search_batch(std::span<RowidProbe> probes);

  std::vector<std::vector<uint8_t>> ART_search_all(const unsigned char *key, int key_len);
  int ART_iter(ART_Func cb, void *data);

  /**
   * Copy the `idx`-th value of the minimum / maximum-key leaf into `out`,
   * under the tree lock.  True when the leaf and the value exist.
   *
   * Prefer these over ART_minimum()/ART_maximum(): those return a leaf pointer
   * the tree no longer protects once they return, and a concurrent writer can
   * free it before the caller reads through it.
   */
  bool ART_minimum_copy(void *out, uint32_t out_len, uint32_t idx);
  bool ART_maximum_copy(void *out, uint32_t out_len, uint32_t idx);

  /**
   * Raw access to the boundary leaves.  The returned pointer is valid only
   * while nothing else writes to the tree, so this is for single-threaded
   * callers (tests) only.
   */
  Art_leaf *ART_minimum();
  Art_leaf *ART_maximum();

 private:
  void *Recursive_insert(ArtNodePtr &node, const unsigned char *key, int key_len, void *value, uint32_t value_len,
                         int depth, InsertResult *res, int replace);

  // `removed` receives the number of values the unhooked leaf held.
  ArtNodePtr Recursive_delete(ArtNodePtr &node, const unsigned char *key, int key_len, int depth, void *&result,
                              uint32_t *removed);

  // Bodies shared by the public entry points; caller holds tree_mutex exclusive.
  InsertResult Insert_locked(const unsigned char *key, int key_len, void *value, uint32_t value_len, void **old_out);
  bool Delete_value_locked(const unsigned char *key, int key_len, const void *value, uint32_t value_len);

  template <class T, class... Args>
  std::pair<ArtNodePtr, T *> make_art_node(NodeType kind, Args &&...args) const {
    static_assert(sizeof(T) >= sizeof(ArtNodePtr));
    auto &pool = m_tree->pool;
    auto ref = pool.allocate(kind, sizeof(T));
    try {
      auto *node = std::construct_at(reinterpret_cast<T *>(ref.get(pool)), std::forward<Args>(args)...);
      assert(node->type() == kind);
      return {ref, node};
    } catch (...) {
      pool.recycle(ref);
      throw;
    }
  }

  template <class T>
  std::pair<ArtNodePtr, T *> Try_shrink(NodeType kind) {
    try {
      return make_art_node<T>(kind);
    } catch (const std::bad_alloc &) {
      return {};
    }
  }

  void Release_node(ArtNodePtr node);
  void Destroy_subtree(ArtNodePtr node);
  ArtNodePtr Make_leaf(const uchar *key, int len, const void *value, uint32_t width, int depth);
  ArtNodePtr *Find_slot(const uchar *key, int len, int *depth_out = nullptr);
  const Art_leaf *Find_leaf(const uchar *key, int len, std::optional<Art_leaf> &scratch);
  Art_node *Materialize(ArtNodePtr &slot, const uchar *path) const;
  size_t Search_rowids_locked(const uchar *key, int len, row_id_t *out, size_t capacity);

  /**
   * Address of the slot inside `n` that holds the child labelled `c`, so a
   * caller can replace the child in place (leaf -> Node4 on insert, or a
   * collapsed node on delete).  nullptr when `n` is a leaf or has no such
   * edge; the slot itself may hold nullptr.  Valid only while tree_mutex is
   * held and no structural change intervenes.
   */
  ArtNodePtr *Find_child_slot(Art_node *n, unsigned char c);

  inline uint64_t art_size() const { return m_tree ? m_tree->size.load(std::memory_order_acquire) : 0; }

  ArtNodePtr *Boundary(ArtNodePtr *slot, bool maximum, KeyPath *path = nullptr);
  const Art_leaf *Minimum(ArtNodePtr root);
  void Copy_header(Art_inner_node *dest, const Art_inner_node *src);

  void Add_child(ArtNodePtr &new_node, ArtNodePtr &old_node, unsigned char c, const ArtNodePtr &child);
  ArtNodePtr Add_child256(ArtNodePtr old_node, unsigned char c, const ArtNodePtr &child);
  ArtNodePtr Add_child48(ArtNodePtr old_node, unsigned char c, const ArtNodePtr &child);
  ArtNodePtr Add_child16(ArtNodePtr old_node, unsigned char c, const ArtNodePtr &child);
  ArtNodePtr Add_child4(ArtNodePtr old_node, unsigned char c, const ArtNodePtr &child);

  void Remove_child(ArtNodePtr &node, unsigned char c, const uchar *key);
  void Remove_child256(ArtNodePtr &node, unsigned char c);
  void Remove_child48(ArtNodePtr &node, unsigned char c);
  void Remove_child16(ArtNodePtr &node, uchar c);
  void Remove_child4(ArtNodePtr &node, uchar c, const uchar *key);

  int Recursive_iter(ArtNodePtr slot, ART_Func &cb, void *data, KeyPath &path);
  int Check_prefix(const Art_inner_node *n, const unsigned char *key, int key_len, int depth);
  int Prefix_mismatch(ArtNodePtr ref, const unsigned char *key, int key_len, int depth);
  int Leaf_compare(const Art_leaf *n, const unsigned char *key, int key_len, int depth);
  int Leaf_partial_matches(const Art_leaf *n, const unsigned char *key, int key_len, int depth);

  mutable std::shared_mutex m_node_mutex;
  std::unique_ptr<Art_tree> m_tree{nullptr};
  std::atomic<bool> m_inited{false};
};
inline ART::Art_node *ART::ArtNodePtr::get(const NodePool &pool) const {
  assert(!inlined());
  if (!m_bits) return nullptr;
  auto *base = pool.blocks[(m_bits >> 16) - 1].bytes.get();
  return reinterpret_cast<Art_node *>(base + (m_bits & 0xffff));
}

inline bool ART::ArtNodePtr::leaf(const NodePool &pool) const {
  if (inlined()) return true;
  auto *node = get(pool);
  return node && (node->type() == LEAF || node->type() == PREFIX);
}

}  // namespace Index
}  // namespace Imcs
}  // namespace ShannonBase
#endif  // __SHANNONBASE_ART_H__