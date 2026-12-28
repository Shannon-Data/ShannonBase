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
#ifndef __SHANNONBASE_TABLE_VIEW_H__
#define __SHANNONBASE_TABLE_VIEW_H__

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "storage/rapid_engine/include/rapid_types.h"

#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/imcs/index/iterator.h"

#include "storage/rapid_engine/imcs/row0row.h"
#include "storage/rapid_engine/utils/concurrent.h"  //asio
#include "storage/rapid_engine/utils/cpu.h"         //SimpleRatioAdjuster
class TABLE;
class key_range;

namespace ShannonBase {
class Rapid_context;
class Rapid_load_context;
namespace Executor {
struct IndexProbeWindow;
namespace detail {
class VectorizedLookup;
}  // namespace detail
}  // namespace Executor
class Rapid_scan_context;

namespace Imcs {
class Imcs;
class Cu;
class CU;
class Imcu;
class RapidTable;
class RpdTable;
class RowBuffer;
struct Row_Result;
class Predicate;

class RapidCursor;

struct RecieverBase {
  inline void on_batch_begin() {}

  inline void on_batch_end() {}

  inline bool accept_more() const { return true; }
};

// A null projection means chunks are already in projection order (parallel scan).
bool AppendScanColumns(Rapid_scan_context &context, size_t start, const uint16_t *offsets, size_t count,
                       std::pmr::vector<Executor::ColumnChunk> &chunks, const std::vector<uint32_t> *projection);

struct ColumnChunkRecv : RecieverBase {
  // Defined in table0view.cpp: the constructor resolves each projected
  // column's storage width once, which needs a complete RapidCursor.
  ColumnChunkRecv(RapidCursor *c, const std::vector<uint32_t> &proj, std::pmr::vector<Executor::ColumnChunk> &ch,
                  std::vector<row_id_t> &ids, size_t &cnt);

  RapidCursor *cursor{nullptr};
  const std::vector<uint32_t> &projection_cols;
  std::pmr::vector<Executor::ColumnChunk> &chunks;
  std::vector<row_id_t> &row_ids;
  size_t &read_cnt;
  // Scratch buffers owned by the cursor, reused across point lookups.
  std::vector<size_t> &projection_lengths;
  /// A row could not be stored: the scan must fail, never silently drop it.
  bool append_failed{false};

  // Projected columns whose chunk asked for a reduction instead of values. They
  // are left out of the scan projection and reduced straight from the codes.
  std::vector<uint32_t> &reduced_cols;
  // projection_cols minus reduced_cols, in the order the scan returns data.
  std::vector<uint32_t> &effective_proj;
  std::vector<size_t> &effective_lengths;

  // CUs of reduced_cols for the IMCU the current row belongs to. Rows arrive in
  // IMCU order, so this is refreshed once per IMCU, not once per row.
  std::vector<CU *> &reduced_cus;
  row_id_t cached_begin{0};
  row_id_t cached_end{0};
  bool cache_valid{false};
  // IMCU owning the current row, cached across the varlen columns of a row.
  Imcu *cached_row_imcu{nullptr};
  row_id_t cached_row_begin{0};
  row_id_t cached_row_end{0};

  /// Number of rows actually materialised into chunks (≤ rows examined).
  size_t rows_received() const { return read_cnt; }

  inline bool accept_more() const { return !append_failed; }

  /** True when this batch can be answered as a reduction for every column. */
  bool can_reduction() const { return !reduced_cols.empty(); }

  /** Give up reducing `col`; the caller re-runs finalize_projection(). */
  void drop_reduction(uint32_t col);

  /** Give up on every reduction (a source that cannot reduce still fills values). */
  void disable_reductions() {
    reduced_cols.clear();
    for (auto &chunk : chunks) chunk.set_reduce_mask(0);
    finalize_projection();
  }

  /** Set when a row could not be reduced although the batch asked for it. */
  bool reduction_gap{false};

  /** Rebuild effective_proj/effective_lengths from the current reduced set. */
  void finalize_projection();

  void on_batch_begin() {
    read_cnt = 0;
    append_failed = false;
    row_ids.clear();
    cache_valid = false;
    cached_row_imcu = nullptr;
  }

  bool on_batch(row_id_t base, size_t start, const uint16_t *offsets, size_t count);
  void on_row(row_id_t rowid, const std::vector<const uchar *> &row_data);
};

class RapidCursor : public MemoryObject {
  friend struct ColumnChunkRecv;
  friend class Executor::detail::VectorizedLookup;

