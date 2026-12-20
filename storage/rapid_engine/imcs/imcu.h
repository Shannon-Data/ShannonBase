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

   The fundmental code for imcs.
*/

#ifndef __SHANNONBASE_IMCU_H__
#define __SHANNONBASE_IMCU_H__

#include <atomic>  //std::atomic<T>
#include <memory>  //std::unique_ptr<T>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "field_types.h"  //for MYSQL_TYPE_XXX
#include "my_inttypes.h"
#include "my_list.h"  //for LIST
#include "sql/debug_sync.h"
#include "sql/table.h"  //for TABLE

#include "storage/innobase/include/univ.i"  //UNIV_SQL_NULL

#include "storage/rapid_engine/compress/algorithms.h"
#include "storage/rapid_engine/imcs/cu.h"
#include "storage/rapid_engine/imcs/predicate.h"
#include "storage/rapid_engine/imcs/row0row.h"
#include "storage/rapid_engine/imcs/storage0index.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"  // rapid_counters
#include "storage/rapid_engine/trx/transaction.h"        // Transaction_Journal
#include "storage/rapid_engine/utils/memory_pool.h"

class Field;

namespace ShannonBase {
namespace Imcs {
class RpdTable;
class Imcu;
class ColumnStatistics;

/** Readers acquire the prefix completed by the single IMCU mutation lock holder. */
class PublishFrontier {
 public:
  size_t published() const { return m_published.load(std::memory_order_acquire); }

  void complete(size_t slot) {
    // A reservation is settled (written or tombstoned) before the next writer enters.
    ut_a(slot == m_published.load(std::memory_order_relaxed));
    restore(slot + 1);
  }

  void restore(size_t rows) { m_published.store(rows, std::memory_order_release); }

 private:
  std::atomic<size_t> m_published{0};
};

/**
 * Storage Index, Every IMCU header automatically creates and manages In-Memory Storage Indexes (IM storage indexes) for
 * its CUs. An IM storage index stores the minimum and maximum for all columns within the IMCU.
 * - Column statistics at IMCU level
 * - Used for query optimization: skip irrelevant IMCUs
 * - Similar to Oracle's Storage Index
 */
class Imcu : public MemoryObject {
 public:
  // IMCU Header
  struct SHANNON_ALIGNAS imcu_header_t {
    // Basic Information
    uint32 imcu_id{0};                    // IMCU identifier
    row_id_t start_row{0};                // Global start row ID
    row_id_t end_row{0};                  // Global end row ID (exclusive)
    size_t capacity{0};                   // Capacity (number of rows)
    std::atomic<size_t> current_rows{0};  // Slots allocated (writer-side cursor)

    // Reader-visible count is Imcu::m_frontier, not current_rows: current_rows
    // is bumped by allocate_row_id() before the slot's cells are written, so a
    // scan bounded by it would reach a half-applied row.

    alignas(64) std::chrono::system_clock::time_point created_at;
    std::chrono::system_clock::time_point last_modified;

    // Row-level Metadata (Shared). [TODO] In future we will use Hybrid Approach
    // Delete bitmap (shared across all columns). Allocated on the first
    // tombstone: a table that never deletes carries no bitmap at all, and a
    // null here means "no bit is set", which mirrors delete_count == 0.
    std::unique_ptr<bit_array_t> del_mask{nullptr};

    // NULL bitmaps (per column), allocated on the first NULL of that column.
    // null_masks[col_idx] = NULL bitmap of the column; a null entry means
    // "nothing in this column is NULL yet". A column that has no CU, or whose
    // CU is NOT NULL, never gets an entry at all.
    std::vector<std::unique_ptr<bit_array_t>> null_masks;

    // Lightweight transaction journal (metadata only)
    std::unique_ptr<TransactionJournal> txn_journal{nullptr};

    // Storage index (per-column statistics)
    std::unique_ptr<StorageIndex> storage_index{nullptr};

    // IMCU-level Statistics
    std::atomic<uint64> insert_count{0};
    std::atomic<uint64> update_count{0};
    std::atomic<uint64> delete_count{0};

    std::atomic<double> avg_row_size{0};
    std::atomic<size_t> compressed_size{0};
    std::atomic<size_t> uncompressed_size{0};

    // Transaction Boundaries
    Transaction::ID min_trx_id{Transaction::MAX_ID};
    Transaction::ID max_trx_id{0};
    uint64 min_scn{UINT64_MAX};
    uint64 max_scn{0};

    // GC Information
    std::chrono::system_clock::time_point last_gc_time{std::chrono::system_clock::now()};
    size_t version_count{0};
    double delete_ratio{0.0};

    std::chrono::system_clock::time_point last_compact_time{std::chrono::system_clock::now()};

    // Status Flags
    enum Status {
      ACTIVE,      // Writable
      READ_ONLY,   // Full/append-closed; existing rows remain readable and mutable
      COMPACTING,  // Being compacted
      TOMBSTONE    // Marked for deletion
    };

    std::atomic<Status> status{ACTIVE};

    imcu_header_t() = default;

    // Copy constructor (deep copy).
    //
    // NOTE: Each atomic member is loaded independently via
    // .load(memory_order_seq_cst), so the resulting snapshot is NOT
    // guaranteed to be mutually consistent across all fields.  Callers
    // that need a fully consistent point-in-time copy must serialize
    // through the owning IMCU's m_header_mutex.
    imcu_header_t(const imcu_header_t &other)
        : imcu_id(other.imcu_id),
          start_row(other.start_row),
          end_row(other.end_row),
          capacity(other.capacity),
          current_rows(other.current_rows.load()),
          created_at(other.created_at),
          last_modified(other.last_modified),
          insert_count(other.insert_count.load()),
          update_count(other.update_count.load()),
          delete_count(other.delete_count.load()),
          avg_row_size(other.avg_row_size.load()),
          compressed_size(other.compressed_size.load()),
          uncompressed_size(other.uncompressed_size.load()),
          min_trx_id(other.min_trx_id),
          max_trx_id(other.max_trx_id),
          min_scn(other.min_scn),
          max_scn(other.max_scn),
          last_gc_time(other.last_gc_time),
          version_count(other.version_count),
          delete_ratio(other.delete_ratio),
          status(other.status.load()) {
      if (other.del_mask) del_mask = std::make_unique<bit_array_t>(*other.del_mask);
      null_masks.reserve(other.null_masks.size());
      for (const auto &mask : other.null_masks) {
        null_masks.emplace_back(mask ? std::make_unique<bit_array_t>(*mask) : nullptr);
      }
      if (other.capacity) txn_journal = std::make_unique<TransactionJournal>(other.capacity);
      if (other.storage_index) storage_index = std::make_unique<StorageIndex>(*other.storage_index);
    }

    // assgin operator, move constructors disabled
    imcu_header_t &operator=(imcu_header_t other) = delete;
    imcu_header_t(imcu_header_t &&other) = delete;
    imcu_header_t &operator=(imcu_header_t &&) = delete;
  };

