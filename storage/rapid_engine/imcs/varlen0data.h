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

   Copyright (c) 2023, 2024, Shannon Data AI and/or its affiliates.

   The fundmental code for imcs. Column Unit.
*/
#ifndef __SHANNONBASE_VAR_LEN_DATA_POOL_H__
#define __SHANNONBASE_VAR_LEN_DATA_POOL_H__

#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "field_types.h"  //for MYSQL_TYPE_XXX
#include "my_inttypes.h"  //uintxxx

// univ.i defines UNIV_DEBUG and then pulls in ut0dbg.h; including ut0dbg.h
// directly leaves ut_ad() empty while other headers still see UNIV_DEBUG.
#include "storage/innobase/include/univ.i"

#include "storage/rapid_engine/include/rapid_arch_inf.h"  //cache line sz
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/utils/memory_pool.h"
/**
 * VarlenDataPool (Variable-length Data Pool)
 *
 * Purpose:
 * 1. Manage very long variable-length data (VARCHAR, TEXT, BLOB)
 * 2. Memory-efficient variable-length data storage
 *
 * Design Philosophy (current implementation):
 * - Data below INLINE_THRESHOLD is stored inline in the CU data area.
 * - Everything else is stored in this in-memory arena.  Fresh space is handed
 *   out by bumping a per-block watermark; space freed by retire() goes onto a
 *   size-bucketed reuse list and is handed out again by a later allocate().
 * - A reference stays valid until the allocation is retired.  Two things keep
 *   zero-copy readers safe once retired space became reusable:
 *     * get_data_ptr() hands back a VarlenReadGuard holding a shared lock on
 *       m_mutex, and allocate_in_pool() needs it exclusively -- so an in-flight
 *       read blocks the reuse that would overwrite the bytes under it.  Every
 *       CU read path keeps the guard alive for as long as it uses the pointer.
 *     * CU retires an old pool reference only once no ReadView can still
 *       select it (when the version node owning it is destroyed), so the bytes
 *       do not become reusable while they are still a legal snapshot answer.
 * - reclaim() frees whole blocks whose allocations have all been retired.
 *   The arena is also reclaimed wholesale when its owning CU is destroyed.
 *
 * Memory Layout:
 * ┌─────────────────────────────────────┐
 * │  Pool Header                        │
 * ├─────────────────────────────────────┤
 * │  Free List (Free Block Linked List) │
 * ├─────────────────────────────────────┤
 * │  Data Blocks                        │
 * │  ┌─────────┬─────────┬─────────┐    │
 * │  │ Block 1 │ Block 2 │ Block 3 │    │
 * │  └─────────┴─────────┴─────────┘    │
 * └─────────────────────────────────────┘
 */

class Field;

namespace ShannonBase {
namespace Imcs {
class CU;
class MemoryPool;

class VarlenDataPool : public MemoryObject {
 public:
  // Only the tightly-coupled CU read path may obtain a zero-copy pointer into
  // the pool; external callers must use copy_data().
  friend class CU;

  static constexpr size_t INLINE_THRESHOLD = 256;     // Inline threshold
  static constexpr size_t DEFAULT_BLOCK_SIZE = 1024;  // Default block size
  static constexpr size_t MIN_BLOCK_SIZE = 64;        // Minimum block size
  static constexpr size_t MAX_BLOCK_SIZE = 65536;     // Maximum block size
  static constexpr size_t ALIGNMENT = 8;              // Memory alignment

  // Largest payload that can be represented end-to-end.  VarlenReference.length
  // and BlockHeader.{size,used_size} are all uint32_t, and align_size() adds up
  // to ALIGNMENT-1 bytes before masking, so the safe upper bound is
  // UINT32_MAX - (ALIGNMENT-1).
  static constexpr size_t MAX_VARLEN_VALUE_SIZE = std::numeric_limits<uint32_t>::max() - (ALIGNMENT - 1);

  // Data Block
  /**
   * Data block header
   */
  struct SHANNON_ALIGNAS BlockHeader {
    uint32_t block_id{0};          // Block ID
    uint32_t size{0};              // Block size (including header)
    uint32_t used_size{0};         // Live bytes; accounting only, never an allocation cursor
    uint32_t high_water{0};        // End of the bump-allocated prefix
    uint32_t magic{MAGIC_NUMBER};  // Magic number (for validation)
    uint32_t live_allocations{0};  // Number of live allocations in this block