 public:
  // Cursor state is thread-confined: a single consumer owns the cursor at any
  // time.  The few atomic members are for cheap cross-checks / counters, not
  // a general thread-safety guarantee.
  struct SHANNON_ALIGNAS CursorState {
    size_t curr_imcu_idx{0};
    size_t curr_imcu_offset{0};
    std::atomic<size_t> curr_row_idx{0};
    std::atomic<bool> exhausted{false};

    size_t batch_size{0};    ///< #rows in the current batch
    size_t row_in_batch{0};  ///< index of the next row to serve

    inline bool is_exhausted() const noexcept { return row_in_batch >= batch_size; }

    inline void commit_batch(size_t n) noexcept {
      batch_size = n;
      row_in_batch = 0;
    }

    inline void advance_row() noexcept { ++row_in_batch; }

    // Link to the cursor's columnar buffers.  Called once by init_col_chunks().
    inline void bind(std::pmr::vector<Executor::ColumnChunk> *chunks, std::vector<row_id_t> *ids) noexcept {
      m_col_chunks = chunks;
      m_row_ids = ids;
    }

    void reset() noexcept {
      curr_imcu_idx = 0;
      curr_imcu_offset = 0;
      curr_row_idx.store(0, std::memory_order_release);
      exhausted.store(false, std::memory_order_release);
      invalidate_batch();
    }

    // Jump to an arbitrary row_id (index scan / rnd_pos).
    void seek(row_id_t row_id, size_t rows_per_imcu) noexcept {
      curr_row_idx.store(row_id, std::memory_order_release);
      curr_imcu_idx = row_id / rows_per_imcu;
      curr_imcu_offset = row_id % rows_per_imcu;
      exhausted.store(false, std::memory_order_release);
      invalidate_batch();
    }

   private:
    void invalidate_batch() noexcept {
      batch_size = 0;
      row_in_batch = 0;
      if (m_col_chunks) {
        for (auto &chunk : *m_col_chunks) chunk.clear();
      }
      if (m_row_ids) m_row_ids->clear();
    }

    std::pmr::vector<Executor::ColumnChunk> *m_col_chunks{nullptr};
    std::vector<row_id_t> *m_row_ids{nullptr};
  };

  RapidCursor(TABLE *source_table, RpdTable *rpd);

  virtual ~RapidCursor() {
    // RAII safety net for cursor-local scan state and IMCU reader pins. SQL
    // snapshot lifetime is not owned by a cursor.
    if (m_inited.load(std::memory_order_acquire)) end();
  }

  // gets its active rapid table.
  inline RpdTable *table() const { return m_rpd_table; }

  // the parent table of partitions.
  inline RpdTable *table_source() const { return m_src_rpd_table; }

  // Point the cursor at another Rapid table, in practice a partition
  // sub-table. The shared_ptr is held for as long as the cursor references it:
  // a partition can be dropped by its PartTable (unload, or a load rebuilding
  // it) while a scan is still walking it.
  void active_table(std::shared_ptr<ShannonBase::Imcs::RpdTable> rpd_table);

  inline TABLE *source() const { return m_data_source; }

  int open();
  int close();
  // Bind the scan to the THD's primary transaction/ReadView, build buffers and
  // reset cursor-local scan state.
  int init();
  // Release cursor-local scan state and IMCU reader pins only.
  int end();
  // Rewind scan position without touching transaction (LATERAL re-scan).
  void reset_scan();

  // to the next rows.
  int next(uchar *buf);
  boost::asio::awaitable<int> next_async(uchar *buf);

  /**
   * CU of `col` in the IMCU that owns `global_rowid`, when that CU still holds
   * the column bit-packed. nullptr when the column is absent or unpacked, so a
   * caller can fall back to reading values.
   */
  CU *reduce_column_cu(uint32 col, row_id_t global_rowid) const;

  /** True when every IMCU from `from_imcu` on holds `col` bit-packed. */
  bool column_packed_from(uint32 col, size_t from_imcu) const;

  size_t rows_per_imcu() const;

  // read the data in data in batch mode. Vectorised / batch scan
  int next(size_t batch_size, std::pmr::vector<ShannonBase::Executor::ColumnChunk> &data, size_t &read_cnt,
           const std::vector<std::unique_ptr<Predicate>> *join_range = nullptr);

  // Gathers the deferred columns for the surviving rows; run before the next read.
  int complete_projection(std::pmr::vector<Executor::ColumnChunk> &chunks, const std::pmr::vector<uint32_t> &selection);
  std::unique_ptr<Executor::Parallel::ParallelSource> create_parallel_source(ResMgmt::BoundedMemoryResource *memory,
                                                                             const std::pmr::vector<Field *> &fields,
                                                                             bool index_reverse = false);

  // Random-access / position
  int rnd_pos(uchar *buff, uchar *pos);
  row_id_t position(const unsigned char *record);