 public:
  Imcu(RpdTable *owner, TableMetadata &table_meta, row_id_t start_row, size_t capacity,
       std::shared_ptr<Utils::MemoryPool> mem_pool);
  Imcu() = default;
  virtual ~Imcu() = default;

  Imcu &operator=(Imcu other) = delete;
  Imcu(Imcu &&other) = delete;
  Imcu &operator=(Imcu &&) = delete;

  inline RpdTable *owner() { return m_owner_table; }

  inline imcu_header_t::Status get_status() const { return m_header.status.load(std::memory_order_acquire); }

  inline void set_status(imcu_header_t::Status status) { m_header.status.store(status, std::memory_order_release); }

  /**
   * Restore both watermarks at once. Used by snapshot restore,
   * where every row in the image is complete by construction and therefore
   * immediately visible.
   */
  inline void set_current_rows(size_t n) {
    ut_a(n <= m_header.capacity);
    m_header.current_rows.store(n, std::memory_order_release);
    m_frontier.restore(n);
  }

  /**
   * Tombstone one row and move delete_count/delete_ratio with it.
   *
   * Every del_mask bit must be set through here. is_fully_visible() reads
   * "delete_count == 0" as proof that no bit is set and lets callers skip the
   * per-row visibility walk entirely, so a bit set without the counter brings
   * deleted rows back to life for every scan that takes that fast path.
   *
   * Caller holds m_header_mutex exclusively.
   *
   * @return true when the bit went from clear to set (idempotent per row).
   */
  bool set_tombstone_locked(row_id_t local_row_id);

  /**
   * Allocate the tombstone bitmap if it does not exist yet.
   *
   * Caller holds m_header_mutex exclusively.
   */
  bit_array_t *ensure_del_mask_locked();

  /**
   * Allocate one column's NULL bitmap on demand. Returns nullptr for a column
   * this IMCU does not track (no CU, i.e. not a secondary field).
   *
   * Caller holds m_header_mutex exclusively.
   */
  bit_array_t *ensure_null_mask_locked(uint32 col_idx);

  /** Locking wrappers for callers outside the IMCU (snapshot restore). */
  bit_array_t *ensure_del_mask();
  bit_array_t *ensure_null_mask(uint32 col_idx);

  /**
   * Account for @a count tombstones set elsewhere -- currently only by
   * TransactionJournal::abort_transaction(), which owns the del_mask bits of
   * the rows it undoes. Same invariant as set_tombstone_locked().
   *
   * Caller holds m_header_mutex exclusively.
   */
  void add_tombstones_locked(size_t count);

#ifndef NDEBUG
  /** delete_count bounds the set del_mask bits from above. Debug builds only. */
  void assert_tombstone_counter_consistent() const;
#endif

  inline void rebuild_tombstone_counter() {
    const uint64 tombstones = m_header.del_mask ? static_cast<uint64>(m_header.del_mask->count_ones()) : 0;
    m_header.delete_count.store(tombstones, std::memory_order_release);
    const size_t rows = m_header.current_rows.load(std::memory_order_acquire);
    m_header.delete_ratio = (rows > 0) ? static_cast<double>(tombstones) / rows : 0.0;
  }

  /**
   * Set or clear one cell's NULL bit.
   *
   * insert_row()/update_row() maintain these masks themselves; this exists for
   * Snapshot restore, which rebuilds cells straight into the CUs and so
   * never goes through those paths. Returns false when the column has no mask
   * (a NOT NULL column, or a column this IMCU does not carry).
   */
  inline bool set_cell_null(uint32 col_idx, row_id_t local_row_id, bool is_null) {
    std::unique_lock lock(m_header_mutex);
    if (!is_null) {
      if (col_idx >= m_header.null_masks.size() || !m_header.null_masks[col_idx]) return false;
      Utils::Util::bit_array_reset(m_header.null_masks[col_idx].get(), local_row_id);
      return true;
    }

    bit_array_t *null_mask = ensure_null_mask_locked(col_idx);
    if (null_mask == nullptr) return false;
    Utils::Util::bit_array_set(null_mask, local_row_id);
    if (m_header.storage_index) m_header.storage_index->update_null(col_idx);
    return true;
  }

  inline void set_end_row(row_id_t r) { m_header.end_row = r; }

  /** Access to the header mutex (checkpoint uses it for a consistent cut). */
  inline std::shared_mutex &header_mutex() const { return m_header_mutex; }

  /**
   * Access to the DML/checkpoint barrier.  Every DML mutation holds this exclusively for its entire duration.
   * This serializes row/column mutation groups so rollback can never pop a
   * version created by another concurrent DML.  Checkpoint uses the same
   * exclusive barrier, yielding a single logical cut across all CUs.
   */
  inline std::shared_mutex &mutation_mutex() const { return m_mutation_mutex; }

  inline double deleted_ratio() const { return m_header.delete_ratio; }

  /**
   * Insert a row (IMCU-level entry point)
   * @param row_data: array of column data
   * @param context: execution context
   * @return local row_id within the IMCU, or INVALID_ROW_ID on failure
   */
  row_id_t insert_row(const Rapid_load_context *context, const RowBuffer &row_data);

  /**
   * Delete a row (core: mark deletion, column-independent)
   * @param local_row_id: local row ID within the IMCU
   * @param context: execution context
   * @param already_tombstoned: set to true when the row was already a
   *        tombstone, so the caller can avoid double counting the delete
   * @return SHANNON_SUCCESS on sucess.
   */
  int delete_row(const Rapid_load_context *context, row_id_t local_row_id, bool *already_tombstoned = nullptr);

  /**
   * Batch delete (vectorized)
   * @param local_row_ids: list of local row IDs
   * @param context: execution context
   * @return number of deleted rows
   */
  size_t delete_rows(const Rapid_load_context *context, const std::vector<row_id_t> &local_row_ids);

  /**
   * Update a row (only modifies affected columns)
   * @param local_row_id: local row ID
   * @param updates: column index -> new value map
   * @param context: execution context
   * @return SHANNON_SUCCESS on success
   */
  int update_row(const Rapid_load_context *context, row_id_t local_row_id,
                 const std::unordered_map<uint32, RowBuffer::ColumnValue> &updates);

  /**
   * @param context: scan context
   * @param offset : where start from
   * @param limit : how many PHYSICAL rows to examine (not an output quota)
   * @param predicates: filter conditions
   * @param projection: list of projected columns
   * @param callback: row callback (arbitrary callable; NOT type-erased via std::function)
   * @param max_emitted: stop once this many rows passed the filter
   * @param batch: optional sink for a range or selection under the mutation lock.
   * Return false without consuming anything to use the row callback.
   * @return physical rows examined; the next scan resumes at offset + return
   */
  template <typename CallBack, typename Batch = std::nullptr_t>
  inline size_t scan(Rapid_scan_context *context, size_t offset, size_t limit,
                     const std::vector<std::unique_ptr<Predicate>> &predicates, const std::vector<uint32> &projection,
                     CallBack &&callback, size_t max_emitted = SIZE_MAX, Batch batch = nullptr) {
    return scan_range_vectorized(context, offset, limit, predicates, projection, std::forward<CallBack>(callback),
                                 max_emitted, batch);
  }