    BlockHeader *next_free{nullptr};  // Next free block (for free list)

    static constexpr uint32_t MAGIC_NUMBER = 0xDEADBEEF;

    BlockHeader() = default;

    bool is_valid() const { return magic == MAGIC_NUMBER; }

    // Fresh allocations are placed at high_water and every live or retired
    // extent lies below it, so high_water -- not used_size -- bounds both an
    // allocation and a reference.  used_size shrinks on retire() while
    // high_water never does: deriving available space from used_size would let
    // a later allocation land on top of a still-live extent above it.
    size_t available_space() const { return size - high_water; }
  };

  /**
   * Data block
   */
  struct SHANNON_ALIGNAS DataBlock {
    BlockHeader header;
    uchar data[1];  // Flexible array (actual size determined at runtime)

    // Disable copying
    DataBlock(const DataBlock &) = delete;
    DataBlock &operator=(const DataBlock &) = delete;
  };

  /**
   * Variable-length data reference (stored in CU's main data area).
   *
   * The on-disk / in-slot footprint of this struct is exactly
   * VARLEN_REF_SIZE bytes (see static_assert below).
   */
  struct VarlenReference {
    uint32_t block_id{0};          // Block ID
    uint32_t offset{0};            // Offset within block
    uint32_t length{0};            // Data length
    uint8_t storage_type{INLINE};  // Storage type

    enum Storage_Type : uint8_t {
      INLINE = 0,   // Inline storage (stored in CU data area)
      POOL = 1,     // Pool storage (stored in VarlenDataPool)
      OVERFLOW = 2  // Overflow storage (external file)
    };

    VarlenReference() = default;

    bool is_inline() const { return storage_type == INLINE; }

    bool is_pool() const { return storage_type == POOL; }

    bool is_overflow() const { return storage_type == OVERFLOW; }
  };

  /**
   * In-memory size of a VarlenReference (may include tail padding).
   *
   * NOTE: this is NOT a persistence format.  If VarlenReference ever needs a
   * stable on-disk / CU-slot binary layout it must be encoded field-by-field
   * using VARLEN_REF_DISK_SIZE below, never sizeof(VarlenReference) (padding
   * and alignment are compiler/architecture dependent).
   */
  static constexpr size_t VARLEN_REF_SIZE = sizeof(VarlenReference);

  /** Stable binary footprint of a VarlenReference: 4+4+4+1 bytes, no padding. */
  static constexpr size_t VARLEN_REF_DISK_SIZE = 4 + 4 + 4 + 1;

  /**
   * Allocation statistics
   */
  struct SHANNON_ALIGNAS AllocationStats {
    size_t allocation_count{0};
    size_t retired_count{0};
    size_t total_size{0};
    size_t used_size{0};
    double fragmentation_ratio{0.0};

    // Retires that named an extent this pool does not recognise (unknown or
    // dead block, out-of-range offset, already retired). The bytes are not
    // returned to used_size and the pool cannot tell whether they were ever
    // really live, so they are counted rather than dropped in silence: a
    // non-zero value means some caller is retiring references this pool did
    // not hand out, which used_size alone would never reveal.
    size_t rejected_retire_count{0};

    // Bytes permanently lost to splits below MIN_REUSE_SPLIT. Too small to be
    // worth a freelist entry, but they are still part of used_size forever, so
    // they explain a pool that grows while the live set does not.
    size_t lost_fragment_bytes{0};
  };

  /**
   * Constructor
   * @param initial_size: Initial size (bytes)
   * @param mem_pool: Memory pool (optional)
   */
  explicit VarlenDataPool(size_t initial_size = 1024 * 1024, std::shared_ptr<Utils::MemoryPool> mem_pool = nullptr);

  virtual ~VarlenDataPool();

  // Disable copying
  VarlenDataPool(const VarlenDataPool &) = delete;
  VarlenDataPool &operator=(const VarlenDataPool &) = delete;

  /**
   * Allocate variable-length data
   * @param data: Data pointer
   * @param length: Data length
   * @param ref: Output reference
   * @return: true if successful
   */
  bool allocate(const uchar *data, size_t length, VarlenReference &ref);