  // get the data pos.
  row_id_t find(uchar *buf);

  // Index scan
  int index_init(uint keynr, bool sorted);
  int index_end();
  int index_read(uchar *buf, const uchar *key, uint key_len, ha_rkey_function find_flag);
  int index_seek(const uchar *key, uint key_len, bool reverse);
  int position_index(const uchar *key, uint key_len, ha_rkey_function find_flag, bool *reverse);
  int index_next(uchar *buf);
  int index_prev(uchar *buf);

  // Batched counterpart of index_next()/index_prev(). fill_index_batch()
  // already materialises a whole vectorised batch in key order; this hands
  // that batch to the caller instead of draining it one row at a time.
  int index_next_batch(size_t batch_size, std::pmr::vector<ShannonBase::Executor::ColumnChunk> &data, size_t &read_cnt,
                       bool reverse, bool append = false, Executor::IndexProbeWindow *probes = nullptr);
  bool index_exhausted() const { return m_index_exhausted; }

  // Preserve the start key_range metadata until handler::read_range_first()
  // reaches index_read_map()/index_read(). The key bytes themselves remain
  // handler-owned and are consumed synchronously.
  void set_start_range(const key_range *start_range);

  // Deep-copy the handler-owned end key. The copy contains exactly the backing
  // key-image bytes MySQL key_cmp()/Field::key_cmp() may inspect: complete
  // fixed-width parts and compact length-prefixed variable-width final parts.
  void set_end_range(const key_range *end_range);

  inline void set_scan_predicates(std::unique_ptr<Predicate> pred) {
    m_scan_predicates.clear();
    if (pred) m_scan_predicates.push_back(std::move(pred));
  }

  inline void set_projection_columns(const std::vector<uint32_t> &cols) {
    m_projection_columns = cols;
    // ha_rnd_init() builds the cursor-owned chunks before the iterator supplies
    // its explicit projection. Rebuild them so row and batch scan paths use the
    // same read_set U projection contract as projection_columns().
    init_col_chunks();
    m_proj_cols_dirty = true;
  }

  // SQL:  SELECT … LIMIT <limit> OFFSET <offset>
  inline void set_scan_limit(ha_rows limit, ha_rows offset) {
    m_scan_limit = limit;
    m_scan_offset = offset;
  }

  inline void set_storage_index(bool use_storage_index) { m_use_storage_index = use_storage_index; }

  inline void set_active_index(int8_t aci) { m_active_index = aci; }

 private:
  struct IteratorDeleter {
    void operator()(Index::Iterator *p) const {
      delete p;  // Now safe because of virtual destructor
    }
  };

  // Returns the cached projection column list (read_set ∪ m_projection_columns).
  // Rebuilt lazily when m_proj_cols_dirty is true.
  // Returned by reference: every gather-mode scan asks for it, and a point
  // lookup cannot afford to copy the list per row.
  const std::vector<uint32_t> &projection_columns() const;

  // Populate one MySQL row from the current position in m_col_chunks.
  // row_idx is the row offset within the current batch.
  int populate_row_from_chunks(size_t row_idx);

  // Resolve BLOB / TEXT data from a VarlenReference stored in a ColumnChunk
  // slot.  Returns {data_ptr, data_len}; data_ptr may be nullptr.  The payload
  // is copied out of the Varlen pool so its lifetime is not tied to the pool's
  // internal buffer.
  std::pair<const uchar *, size_t> resolve_blob_from_chunk(uint32_t col_idx, size_t row_in_batch);

 public:
  const std::vector<row_id_t> &last_batch_row_ids() const { return m_batch_row_ids; }

  inline void set_last_returned_rowid(row_id_t rid) { m_last_returned_rowid = rid; }

 private:
  // (Re)initialise m_col_chunks based on the current table read_set.
  // Must be called after init() has set up m_data_source and m_rpd_table.
  void init_col_chunks();

  int locate(row_id_t start_row_id);

  template <typename Reciever>
  size_t scan_batch_internal(size_t batch_size, const std::vector<uint32_t> &projection_cols, Reciever &sink,
                             const std::vector<std::unique_ptr<Predicate>> *join_range = nullptr);
  void switch_scan_imcus(RpdTable *new_table);
  bool bind_active_index_iterator();
  void reset_index_runtime_state(bool clear_active_index);
  void clear_start_range();
  void clear_end_range();
  std::vector<uint32_t> index_projection(const std::vector<uint32_t> &projection) const;
  bool visible_index_key_matches(Imcu *imcu, const std::vector<uint32_t> &projection,
                                 const std::vector<const uchar *> &cells, const uchar *key, size_t key_length);