  /**
   * Check row visibility (core: single-row check)
   * @param context: read scan context
   * @param local_row_id: local row ID
   * @param reader_txn_id: reader transaction ID
   * @param reader_scn: reader SCN
   * @return true if visible
   */
  bool is_row_visible(Rapid_scan_context *context, row_id_t local_row_id, Transaction::ID reader_txn_id,
                      uint64 reader_scn) const;

  /**
   * True when no row of this IMCU can be hidden from ANY snapshot: no row
   * carries a journal delta over its base image, and no row is physically
   * deleted. Both operands are atomics, so the check is O(1).
   *
   * Visibility itself is ReadView/SCN dependent and therefore NOT derivable
   * from IMCU metadata; this predicate only reports the snapshot-independent
   * case in which no per-row evaluation can change the outcome. Callers may
   * substitute get_row_count() for a visibility walk when it returns true.
   *
   * The caller must hold m_header_mutex (shared is enough).  delete_count == 0
   * is read as proof that no del_mask bit is set, but set_tombstone_locked()
   * sets the bit *before* it bumps that counter, so an unlocked reader could
   * observe the zero counter while a tombstone was already published.
   */
  inline bool is_fully_visible() const noexcept {
    const bool journal_empty = !m_header.txn_journal || m_header.txn_journal->get_entry_count() == 0;
    return journal_empty && m_header.delete_count.load(std::memory_order_acquire) == 0;
  }

  /** True while the journal holds changes no host transaction has committed. */
  inline bool has_uncommitted_changes() const {
    return m_header.txn_journal && m_header.txn_journal->get_active_txn_count() != 0;
  }

  /**
   * True when the journal cannot hide anything this reader should see, so the
   * stored slot values are already the reader's view and del_mask alone decides
   * visibility. A stricter predicate than is_fully_visible(): it accepts an
   * IMCU whose deltas all predate the reader's snapshot.
   *
   * The caller must hold m_header_mutex (shared is enough), the same lock the
   * journal entry publication takes.
   */
  inline bool journal_ignorable_for(Transaction *reader_trx) const {
    return !m_header.txn_journal || m_header.txn_journal->all_entries_visible_to(reader_trx);
  }

  struct ScanVisibilityState {
    // Stored slots are already this reader's view (no journal delta can hide
    // a row), so per-row version resolution can be skipped for visible rows.
    bool base_image{false};
    // No journal and no tombstones: every row is visible with no mask needed.
    bool fully_visible{false};
  };

  // One header-lock acquisition per scan batch for the visibility fast paths.
  inline ScanVisibilityState scan_visibility_state(Transaction *reader_trx, size_t count = 0) const {
    std::shared_lock lock(m_header_mutex);
    if (is_fully_visible()) {
      // No mask will be built, so account for these rows here.
      RAPID_COUNT(query_visibility_base_image_rows_total, count);
      return {true, true};
    }
    return {journal_ignorable_for(reader_trx), false};
  }

  /**
   * Batch visibility check (vectorized)
   * @param start_row: start row ID
   * @param count: number of rows
   * @param context: scan context
   * @param visibility_mask: output list of visible local row IDs
   */
  void check_visibility_batch(Rapid_scan_context *context, row_id_t start_row, size_t count,
                              bit_array_t &visibility_mask) const;

  void check_visibility_for_rows(Rapid_scan_context *context, const std::vector<row_id_t> &row_ids,
                                 bit_array_t &visibility_mask) const;

  /**
   * Gather-mode vectorized scan.
   * @param context: scan context
   * @param row_offsets: local row offsets within this IMCU (any order)
   * @param predicates: filter conditions
   * @param projection: list of projected columns
   * @param callback: row callback (templated, no std::function erasure)
   * @return number of scanned rows
   */
  template <typename CallBack>
  size_t scan_rows_vectorized(Rapid_scan_context *context, const std::vector<uint32_t> &row_offsets,
                              const std::vector<std::unique_ptr<Predicate>> &predicates,
                              const std::vector<uint32> &projection, CallBack &&callback) {
    if (row_offsets.empty()) return 0;

    // The buffers live on the scan context so that a repeated scan -- above
    // all a point lookup, which materializes a single row per call -- reuses
    // them instead of rebuilding them.
    const size_t proj_size = projection.size();
    context->row_buffer.assign(proj_size, nullptr);
    context->visible_cells.resize(proj_size);
    context->proj_cus.resize(proj_size);
    context->proj_null_masks.resize(proj_size);
    std::vector<const uchar *> &row_buffer = context->row_buffer;
    std::vector<VisibleCell> &visible_cells = context->visible_cells;
    std::vector<CU *> &proj_cus = context->proj_cus;
    std::vector<bit_array_t *> &proj_null_masks = context->proj_null_masks;

    // A bit-packed column has no per-row address: decode into a scratch buffer
    // and hand out pointers into it, instead of building a cell per row.
    std::vector<std::vector<uchar>> &packed_scratch = context->packed_scratch;
    std::vector<size_t> &packed_widths = context->packed_widths;
    packed_scratch.resize(proj_size);
    packed_widths.assign(proj_size, 0);

    // Reusable buffer to avoid per-chunk heap allocation.
    std::vector<row_id_t> &ids = context->scan_ids;
    ids.reserve(SHANNON_BATCH_NUM);

    size_t scanned{0};

    for (size_t chunk_start = 0; chunk_start < row_offsets.size(); chunk_start += SHANNON_BATCH_NUM) {
      if (context->m_thd) {
        DEBUG_SYNC(context->m_thd, "rapid_before_gather_chunk");
      }
      // Keep version selection, NULL bits, predicates and the callback's
      // copies in one read critical section. Publishing a new slot atomically
      // does not make an unsynchronized memcpy of that slot safe.
      std::shared_lock mutation_lock(m_mutation_mutex);
      // UPDATE may unpack a CU between batches. Inspect its encoding only
      // inside the same read critical section as the decode and callback.
      bool any_packed{false};
      for (size_t j = 0; j < proj_size; ++j) {
        const uint32 col = projection[j];
        proj_cus[j] = get_cu(col);
        proj_null_masks[j] = col < m_header.null_masks.size() ? m_header.null_masks[col].get() : nullptr;
        packed_widths[j] = proj_cus[j] && proj_cus[j]->is_bitpacked() ? proj_cus[j]->get_normalized_length() : 0;
        any_packed = any_packed || packed_widths[j] != 0;
      }
      size_t batch_size = std::min<size_t>(SHANNON_BATCH_NUM, row_offsets.size() - chunk_start);
      ids.assign(row_offsets.begin() + chunk_start, row_offsets.begin() + chunk_start + batch_size);

      const auto visibility_state = scan_visibility_state(context->m_trx, batch_size);
      const bool base_image = visibility_state.base_image;
      bit_array_t *predicate_mask_ptr{nullptr};
      bool all_pass{false};
      if (visibility_state.fully_visible && predicates.empty()) {
        all_pass = true;
      } else {
        bit_array_t &predicate_mask = Rapid_scan_context::reuse_mask(context->predicate_mask, batch_size);
        if (predicates.empty()) {
          bit_array_t &visibility_mask = Rapid_scan_context::reuse_mask(context->visibility_mask, batch_size);
          check_visibility_for_rows(context, ids, visibility_mask);
          const size_t byte_count = (batch_size + 7) / 8;
          std::memcpy(predicate_mask.data, visibility_mask.data, byte_count);
        } else if (visibility_state.fully_visible) {
          predicate_mask.reset();
          evaluate_predicates_for_rows(context, predicates, ids, predicate_mask);
        } else {
          bit_array_t &visibility_mask = Rapid_scan_context::reuse_mask(context->visibility_mask, batch_size);
          check_visibility_for_rows(context, ids, visibility_mask);
          predicate_mask.reset();
          evaluate_predicates_for_rows(context, predicates, ids, predicate_mask);
          predicate_mask.and_with(visibility_mask);
        }
        if (predicate_mask.is_all_false()) {
          scanned += batch_size;
          continue;
        }
        all_pass = predicate_mask.is_all_true();
        predicate_mask_ptr = &predicate_mask;
      }
      scanned += batch_size;

      if (any_packed) {
        for (size_t j = 0; j < proj_size; ++j) {
          if (packed_widths[j] != 0) packed_scratch[j].resize(batch_size * packed_widths[j]);
        }
      }
      size_t unpacked_rows{0};

      for (size_t i = 0; i < batch_size; ++i) {
        if (!all_pass && !Utils::Util::bit_array_get_fast(predicate_mask_ptr->data, i)) continue;

        const row_id_t local_row_id = ids[i];
        for (size_t j = 0; j < proj_size; ++j) {
          CU *cu = proj_cus[j];
          const bool current_is_null =
              proj_null_masks[j] && Utils::Util::bit_array_get(proj_null_masks[j], local_row_id);

          const size_t packed_width = packed_widths[j];
          if (packed_width != 0) {
            uchar *slot = packed_scratch[j].data() + i * packed_width;
            if (current_is_null) {
              row_buffer[j] = nullptr;
              continue;
            }
            if (cu->decode_packed_slot(local_row_id, slot)) {
              row_buffer[j] = slot;
              ++unpacked_rows;
              continue;
            }
            // A failed decode is not SQL NULL: let the canonical/MVCC path
            // select the visible cell instead.
          }

          row_buffer[j] = cu ? ((base_image && !cu->is_bitpacked())
                                    ? (current_is_null ? nullptr : cu->get_data_address(local_row_id))
                                    : cu->visible_scan_slot(local_row_id, current_is_null, context, visible_cells[j]))
                             : nullptr;
        }

        const row_id_t global_row_id = m_header.start_row + local_row_id;
        callback(global_row_id, row_buffer);
        context->rows_returned++;
        // `scanned` already counts the whole block; report only up to row i or the
        // rest of the block is skipped for good.
        if (context->limit > 0 && context->rows_returned >= context->limit) return scanned - batch_size + i + 1;
      }
      if (unpacked_rows != 0) RAPID_COUNT(query_bitpacked_unpack_rows_total, unpacked_rows);
    }

    return scanned;
  }