  /**
   * Retire a previously allocated reference.
   *
   * Arena semantics: the slot is marked as no longer referenced but its
   * memory is NOT reused.  It is reclaimed only when the whole block becomes
   * fully retired (see reclaim()) or when the owning CU is destroyed.
   *
   * Must be called exactly once per allocation; double-retiring a reference
   * would under-count the owning block's live allocations.
   */
  void retire(const VarlenReference &ref);

  /**
   * Read variable-length data
   * @param ref: Data reference
   * @param buffer: Output buffer
   * @param buffer_size: Buffer size
   * @return: Actual read length
   */
  size_t read(const VarlenReference &ref, uchar *buffer, size_t buffer_size) const;

  /**
   * Copy variable-length payload out of the pool under the pool lock.
   *
   * @param ref      Data reference (must be POOL storage).
   * @param out      Destination buffer (may be nullptr when max_len == 0).
   * @param max_len  Destination capacity.
   * @param out_len  [out] Number of bytes copied.
   * @return true on success.
   */
  bool copy_data(const VarlenReference &ref, void *out, size_t max_len, size_t &out_len) const;

  /**
   * RAII guard returned by get_data_ptr().  Holds a shared lock on the pool so
   * the underlying block cannot be reclaimed while the caller uses the pointer.
   */
  class VarlenReadGuard {
   public:
    VarlenReadGuard() = default;

    explicit VarlenReadGuard(const uchar *ptr) : m_ptr(ptr) {}

    VarlenReadGuard(std::shared_lock<std::shared_mutex> lock, const uchar *ptr) : m_lock(std::move(lock)), m_ptr(ptr) {}

    VarlenReadGuard(VarlenReadGuard &&) = default;
    VarlenReadGuard &operator=(VarlenReadGuard &&) = default;
    VarlenReadGuard(const VarlenReadGuard &) = delete;
    VarlenReadGuard &operator=(const VarlenReadGuard &) = delete;

    const uchar *get() const { return m_ptr; }

    // Explicit on purpose. While this converted implicitly,
    //   const uchar *p = cu->resolve_data(row);
    // compiled and destroyed the guard at the semicolon, releasing the pool
    // lock while the caller went on using -- and caching -- the pointer. That
    // is indistinguishable at the call site from the correct form, which keeps
    // the guard alive and reads through .get(). Requiring a cast makes the
    // lifetime mistake say so.
    explicit operator const uchar *() const { return m_ptr; }

    VarlenReadGuard &operator=(const uchar *ptr) {
      m_lock = std::shared_lock<std::shared_mutex>{};
      m_ptr = ptr;
      return *this;
    }

   private:
    std::shared_lock<std::shared_mutex> m_lock;
    const uchar *m_ptr{nullptr};
  };

  /**
   * Reclaim blocks whose allocations have all been retired.
   * @return: Number of bytes reclaimed
   */
  size_t reclaim();

  /**
   * Get Pool size
   */
  size_t get_total_size() const;

  /**
   * Get used size
   */
  size_t get_used_size() const;

  /**
   * Get fragmentation ratio
   */
  double get_fragmentation_ratio() const;

  /**
   * Get block count
   */
  size_t get_block_count() const;

  /**
   * Get allocation statistics
   */
  AllocationStats get_stats() const;

  /**
   * Verify Pool integrity
   */
  bool validate() const;

  /**
   * Print statistics summary
   */
  void dump_summary(std::ostream &out) const;

  /**
   * Allocate in Pool (public — caller can force pool storage when inline
   * is not suitable, e.g. when the CU slot is only large enough for the
   * VarlenReference itself).
   */
  bool allocate_in_pool(const uchar *data, size_t length, VarlenReference &ref);

 private:
  // Pool metadata
  struct SHANNON_ALIGNAS PoolHeader {
    size_t total_size{0};   // Total size
    size_t used_size{0};    // Used size
    size_t block_count{0};  // Block count
    size_t free_blocks{0};  // Free block count

    PoolHeader() = default;
  };

  PoolHeader m_header;

  // Data block list
  using BlockDeleter = std::function<void(DataBlock *)>;
  using BlockPtr = std::unique_ptr<DataBlock, BlockDeleter>;
  std::vector<BlockPtr> m_blocks;

  // Free block linked list (grouped by size)
  struct SHANNON_ALIGNAS FreeList {
    BlockHeader *head{nullptr};
    size_t count{0};