  int index_batch(bool reverse, size_t max_rows = std::numeric_limits<size_t>::max(),
                  const std::vector<uint32_t> *proj_override = nullptr,
                  std::pmr::vector<Executor::ColumnChunk> *target = nullptr,
                  Executor::IndexProbeWindow *probes = nullptr);
  // Pull candidate windows until one holds a surviving row or the ART is
  // exhausted. A window whose candidates are all invisible is not EOF.
  int index_row_impl(bool reverse);
  // Candidate window of the row-at-a-time index path, and the ceiling of the batch
  // path, which otherwise honours the caller's batch size.
  static constexpr size_t kIndexScanBatch{512};
  static constexpr size_t kIndexScanMaxBatch{4096};

  int index_row(bool reverse);

 private:
  std::atomic<bool> m_inited{false};
  TABLE *m_data_source{nullptr};
  RpdTable *m_rpd_table{nullptr};      ///< active partition (or full table)
  RpdTable *m_src_rpd_table{nullptr};  ///< root/parent table
  std::shared_ptr<ShannonBase::Imcs::RpdTable> m_active_partition_guard;
  std::vector<std::shared_ptr<Imcu>> m_scan_imcus;

  std::unique_ptr<Rapid_scan_context> m_scan_context{nullptr};

  CursorState m_scan_state;

  std::pmr::vector<ShannonBase::Executor::ColumnChunk> m_col_chunks;  ///< one per field
  std::vector<row_id_t> m_batch_row_ids;                              ///< parallel row-id array

  /// Scratch buffer used to copy BLOB/TEXT payloads out of the Varlen pool.
  std::vector<uchar> m_blob_scratch;

  /// Reused decode scratch for compressed dictionary values in ColumnChunkRecv.
  std::string m_recv_varlen_scratch;

  /// Single-element row list reused by the one-row gather paths.
  std::vector<uint32_t> m_single_row_offset{0};

  // Reused by ColumnChunkRecv and index_batch so point lookups stay allocation-free.
  std::vector<size_t> m_recv_projection_lengths;
  std::vector<uint32_t> m_recv_reduced_cols;
  std::vector<uint32_t> m_recv_effective_proj;
  std::vector<size_t> m_recv_effective_lengths;
  std::vector<CU *> m_recv_reduced_cus;
  std::vector<uint32_t> m_run_offsets;
  std::vector<std::vector<uchar>> m_run_keys;

  // Read by position(const uchar*) for rnd_pos() support.
  row_id_t m_last_returned_rowid{INVALID_ROW_ID};

  ha_rows m_scan_limit{HA_POS_ERROR};
  ha_rows m_scan_offset{0};
  ha_rows m_rows_skipped{0};   ///< qualifying rows discarded so far (OFFSET)
  ha_rows m_rows_returned{0};  ///< qualifying rows returned so far  (LIMIT)

  std::vector<uint32_t> m_projection_columns;       ///< explicit override (may be empty)
  mutable std::vector<uint32_t> m_proj_cols_cache;  ///< computed: read_set ∪ m_projection_columns
  mutable bool m_proj_cols_dirty{true};             ///< true → rebuild on next access

  std::unique_ptr<Index::Iterator, IteratorDeleter> m_index_iter;
  int8_t m_active_index{MAX_KEY};
  // Set once the bound ART iterator has reported "no more candidates"; keeps
  // index_next()/index_prev() from re-probing an exhausted iterator after the
  // final prefetch window drained.
  bool m_index_exhausted{false};
  // index_read() positions the ART iterator; a batched ordered scan has no
  // key to read from, so it positions itself at whichever end it starts from
  // on first use. This says that has happened.
  bool m_index_scan_started{false};
  // Canonical Rapid ART keys. Their length is independent of MySQL's packed
  // handler key length because collation weights/framing may expand the key.
  std::vector<uchar> m_key;

  uint m_start_range_length{0};
  uint64_t m_start_range_keypart_map{0};
  ha_rkey_function m_start_range_flag{};
  bool m_has_start_range{false};

  std::vector<uchar> m_end_range_key;
  uint m_end_range_length{0};
  uint m_end_range_storage_length{0};
  uint64_t m_end_range_keypart_map{0};
  ha_rkey_function m_end_range_flag{};
  bool m_has_end_range{false};
  bool m_end_range_key_complete{false};
  std::vector<uchar> m_end_key;

  mutable std::mutex m_predicate_mutex;
  std::vector<std::unique_ptr<Predicate>> m_scan_predicates;
  bool m_use_storage_index{false};

  std::atomic<uint64_t> m_total_rows_scanned{0};
  std::atomic<uint64_t> m_batch_fetch_count{0};
};
}  // namespace Imcs
}  // namespace ShannonBase
#endif  //__SHANNONBASE_TABLE_VIEW_H__