  /**
   * Read row data (specified columns)
   * @param local_row_id: local row ID
   * @param col_indices: indices of columns to read
   * @param context: scan context
   * @param output: output buffer
   */
  bool read_row(Rapid_scan_context *context, row_id_t local_row_id, const std::vector<uint32> &col_indices,
                RowBuffer &output);

  // Storage Index Operations
  /**
   * Determine if this IMCU can be skipped (based on Storage Index)
   * @param predicates: filter conditions
   * @return true if the IMCU can be skipped
   */
  inline bool can_skip_imcu(const std::vector<std::unique_ptr<Predicate>> &predicates) const {
    // Lock order is m_mutation_mutex -> m_header_mutex, matching
    // update_storage_index(), which holds both exclusively while it rebuilds
    // the zone map in place. Taking the header first here was an ABBA
    // inversion against it: a predicate scan held header(S) waiting for
    // mutation(S) while the background statistics refresh held mutation(X)
    // waiting for header(X), and neither lock has a timeout.
    //
    // The mutation lock is what makes the rebuild atomic for this reader.
    // Without it a scan can observe the index between reset_stats() and the
    // values being written back, and prune away IMCUs that still hold rows.
    std::shared_lock mutation_lock(m_mutation_mutex);
    std::shared_lock header_lock(m_header_mutex);
    return m_header.storage_index->can_skip_imcu_locked(predicates);
  }

  /**
   * Update the Storage Index, used in after `purge` operation done.
   */
  void update_storage_index();

  bool repopulate_allowed_locked() const;

  // Rebuild one cell of `dst` from the base value `src` holds, without feeding
  // the table-level statistics a second time.
  static bool copy_base_cell(CU *src, CU *dst, row_id_t local_row_id);

  // Maintenance
  /**
   * Garbage Collection
   * @param min_active_scn: minimum active SCN
   * @return number of bytes reclaimed
   */
  size_t garbage_collect(uint64 min_active_scn, uint64_t source_trx_limit = UINT64_MAX);

  // Finalize / undo all per-column before-images and row-journal entries for a
  // primary transaction. Called by TransactionCoordinator.
  void commit_transaction(Transaction::ID txn_id, uint64_t commit_scn);
  bool rollback_transaction(Transaction::ID txn_id);

  /**
   * Compact this IMCU (remove deleted rows)
   * @return new compacted IMCU instance
   */
  std::shared_ptr<Imcu> compact();

  /**
   * Check if compaction is required
   */
  /**
    Whether compaction can do anything at all.

    Imcu::compact() returns nullptr unconditionally, and Table::reorganize()
    false, because renumbering surviving rows would break the row-id contract
    the indexes rely on -- see Imcu::compact() for the full reason. While that
    holds, scheduling compaction only costs a walk over every IMCU of every
    table on each maintenance pass to reach a call that cannot succeed.

    This is the one place to flip when an old->new row-id remap exists. The
    consequence of it being false is a real limitation, not an oversight:
    space freed by DELETE and UPDATE is reused within an IMCU but row slots
    are never reclaimed, so a long-running write workload's footprint only
    grows.
  */
  static constexpr bool compaction_supported() { return false; }

  bool needs_compaction() const {
    auto last_compact = m_header.last_compact_time;
    auto now = std::chrono::system_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::minutes>(now - last_compact).count();
    return ((elapsed > 30) &&
            ((m_header.delete_ratio >= SHANNON_HIGH_DELETE_RATIO) ||  // Deletion ratio exceeds 30%
             (m_header.delete_count.load() > SHANNON_LARGE_DELETE_COUNT &&
              m_header.delete_ratio >= SHANNON_MEDIUM_DELETE_RATIO)));  // Or over 10,000 rows deleted with ratio > 20%
  }

  /**
    True when the before-images this IMCU holds can be dropped right now: no
    reader has it pinned, no delta is uncommitted, and every before-image is reclaimable under
    both the Rapid SCN and primary ReadView retention fences.
  */
  bool repopulate_allowed() const;