    FreeList() = default;
  };

  // Free lists (different size levels)
  static constexpr size_t NUM_FREELISTS = 8;
  FreeList m_freelists[NUM_FREELISTS];

  // Block index (block_id -> block)
  std::unordered_map<uint32_t, DataBlock *> m_block_index;

  // Next block ID
  std::atomic<uint32_t> m_next_block_id;

  // Concurrency control
  mutable std::shared_mutex m_mutex;

  // Statistics
  std::atomic<size_t> m_allocation_count;
  std::atomic<size_t> m_retired_count;
  std::atomic<size_t> m_rejected_retire_count{0};
  std::atomic<size_t> m_lost_fragment_bytes{0};

  // Currently-retired allocations, keyed by (block_id << 32) | offset.
  // Guarded by m_mutex.  Two jobs: a double-retire must not under-count
  // live_allocations and make reclaim() free a block with live references,
  // and it must not put the same extent on the reuse list twice, which would
  // hand the same bytes to two allocations.  An entry is erased when the
  // extent is handed back out by take_retired_extent(), so the set tracks the
  // retired-but-not-yet-reused population rather than growing forever.
  std::unordered_set<uint64_t> m_retired_refs;

  /**
   * A retired extent inside a block, available for reuse.
   *
   * Allocation inside a block used to be pure bump-pointer: retire() decremented
   * live_allocations and nothing else, so the bytes were unreachable until the
   * whole block became free.  One long-lived row therefore pinned a whole block,
   * and a repeatedly-updated BLOB/JSON/VECTOR column grew the pool with the
   * total volume ever written rather than with the live set.
   */
  struct RetiredExtent {
    uint32_t block_id{0};
    uint32_t offset{0};
    uint32_t size{0};  // aligned byte count, as handed to allocate_in_pool()
  };

  // Bucketed by get_freelist_index(size), same classes as m_freelists.
  std::vector<RetiredExtent> m_retired_extents[NUM_FREELISTS];

  // Don't bother tracking a leftover smaller than this after a split; it would
  // cost more in bookkeeping than it can ever satisfy.
  static constexpr size_t MIN_REUSE_SPLIT = 2 * ALIGNMENT;

  /**
   * Take a retired extent of at least `aligned_size` bytes, splitting the
   * remainder back onto the list.  Returns false when nothing fits.
   * Caller must hold m_mutex exclusively.
   */
  bool take_retired_extent(size_t aligned_size, uint32_t &block_id_out, uint32_t &offset_out);

  /** Record a retired extent for reuse.  Caller must hold m_mutex exclusively. */
  void add_retired_extent(uint32_t block_id, uint32_t offset, uint32_t size);

  /** Drop every retired extent belonging to `block_id`. Caller holds m_mutex. */
  void drop_retired_extents_for_block(uint32_t block_id);

  // Memory pool (for block allocation)
  std::shared_ptr<Utils::MemoryPool> m_memory_pool;

  /**
   * Retire a pool reference (internal).
   */
  void retire_in_pool(const VarlenReference &ref);

  /**
   * Read from Pool
   */
  size_t read_from_pool(const VarlenReference &ref, uchar *buffer, size_t buffer_size) const;

  /**
   * Zero-copy pointer into the pool (internal — CU read path only).  External
   * callers must use copy_data().
   */
  VarlenReadGuard get_data_ptr(const VarlenReference &ref) const;

  /**
   * Allocate new block
   */
  DataBlock *allocate_new_block(size_t size);

  /**
   * Find free block
   */
  DataBlock *find_free_block(size_t required_size);

  /**
   * Add to free list
   */
  void add_to_freelist(BlockHeader *header);

  /**
   * Remove from free list
   */
  void remove_from_freelist(BlockHeader *header);

  /**
   * Remove from free list using an explicit (pre-computed) bucket index.
   * Use this when available_space() has already been changed and the
   * bucket index implied by the current header state no longer matches
   * the bucket the block is actually chained into.
   */
  void remove_from_freelist_at(BlockHeader *header, size_t idx);

  /**
   * Get free list index
   */
  size_t get_freelist_index(size_t size) const;

  /**
   * Align size
   */
  static size_t align_size(size_t size);
};
}  // namespace Imcs
}  // namespace ShannonBase
#endif  //__SHANNONBASE_VAR_LEN_DATA_POOL_H__