  /**
    Rewrite this IMCU's base image in place, keeping every row id.

    Each column's CU is rebuilt from the values it currently holds, which drops
    the version chains (one before-image per UPDATE) and recomputes the CU zone
    maps. Row ids, del_mask, the NULL masks and the transaction journal are left
    alone, so nothing renumbers: no index, cursor or snapshot has to be repaid.

    Returns false without changing anything when repopulate_allowed() is false or
    a rebuilt CU could not be allocated. The caller must not hold
    m_mutation_mutex.
  */
  bool repopulate();

  // Status Queries
  inline bool is_full() const {
    const auto status = m_header.status.load(std::memory_order_acquire);
    return m_header.current_rows.load(std::memory_order_acquire) >= m_header.capacity ||
           status == imcu_header_t::READ_ONLY || status == imcu_header_t::COMPACTING ||
           status == imcu_header_t::TOMBSTONE;
  }

  inline bool is_empty() const { return m_header.current_rows.load(std::memory_order_acquire) == 0; }

  // Caller holds mutation_mutex(), so the physical row cannot change.
  bool is_physically_deleted(row_id_t local_row_id) const {
    std::shared_lock lock(m_header_mutex);
    return local_row_id >= get_row_count() ||
           (m_header.del_mask && Utils::Util::bit_array_get(m_header.del_mask.get(), local_row_id));
  }

  // The bitmaps are installed lazily, so a probe has to see the pointer only
  // after its installation is published: take the shared header lock.
  inline bool is_null(uint32 col_idx, row_id_t local_row_id) const {
    std::shared_lock lock(m_header_mutex);
    return is_null_locked(col_idx, local_row_id);
  }

  // Caller holds m_header_mutex.
  inline bool is_null_locked(uint32 col_idx, row_id_t local_row_id) const {
    if (col_idx >= m_header.null_masks.size()) return false;
    const auto &null_mask = m_header.null_masks[col_idx];
    if (!null_mask) return false;
    return Utils::Util::bit_array_get(null_mask.get(), local_row_id);
  }

  inline double get_usage_ratio() const {
    size_t current = m_header.current_rows.load(std::memory_order_acquire);
    if (m_header.capacity == 0) return 0.0;
    return static_cast<double>(current) / m_header.capacity;
  }

  size_t estimate_size() const {
    std::shared_lock lock(m_header_mutex);
    size_t total_size{0};
    // Header size.
    total_size += sizeof(imcu_header_t);
    // delete bit mask.Storage_Index
    if (m_header.del_mask) total_size += m_header.del_mask->size;
    // NULL bit mask.
    for (const auto &null_mask : m_header.null_masks) {
      if (null_mask) total_size += null_mask->size;
    }
    // TrxnJ
    if (m_header.txn_journal) {
      total_size += m_header.txn_journal->get_total_size();
    }
    // all column data size. NOT SECONDARY columns hold a null CU.
    for (const auto &[col_idx, cu] : m_column_units) {
      if (cu) total_size += cu->get_data_size();
    }
    return total_size;
  }

  uint64_t mutation_version() const { return m_version.load(std::memory_order_acquire); }

  inline row_id_t get_start_row() const { return m_header.start_row; }

  inline void new_start_row(row_id_t rowid) { m_header.start_row = rowid; }

  inline row_id_t get_end_row() const { return m_header.end_row; }

  inline size_t get_capacity() const { return m_header.capacity; }

  /** Rows visible to readers. Never includes a slot still being written. */
  inline size_t get_row_count() const { return m_frontier.published(); }

  /**
   * Slots handed out by allocate_row_id(), including one still under
   * construction. Only mutation paths (which hold m_mutation_mutex) and
   * capacity accounting may use this; readers want get_row_count().
   */
  inline size_t get_allocated_rows() const { return m_header.current_rows.load(std::memory_order_acquire); }

  /** Unique identifier within the owning RpdTable (stored in snapshot header). */
  inline uint32 get_imcu_id() const { return m_header.imcu_id; }

  /** Number of CUs (columns) currently registered in this IMCU. */
  inline size_t get_column_count() const { return m_column_units.size(); }

  /** Highest SCN seen by any mutation applied to this IMCU. */
  inline uint64 get_max_scn() const { return m_header.max_scn; }

  /** Re-parent this IMCU after snapshot reconstruction (Field* already patched). */
  inline void set_owner(RpdTable *o) { m_owner_table = o; }

  /**
   * Reconnect the Field* and CHARSET_INFO* for a single CU after snapshot
   * recovery.  These pointers cannot be serialised; callers patch them once
   * the live TABLE is opened with a shared lock.
   *
   * @param col_id   Column index (key into m_column_units).
   * @param f        Pointer to the live Field object.
   * @param cs       Character-set metadata for the column.
   * @return true if the CU was found and patched; false if col_id not present.
   */
  bool reconstruct_cu_field(uint32 col_id, Field *f, const CHARSET_INFO *cs) {
    auto it = m_column_units.find(col_id);
    if (it == m_column_units.end() || !it->second) return false;
    it->second->reconstruct_field_metadata(f, cs);
    return true;
  }

  /**
   * Local dictionary backing this IMCU's CU for @p col_id, or nullptr when the
   * column is not dictionary-encoded.  Used to report
   * performance_schema.rpd_columns.DICT_SIZE_BYTES.
   */
  inline const Compress::Dictionary *get_column_dictionary(uint32 col_id) const {
    auto it = m_column_units.find(col_id);
    if (it == m_column_units.end() || !it->second) return nullptr;
    return it->second->dictionary();
  }

  inline double get_delete_ratio() const { return m_header.delete_ratio; }

  inline TransactionJournal *get_transaction_journal() const { return m_header.txn_journal.get(); }

  inline StorageIndex *get_storage_index() const { return m_header.storage_index.get(); }

  inline std::vector<std::unique_ptr<bit_array_t>> &get_null_masks() { return m_header.null_masks; }

  inline const std::vector<std::unique_ptr<bit_array_t>> &get_null_masks() const { return m_header.null_masks; }

  inline bit_array_t *get_del_mask() const { return m_header.del_mask.get(); }

  inline CU *get_cu(uint32 col_idx) {
    if (col_idx >= m_cu_array.size()) return nullptr;
    return m_cu_array[col_idx];
  }

  inline const CU *get_cu(uint32 col_idx) const {
    if (col_idx >= m_cu_array.size()) return nullptr;
    return m_cu_array[col_idx];
  }

  // Serialization
  /**
   * Serialize to disk
   */
  bool serialize(std::ostream &out) const;
  bool write_visibility_masks(std::ostream &out) const;

  /**
   * Deserialize from disk
   */
  bool deserialize(std::istream &in);

  /**
   * Update IMCU-level statistics
   */
  void update_statistics() { update_storage_index(); }

  /**
    Has anything touched this IMCU since its statistics were last rebuilt?

    Every mutation path marks the storage index dirty -- inserts through
    update()/update_null(), and UPDATE/DELETE/rollback through
    invalidate_pruning() -- and update_storage_index() clears it when it
    finishes, so this is exactly "a rebuild would find something new".
  */
  bool statistics_dirty() const { return m_header.storage_index && m_header.storage_index->is_dirty(); }

  inline void acquire_reader() {
    std::shared_lock lock(m_header_mutex);
    m_active_readers.fetch_add(1, std::memory_order_acq_rel);
  }

  inline void release_reader() { m_active_readers.fetch_sub(1, std::memory_order_acq_rel); }

  inline bool has_active_readers() const { return m_active_readers.load(std::memory_order_acquire) > 0; }

  /**
   * Try to pin an IMCU while it is readable.  READ_ONLY means the IMCU is
   * full (no more appends), not that existing rows become inaccessible: scans
   * and in-place UPDATE/DELETE must continue to work on historical full IMCUs.
   * COMPACTING/TOMBSTONE are the only states that reject a new pin.
   *
   * The post-increment state check closes the TOCTOU window with a future
   * compaction transition: a racing pin is rolled back and the caller retries
   * against the freshly published IMCU.
   */
  inline bool try_acquire_reader() {
    auto readable = [](imcu_header_t::Status status) {
      return status == imcu_header_t::ACTIVE || status == imcu_header_t::READ_ONLY;
    };

    // Serialize pin registration with the last pin check before CU replacement.
    std::shared_lock lock(m_header_mutex);
    if (!readable(m_header.status.load(std::memory_order_acquire))) return false;
    m_active_readers.fetch_add(1, std::memory_order_acq_rel);
    if (!readable(m_header.status.load(std::memory_order_acquire))) {
      m_active_readers.fetch_sub(1, std::memory_order_acq_rel);
      return false;
    }
    return true;
  }

  /**
   * Compensating rollback for a row already written by insert_row() when a
   * later step (index build) fails.  Marks the slot deleted so scans never
   * observe the half-committed row; the slot is reclaimed on the next compact.
   */
  void rollback_inserted_row(row_id_t local_row_id);

 private:
  /**
   * Same as rollback_inserted_row() but does NOT acquire m_mutation_mutex.
   *
   * std::shared_mutex is not recursive: insert_row() already holds a shared
   * lock for the whole mutation, so its internal failure paths MUST call this
   * variant instead of re-entering the shared lock.
   */
  void rollback_inserted_row_locked(row_id_t local_row_id);

  /**
   * The visibility rule both entry points share: bit i of @a visibility_mask
   * answers "is row_at(i) visible to this reader?". Takes m_header_mutex shared.
   *
   * kContiguous lets the chunk gate judge a whole run from one
   * chunk_max_writer() load and one chunk-boundary computation; a gathered row
   * set is judged one row at a time.
   */
  template <bool kContiguous, typename RowAt>
  void check_visibility_impl(Rapid_scan_context *context, size_t count, RowAt row_at,
                             bit_array_t &visibility_mask) const {
    // Read under m_header_mutex: set_tombstone_locked() sets the bit before it
    // bumps the counter, so delete_count == 0 proves no del_mask bit is set.
    std::shared_lock lock(m_header_mutex);
    bit_array_t *tombstones = m_header.del_mask.get();
    const bool any_tombstones = tombstones != nullptr && m_header.delete_count.load(std::memory_order_acquire) != 0;

    // Base image: no journal entry can hide a row from this reader, so the
    // stored slot values are its view and del_mask decides the rest.
    if (journal_ignorable_for(context->m_trx)) {
      if (!any_tombstones) {
        visibility_mask.set();
      } else {
        for (size_t i = 0; i < count; ++i)
          Utils::Util::bit_array_get(tombstones, row_at(i)) ? Utils::Util::bit_array_reset(&visibility_mask, i)
                                                            : Utils::Util::bit_array_set(&visibility_mask, i);
      }
      RAPID_COUNT(query_visibility_base_image_rows_total, count);
      return;
    }

    // The journal holds a delta this reader may not be able to see, but only
    // somewhere: a chunk whose newest writer the ReadView already sees still
    // comes straight out of the base image.
    ::ReadView *view = chunk_gate_view(context->m_trx);
    if (view != nullptr) {
      size_t base_rows{0}, probed_rows{0}, i{0};
      while (i < count) {
        const row_id_t row_id = row_at(i);
        size_t span{1};
        if constexpr (kContiguous) {
          const size_t chunk_end = (static_cast<size_t>(row_id) / SHANNON_BATCH_NUM + 1) * SHANNON_BATCH_NUM;
          span = std::min<size_t>(count - i, chunk_end - static_cast<size_t>(row_id));
        }

        const uint64_t newest_writer = m_header.txn_journal->chunk_max_writer(row_id);
        if (newest_writer == 0 || view->sees(static_cast<trx_id_t>(newest_writer))) {
          for (size_t bit = 0; bit < span; ++bit)
            !any_tombstones || !Utils::Util::bit_array_get(tombstones, row_at(i + bit))
                ? Utils::Util::bit_array_set(&visibility_mask, i + bit)
                : Utils::Util::bit_array_reset(&visibility_mask, i + bit);
          base_rows += span;
        } else {
          for (size_t bit = 0; bit < span; ++bit) {
            const row_id_t current = row_at(i + bit);
            const bool physical_visible = !any_tombstones || !Utils::Util::bit_array_get(tombstones, current);
            const bool visible = m_header.txn_journal->is_row_visible(current, context->m_extra_info.m_trxid,
                                                                      context->m_extra_info.m_scn, physical_visible,
                                                                      context->m_trx, context->m_table_name.c_str());
            visible ? Utils::Util::bit_array_set(&visibility_mask, i + bit)
                    : Utils::Util::bit_array_reset(&visibility_mask, i + bit);
          }
          probed_rows += span;
        }
        i += span;
      }
      RAPID_COUNT(query_visibility_base_image_rows_total, base_rows);
      RAPID_COUNT(query_visibility_per_row_rows_total, probed_rows);
      return;
    }

    RAPID_COUNT(query_visibility_per_row_rows_total, count);
    for (size_t i = 0; i < count; ++i) {
      const row_id_t row_id = row_at(i);
      const bool physical_visible = !any_tombstones || !Utils::Util::bit_array_get(tombstones, row_id);
      const bool visible =
          m_header.txn_journal->is_row_visible(row_id, context->m_extra_info.m_trxid, context->m_extra_info.m_scn,
                                               physical_visible, context->m_trx, context->m_table_name.c_str());
      visible ? Utils::Util::bit_array_set(&visibility_mask, i) : Utils::Util::bit_array_reset(&visibility_mask, i);
    }
  }

  // The reader's ReadView when the journal can be judged chunk by chunk: every
  // entry committed and the reader owns a snapshot. Null means "per row".
  ::ReadView *chunk_gate_view(Transaction *reader_trx) const;

 private:
  /**
  Imcu::scan_range_vectorized - Scan a contiguous range within the IMCU.
  Uses batch SIMD predicate evaluation and batch visibility checking for
  maximum throughput on full / range scans.  Only gather-mode index probes
  (which have inherently non-contiguous row offsets) go through the
  per-row scan_rows_vectorized path.
  */
  template <typename CallBack, typename Batch>
  size_t scan_range_vectorized(Rapid_scan_context *context, size_t start_offset, size_t limit,
                               const std::vector<std::unique_ptr<Predicate>> &predicates,
                               const std::vector<uint32> &projection, CallBack &&callback, size_t max_emitted,
                               Batch &batch) {
    size_t num_rows = get_row_count();
    if (start_offset >= num_rows) return 0;

    size_t end = start_offset + std::min(limit, num_rows - start_offset);
    // Same working set as scan_rows_vectorized(): it lives on the context so a
    // repeated scan does not rebuild it.
    const size_t proj_size = projection.size();
    context->row_buffer.assign(proj_size, nullptr);
    context->visible_cells.resize(proj_size);
    context->proj_cus.resize(proj_size);
    context->proj_null_masks.resize(proj_size);
    std::vector<const uchar *> &row_buffer = context->row_buffer;
    std::vector<VisibleCell> &visible_cells = context->visible_cells;
    size_t scanned{0};
    size_t emitted{0};
    if (max_emitted == 0) return 0;

    std::vector<CU *> &proj_cus = context->proj_cus;
    std::vector<bit_array_t *> &proj_null_masks = context->proj_null_masks;

    // A packed column is decoded one batch at a time into scratch, so a scan
    // pays one tight loop per batch instead of a cell per row.
    std::vector<std::vector<uchar>> &packed_scratch = context->packed_scratch;
    std::vector<size_t> &packed_widths = context->packed_widths;
    packed_scratch.resize(proj_size);
    packed_widths.assign(proj_size, 0);

    for (size_t chunk_start = start_offset; chunk_start < end; chunk_start += SHANNON_BATCH_NUM) {
      std::shared_lock mutation_lock(m_mutation_mutex);
      // UPDATE may unpack a CU between batches. Inspect its encoding only
      // inside the same read critical section as the decode and callback.
      bool any_packed{false};
      for (size_t j = 0; j < proj_size; ++j) {
        const uint32 col = projection[j];
        proj_cus[j] = get_cu(col);
        proj_null_masks[j] = col < m_header.null_masks.size() ? m_header.null_masks[col].get() : nullptr;
        packed_widths[j] = proj_cus[j] && proj_cus[j]->is_bitpacked() ? proj_cus[j]->get_normalized_length() : 0;
        any_packed = any_packed || packed_widths[j] != 0;
      }
      size_t batch_size = std::min<size_t>(SHANNON_BATCH_NUM, end - chunk_start);

      const auto visibility_state = scan_visibility_state(context->m_trx, batch_size);
      const bool base_image = visibility_state.base_image;
      bit_array_t *predicate_mask_ptr{nullptr};
      bool all_pass{false};
      if (visibility_state.fully_visible && predicates.empty()) {
        // Whole-chunk pass with no filter and nothing hidden: skip both masks.
        all_pass = true;
      } else {
        bit_array_t &predicate_mask = Rapid_scan_context::reuse_mask(context->predicate_mask, batch_size);
        if (predicates.empty()) {
          bit_array_t &visibility_mask = Rapid_scan_context::reuse_mask(context->visibility_mask, batch_size);
          check_visibility_batch(context, chunk_start, batch_size, visibility_mask);
          const size_t byte_count = (batch_size + 7) / 8;
          std::memcpy(predicate_mask.data, visibility_mask.data, byte_count);
        } else if (visibility_state.fully_visible) {
          evaluate_predicates_vectorized(context, predicates, chunk_start, batch_size, predicate_mask);
        } else {
          bit_array_t &visibility_mask = Rapid_scan_context::reuse_mask(context->visibility_mask, batch_size);
          check_visibility_batch(context, chunk_start, batch_size, visibility_mask);
          evaluate_predicates_vectorized(context, predicates, chunk_start, batch_size, predicate_mask);
          predicate_mask.and_with(visibility_mask);
        }
        if (predicate_mask.is_all_false()) {
          scanned += batch_size;
          continue;
        }
        all_pass = predicate_mask.is_all_true();
        predicate_mask_ptr = &predicate_mask;
      }

      if (any_packed) {
        for (size_t j = 0; j < proj_size; ++j) {
          if (packed_widths[j] == 0) continue;
          packed_scratch[j].resize(batch_size * packed_widths[j]);
          if (!proj_cus[j]->decode_packed_range(chunk_start, batch_size, packed_scratch[j].data(), packed_widths[j]))
            packed_widths[j] = 0;  // out of the stream: fall back per row
          else
            RAPID_COUNT(query_bitpacked_unpack_rows_total, batch_size);
        }
      }

      if constexpr (!std::is_same_v<Batch, std::nullptr_t>) {
        // Stop at the last emitted row when the output fills mid-chunk. The
        // next read must resume at the following physical row, even with holes.
        size_t quota = max_emitted - emitted;
        if (context->limit > 0) {
          if (context->rows_returned >= context->limit) return scanned;
          quota = std::min(quota, context->limit - context->rows_returned);
        }
        uint16_t offsets[SHANNON_BATCH_NUM];
        static_assert(SHANNON_BATCH_NUM <= UINT16_MAX);
        size_t count = std::min(batch_size, quota);
        size_t consumed = count;
        if (!all_pass) {
          count = consumed = 0;
          while (consumed < batch_size && count < quota) {
            if (Utils::Util::bit_array_get_fast(predicate_mask_ptr->data, consumed))
              offsets[count++] = static_cast<uint16_t>(consumed);
            ++consumed;
          }
        }
        if (batch(chunk_start, all_pass ? nullptr : offsets, count)) {
          emitted += count;
          context->rows_returned += count;
          scanned += consumed;
          if (count == quota) return scanned;
          continue;
        }
      }

      for (size_t i = 0; i < batch_size; ++i) {
        if (!all_pass && !Utils::Util::bit_array_get_fast(predicate_mask_ptr->data, i)) continue;

        const row_id_t local_row_id = chunk_start + i;
        for (size_t j = 0; j < proj_size; ++j) {
          CU *cu = proj_cus[j];
          const bool current_is_null =
              proj_null_masks[j] && Utils::Util::bit_array_get(proj_null_masks[j], local_row_id);

          const size_t packed_width = packed_widths[j];
          if (packed_width != 0) {
            row_buffer[j] = current_is_null ? nullptr : packed_scratch[j].data() + i * packed_width;
            continue;
          }

          row_buffer[j] = cu ? ((base_image && !cu->is_bitpacked())
                                    ? (current_is_null ? nullptr : cu->get_data_address(local_row_id))
                                    : cu->visible_scan_slot(local_row_id, current_is_null, context, visible_cells[j]))
                             : nullptr;
        }

        const row_id_t global_row_id = m_header.start_row + local_row_id;
        callback(global_row_id, row_buffer);
        ++emitted;
        context->rows_returned++;
        if (emitted >= max_emitted || (context->limit > 0 && context->rows_returned >= context->limit))
          return scanned + i + 1;
      }
      // Only a fully walked chunk advances the counter in bulk.
      scanned += batch_size;
    }

    return scanned;
  }

  /**
   * Allocate a local row ID
   */
  inline row_id_t allocate_row_id() {
    size_t current = m_header.current_rows.fetch_add(1, std::memory_order_relaxed);

    if (current >= m_header.capacity) {
      m_header.current_rows.fetch_sub(1, std::memory_order_relaxed);
      m_header.status.store(imcu_header_t::READ_ONLY);
      return INVALID_ROW_ID;
    }

    return static_cast<row_id_t>(current);
  }

  /**
   * Increment the internal version counter
   */
  inline void increment_version() { m_version.fetch_add(1, std::memory_order_release); }

  /**
   * Entry point: evaluate a list of top-level predicates over a contiguous
   * row range [start_row, start_row + num_rows).
   *
   * Semantics: predicates in the list are an implicit AND.  Each top-level
   * predicate is evaluated into a temporary mask and intersected into `result`.
   */
  void evaluate_predicates_vectorized(Rapid_scan_context *context,
                                      const std::vector<std::unique_ptr<Predicate>> &predicates, row_id_t start_row,
                                      size_t num_rows, bit_array_t &result);

  /**
   * Discrete version of evaluate_predicates_vectorized — row_ids given
   * explicitly instead of [start_row, start_row+num_rows).
   */
  void evaluate_predicates_for_rows(Rapid_scan_context *context,
                                    const std::vector<std::unique_ptr<Predicate>> &predicates,
                                    const std::vector<row_id_t> &row_ids, bit_array_t &result);

  void evaluate_simple_predicate_vectorized(Rapid_scan_context *context, const Simple_Predicate *pred,
                                            row_id_t start_row, size_t num_rows, bit_array_t &result);

  void evaluate_compound_predicate_vectorized(Rapid_scan_context *context, const Compound_Predicate *pred,
                                              row_id_t start_row, size_t num_rows, bit_array_t &result);

  /**
   * SQL three-valued evaluation of a predicate tree for a single row.
   * Used by the NOT branch of evaluate_compound_predicate_vectorized, where a
   * plain bit inversion would incorrectly turn UNKNOWN into TRUE.
   */
  TruthValue evaluate_predicate_truth_at_row(Rapid_scan_context *context, const Predicate *pred,
                                             row_id_t local_row_id) const;

 private:
  /**
   * Fold a predicate list into @a result as a conjunction (the top-level WHERE
   * list, or an AND node) or a disjunction (an OR node). Null entries are
   * skipped. Short-circuits once a conjunction can no longer pass a row or a
   * disjunction already passes every row.
   */
  void evaluate_predicate_list(Rapid_scan_context *context, const std::vector<std::unique_ptr<Predicate>> &preds,
                               row_id_t start_row, size_t num_rows, bool conjunction, bit_array_t &result);

  // Memory Management
  std::shared_ptr<Utils::MemoryPool> m_memory_pool;

  // IMCU-level read/write lock (protects header)
  mutable std::shared_mutex m_header_mutex;
  imcu_header_t m_header;

  // DML/checkpoint writer barrier (exclusive for both DML and checkpoint).
  mutable std::shared_mutex m_mutation_mutex;

  // key: column_id, value: CU
  std::unordered_map<uint32, std::unique_ptr<CU>> m_column_units;

  // Ordered CU index (for efficient batch operations)
  std::vector<CU *> m_cu_array;

  // CU creation mutex (prevents duplicate creation)
  std::mutex m_cu_creation_mutex;

  // Optimistic concurrency version counter
  std::atomic<uint64> m_version{0};

  alignas(64) std::atomic<uint32_t> m_active_readers{0};

  // Keep the reader-visible prefix separate from the reservation cursor.
  alignas(64) PublishFrontier m_frontier;

  // Back Reference. Null for a default-constructed IMCU (cold start, no table).
  RpdTable *m_owner_table{nullptr};
};

/**
 * Extract range predicates from WHERE condition
 * Estimate IMCU skip ratio based on column statistics (min/max/histogram)
 * Estimate row-level selectivity
 */
class ImcuPruningAnalyzer {
 public:
  explicit ImcuPruningAnalyzer(RpdTable *rpd_table) : m_rpd_table(rpd_table) {}

  /**
   * @param condition WHERE condition
   * @return Skip ratio [0.0, 1.0]
   */
  double estimate_skip_ratio(Item *condition);

  /**
   *@param condition WHERE condition
   * @return Selectivity [0.0, 1.0]
   */
  double estimate_row_selectivity(Item *condition);

 private:
  struct RangeCondition {
    uint32_t col_idx{0};                                        // Column index
    double lower_bound{std::numeric_limits<double>::lowest()};  // Lower bound
    double upper_bound{std::numeric_limits<double>::max()};     // Upper bound
    bool lower_inclusive{true};                                 // Whether lower bound is inclusive
    bool upper_inclusive{true};                                 // Whether upper bound is inclusive
    bool is_equality{false};                                    // Whether it's an equality query
    double equality_value{0.0};                                 // Value for equality query

    enum_field_types col_type{MYSQL_TYPE_NULL};  // Column type

    // String range (for string types)
    std::string str_lower;
    std::string str_upper;
    bool is_string_range{false};
  };

  void extract_range_conditions(Item *item, std::vector<RangeCondition> &out);
  bool extract_simple_range(Item_func *func, RangeCondition &range);
  bool extract_between_range(Item_func_between *between, RangeCondition &range);

  /**
  Extract range from IN (col IN (v1, v2, v3))
  Convert to [min(v1,v2,v3), max(v1,v2,v3)]
  */
  bool extract_in_range(Item_func_in *in_func, RangeCondition &range);
  bool extract_null_range(Item_func *func, RangeCondition &range);

  /**
   * @param col_stats Column statistics (including histogram)
   * @param rc Range condition
   * @param total_imcus Total number of IMCUs
   * @return Number of skippable IMCUs
   */
  size_t estimate_skippable_imcus(const ColumnStatistics *col_stats, const RangeCondition &rc, size_t total_imcus);
  size_t estimate_skippable_imcus_from_minmax(double global_min, double global_max, const RangeCondition &rc,
                                              size_t total_imcus);

  size_t estimate_skippable_imcus_from_zone_maps(const RangeCondition &rc, size_t total_imcus);
  double estimate_row_selectivity_from_range(const ColumnStatistics *col_stats, const RangeCondition &rc);

  bool extract_numeric_value(Item *item, double *value);
  bool extract_string_value(Item *item, std::string *value);
  bool get_column_index(Item *item, uint32_t *col_idx, enum_field_types *col_type);
  bool has_overlap(double min1, double max1, double min2, double max2);
  double calculate_overlap_ratio(double min1, double max1, double min2, double max2);
  RpdTable *m_rpd_table;
};
}  // namespace Imcs
}  // namespace ShannonBase
#endif  //__SHANNONBASE_IMCU_H__
