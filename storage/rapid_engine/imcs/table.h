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

   The fundmental code for imcs. Rapid Table.
*/
#ifndef __SHANNONBASE_RAPID_TABLE_H__
#define __SHANNONBASE_RAPID_TABLE_H__
#include <atomic>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "my_inttypes.h"

#include "storage/rapid_engine/include/rapid_types.h"

#include "storage/rapid_engine/imcs/cu.h"
#include "storage/rapid_engine/imcs/imcu.h"
#include "storage/rapid_engine/imcs/index/index.h"
#include "storage/rapid_engine/imcs/index/key_codec.h"
#include "storage/rapid_engine/imcs/table0meta.h"
#include "storage/rapid_engine/trx/transaction.h"
#include "storage/rapid_engine/utils/decimal_native.h"

class TABLE;
class Field;

namespace ShannonBase {
class Rapid_context;
class Rapid_load_context;
class Rapid_scan_context;

namespace Imcs {
class TablePersistenceManager;

/**
 * Compiled Rapid ART key-part layout.
 *
 * MySQL KEY_INFO/KEY_PART_INFO is consumed once while the Rapid table metadata
 * is built. Query execution uses only this immutable descriptor.
 *
 * source_field points at RpdTable's MEM_ROOT-owned Field clone, not at the
 * handler TABLE's transient Field instance.
 */
struct ArtKeyPartDescriptor {
  uint32 field_index{0};
  Field *source_field{nullptr};

  // Layout inside the packed MySQL handler/range key image.
  uint mysql_key_offset{0};
  uint store_length{0};
  uint payload_length{0};

  // Immutable codec plan compiled once from KEY_PART_INFO. Runtime locking does
  // not belong here: several indexes may reference the same stable Field clone.
  Index::ArtKeyPartCodec codec{Index::ArtKeyPartCodec::KEY_IMAGE};
  size_t encoded_capacity{0};
  uint32 prefix_characters{0};

  // Field::type()/is_unsigned() are virtual and the key codec runs once per
  // lookup. Resolve them with the rest of the plan instead.
  enum_field_types field_type{MYSQL_TYPE_NULL};
  bool is_unsigned{false};

  bool nullable{false};
  bool variable_length{false};
  bool descending{false};
};

/**
 * Compiled descriptor for one MySQL KEY backed by one physical Rapid ART.
 *
 * Every descriptor is safe for exact equality lookup. mode == ORDERED means the
 * same physical bytes are additionally certified for MySQL range/order access.
 */
struct ArtIndexDescriptor {
  std::string key_name;
  uint key_length{0};
  size_t max_art_key_length{0};
  bool db_low_byte_first{false};
  Index::ArtKeyMode mode{Index::ArtKeyMode::EXACT};
  std::vector<ArtKeyPartDescriptor> parts;

  bool supports_ordered_access() const noexcept { return mode == Index::ArtKeyMode::ORDERED; }
};

/**
 * @class RapidTable
 * @brief Abstract base class representing a Rapid in-memory table.
 *
 * Table (RapidTable)
 * └─IMCU(stored in row format logically)
 * └── CU (Column Unit) - One CU per field
 *       ├── Cu_header: Column metadata (statistics, dictionary, encoding type)
 *       └── Chunks[] - Column data chunks (each chunk contains SHANNON_ROWS_IN_CHUNK rows)
 *             ├── Chunk_header
 *             │     ├── m_null_mask: NULL bitmap
 *             │     ├── m_del_mask: Deletion bitmap
 *             │     ├── m_smu: Version management unit
 *             │     └── m_prows: Physical row count
 *             └── ChunkMemoryManager: Actual data storage
 * This class defines the fundamental interface for all Rapid table types, including
 * normal tables (`Table`) and partitioned tables (`PartTable`). It provides APIs for
 * data manipulation (insert, update, delete), index management, metadata access, and
 * transactional rollback integration.
 *
 * Each implementation manages:
 *   - Columnar memory (Cu) layout and lifecycle.
 *   - Index structures (Rapid Indexes).
 *   - Row ID management and statistics tracking.
 *
 * Thread-safety:
 *   - Column and index containers are guarded by shared_mutex.
 *   - Access counters use atomic operations.
 */
class RpdTable : public MemoryObject {
 public:
  /**
   * @brief Rapid table type (normal or partitioned).
   */
  enum class TYPE : uint8 { UNKONWN = 0, NORAMAL, PARTTABLE };

  /** @brief cotor. */
  RpdTable(const TABLE *&mysql_table, const TableConfig &config);

  /** @brief decotor. */
  virtual ~RpdTable();

  virtual TYPE type() const = 0;

  bool has_memory_pool() const { return m_memory_pool != nullptr; }

  /** @brief set the load type. */
  void set_load_type(load_type_t load_type) { m_metadata.load_type = load_type; }

  /**
   * Registers a transaction with all IMCUs in this table
   *
   * This function iterates through all IMCUs (In-Memory Compression Units)
   * belonging to this table and registers the transaction with each one.
   * This ensures that all IMCUs are aware of the transaction and can track
   * any modifications made during its lifetime.
   *
   * @param trx Pointer to the transaction to be registered
   * @return true if registration was successful for all IMCUs, false otherwise
   *
   * @note The transaction must not be null (assertion will trigger if null)
   * @note This is typically called when a transaction starts working with this table
   * @note Each IMCU will track the transaction for conflict detection and MVCC purposes
   */
  virtual int register_transaction(Transaction *trx) = 0;

  /**
   * @brief Initialize Rapid index structures based on MySQL key metadata.
   * @param[in] context  Rapid load execution context.
   * @return SHANNON_SUCCESS on success.
   */
  virtual int create_index_memo(const Rapid_load_context *context) = 0;

  /**
   * @brief write supporting precomputed offsets and bitmaps.
   * @param[in] context Rapid context.
   * @param[in] rowdata Row data buffer.
   * @param[out] row_id Inserted global row id, left untouched on failure.
   * @return SHANNON_SUCCESS on success, an error code otherwise.
   */
  virtual int insert_row(const Rapid_load_context *context, uchar *rowdata, row_id_t *row_id = nullptr) = 0;

  /**
   * Delete row (Core: row-level marking)
   * @param global_row_id: Global row number
   * @param context: Context
   * @return: Returns SHANNON_SUCCESS on success.
   */
  virtual int delete_row(const Rapid_load_context *context, row_id_t global_row_id) = 0;

  /**
   * Batch delete (optimized version)
   * @param row_ids: List of row IDs to delete
   * @param context: Context
   * @return: Number of successfully deleted rows
   */
  virtual size_t delete_rows(const Rapid_load_context *context, const std::vector<row_id_t> &row_ids) = 0;

  /**
   * Update row (Core: only operate on modified columns)
   * @param global_row_id: Global row number
   * @param updates: Column index -> new value mapping
   * @param context: Context
   * @return: Returns SHANNON_SUCCESS on success
   */
  virtual int update_row(const Rapid_load_context *context, row_id_t global_row_id,
                         const std::unordered_map<uint32, RowBuffer::ColumnValue> &updates) = 0;

  /**
   * @brief returen the global record row id in the table.
   * @param[in] context Rapid context.
   * @param[in] rowdata Row data buffer.
   * @param[in] len     Buffer length.
   * @param[in] col_offsets Column offsets.
   * @param[in] n_cols  Number of columns.
   * @param[in] null_byte_offsets Null byte offsets.
   * @param[in] null_bitmasks Null bitmasks.
   * @return: Inserted global row_id, returns INVALID_ROW_ID on failure.
   */
  virtual row_id_t locate_row(const Rapid_load_context *context, uchar *rowdata) = 0;

  /**
   * Get column statistics
   */
  virtual ColumnStatistics *get_column_stats(uint32 col_idx) const = 0;

  /**
   * Update statistics
   */
  virtual void update_statistics(bool force = false) = 0;

  /**
   * Garbage collection
   */
  virtual size_t garbage_collect(uint64 min_active_scn) = 0;

  /**
   * Compress IMCUs
   */
  virtual size_t compact(double delete_ratio_threshold = 0.5) = 0;

  /**
   * Compact a single IMCU through the table-level protocol (replacement +
   * index rebuild + statistics).  Background workers must use this instead of
   * calling Imcu::compact() directly.
   */
  virtual void compact_imcu(std::shared_ptr<Imcu> imcu) = 0;

  /**
   * Reorganize table
   */
  virtual bool reorganize() = 0;

  /**
   * Return imcu_idth imcu pointer.
   *
   * Returns a shared_ptr that keeps the IMCU alive even if compact()
   * replaces m_imcus concurrently.  Callers should additionally call
   * acquire_reader() if they need to prevent compact() from touching
   * this IMCU at all.
   */
  virtual std::shared_ptr<Imcu> locate_imcu(size_t imcu_id) = 0;

  virtual std::vector<std::shared_ptr<Imcu>> get_imcus() const = 0;

  /** @brief Lookup index by key name. */
  virtual Index::Index<uchar, row_id_t> *get_index(std::string key_name) = 0;

  /** Lookup the compiled ART descriptor by MySQL key number. */
  const ArtIndexDescriptor *get_art_index_descriptor(uint keynr) const {
    if (keynr >= m_art_index_descriptors.size()) return nullptr;
    return &m_art_index_descriptors[keynr];
  }

  /** Lookup the compiled ART descriptor by key name. */
  const ArtIndexDescriptor *get_art_index_descriptor(const std::string &key_name) const {
    for (const auto &descriptor : m_art_index_descriptors) {
      if (descriptor.key_name == key_name) return &descriptor;
    }
    return nullptr;
  }

  /**
   * Lookup a physical ART by MySQL key number without re-reading TABLE::key_info.
   * Descriptor order is compiled from TABLE::key_info order during load/open.
   */
  Index::Index<uchar, row_id_t> *get_index(uint keynr) {
    const auto *descriptor = get_art_index_descriptor(keynr);
    return descriptor == nullptr ? nullptr : get_index(descriptor->key_name);
  }

  /**
   * Whether the ART index for this key preserves MySQL sort-key byte ordering.
   * Non-ordering-preserving indexes are exact-match only (point lookups) and
   * must not be advertised for range scans.
   */
  virtual bool is_index_ordering_preserving(const std::string &key_name) const = 0;

  /** Append a pre-built IMCU (e.g. restored from a snapshot) to the table. */
  virtual void add_imcu(std::shared_ptr<Imcu> imcu) = 0;

  virtual uint64_t count_total_rows() const = 0;

  virtual uint64_t count_visible_rows(Rapid_scan_context *context) const = 0;

  /** Expose the table-level memory pool (needed by RecoveryManager). */
  virtual std::shared_ptr<Utils::MemoryPool> get_memory_pool() const = 0;

  /**
   * Shared checkpoint and volatile notification manager.
   */
  /** Shared ownership of the per-table manager, for callers that must keep it
   *  alive past this table (e.g. a background checkpoint upload). */
  std::shared_ptr<TablePersistenceManager> recovery_manager_shared() const { return m_recovery_manager; }

  TablePersistenceManager *recovery_manager() const { return m_recovery_manager.get(); }

  /** Partitioned tables use primary reload until checkpoints carry partition identities. */
  bool recovery_supported() const { return m_recovery_manager != nullptr; }

  void quarantine_propagation() noexcept { m_propagation_broken.store(true, std::memory_order_release); }

  bool propagation_broken() const noexcept { return m_propagation_broken.load(std::memory_order_acquire); }

  /** Detach this table from checkpointing (see recovery_supported()). */
  void disable_recovery() { m_recovery_manager.reset(); }

  /**
   * Change-id watermark of the load that populated this table.
   *
   * Every change enqueued at or below it was committed before that load read
   * the primary engine, so its effect is already in the loaded rows and change
   * propagation must skip those records instead of applying them a second time.
   * 0 means "not populated by a load" and never skips.
   */
  void set_load_watermark(uint64_t watermark) { m_load_watermark.store(watermark, std::memory_order_release); }

  uint64_t load_watermark() const { return m_load_watermark.load(std::memory_order_acquire); }

  TableMetadata &meta() { return m_metadata; }

  virtual void foreach_imcu(std::function<void(Imcu *)> func) {
    for (auto &imcu : m_imcus) {
      func(imcu.get());
    }
  }

  friend class TablePersistenceManager;

 protected:
  uint32 generate_table_id() {
    static std::atomic<uint32> counter{1};
    return counter.fetch_add(1);
  }

  std::unique_ptr<MEM_ROOT> m_mem_root;              // table memory root. usd for MysQL SQL Objects. such as `Field`.
  std::shared_ptr<Utils::MemoryPool> m_memory_pool;  // table data memory pool.

  const TABLE *m_source_table{nullptr};  // which mysql table belongs to.
  TableMetadata m_metadata;

  // IMCU list (supports dynamic expansion)
  std::vector<std::shared_ptr<Imcu>> m_imcus;

  // IMCU index (fast positioning)
  struct SHANNON_ALIGNAS ImcuIndex {
    row_id_t start_row{0};
    row_id_t end_row{0};
    std::shared_ptr<Imcu> imcu{nullptr};

    // IMCU-level statistics (for query optimization)
    std::vector<double> min_values;  // each column
    std::vector<double> max_values;  // each column
    bool has_deletes{false};
    double delete_ratio{0.0};

    ImcuIndex()
        : min_values(SHANNON_MAX_COLUMNS, SHANNON_MAX_DOUBLE),
          max_values(SHANNON_MAX_COLUMNS, SHANNON_MIN_DOUBLE),
          has_deletes(false),
          delete_ratio(0.0) {}

    ImcuIndex(size_t col_num)
        : min_values(col_num, SHANNON_MAX_DOUBLE),
          max_values(col_num, SHANNON_MIN_DOUBLE),
          has_deletes(false),
          delete_ratio(0.0) {}
  };

  std::vector<ImcuIndex> m_imcu_index;

  // Table-level lock (coarse-grained, protects IMCU list)
  mutable std::shared_mutex m_table_mutex;

  // Compiled index schema. The vector position is the MySQL key number.
  std::vector<ArtIndexDescriptor> m_art_index_descriptors;

  // indexes mutex for index writing.
  std::unordered_map<std::string, std::unique_ptr<std::mutex>> m_index_mutexes;
  std::unordered_map<std::string, std::unique_ptr<Index::Index<uchar, row_id_t>>> m_indexes;

  // Shared per-table checkpoint manager.  Owned by the
  // Recovery subsystem; this is a non-owning back-reference.
  std::shared_ptr<TablePersistenceManager> m_recovery_manager;

  // Watermark of the load that populated this table; see load_watermark().
  std::atomic<uint64_t> m_load_watermark{0};
  std::atomic<bool> m_propagation_broken{false};
};

class Table : public RpdTable {
  friend class RapidCursor;

 public:
  Table(const TABLE *&mysql_table, const TableConfig &config);

  virtual ~Table() override;

  virtual TYPE type() const override { return TYPE::NORAMAL; }

  virtual int create_index_memo(const Rapid_load_context *context) override;

  virtual int insert_row(const Rapid_load_context *context, uchar *rowdata, row_id_t *row_id = nullptr) override;

  // The parallel loader reserves capacity in target before inserting a batch.
  int insert_load_batch(const Rapid_load_context *context, uchar *rows, size_t stride, size_t count,
                        const std::shared_ptr<Imcu> &target);

  std::shared_ptr<Imcu> append_load_imcu() {
    std::unique_lock lock(m_table_mutex);
    return append_imcu_locked();
  }

  virtual int delete_row(const Rapid_load_context *context, row_id_t global_row_id) override;

  virtual size_t delete_rows(const Rapid_load_context *context, const std::vector<row_id_t> &row_ids) override;

  virtual int update_row(const Rapid_load_context *context, row_id_t global_row_id,
                         const std::unordered_map<uint32, RowBuffer::ColumnValue> &updates) final;

  virtual row_id_t locate_row(const Rapid_load_context *context, uchar *rowdata) override;

  virtual ColumnStatistics *get_column_stats(uint32 col_idx) const override;

  virtual void update_statistics(bool force = false) override;

  virtual size_t garbage_collect(uint64 min_active_scn) override;

  virtual size_t compact(double delete_ratio_threshold = 0.5) override;

  virtual void compact_imcu(std::shared_ptr<Imcu> imcu) override;

  virtual bool reorganize() override;

  virtual Index::Index<uchar, row_id_t> *get_index(std::string key_name) final {
    if (m_indexes.find(key_name) == m_indexes.end()) return nullptr;
    return m_indexes[key_name].get();
  }

  virtual bool is_index_ordering_preserving(const std::string &key_name) const final {
    const auto *descriptor = get_art_index_descriptor(key_name);
    // Capability checks are correctness gates: unknown metadata must fail closed.
    return descriptor != nullptr && descriptor->supports_ordered_access();
  }

  /** @see RpdTable::locate_imcu for lifetime constraints. */
  virtual std::shared_ptr<Imcu> locate_imcu(size_t imcu_id) override {
    std::shared_lock lock(m_table_mutex);
    if (imcu_id >= m_imcus.size()) return nullptr;
    return m_imcus[imcu_id];
  }

  std::vector<std::shared_ptr<Imcu>> get_imcus() const override {
    std::shared_lock read_lock(m_table_mutex);
    return m_imcus;
  }

  virtual row_id_t rows(const Rapid_context *) { return m_metadata.active_rows(); }

  /**
   * Locate the IMCU that owns global_row_id.
   * Returns a shared_ptr — the IMCU stays alive even if compact()
   * replaces m_imcus after this call returns.
   */
  virtual std::shared_ptr<Imcu> locate_imcu_by_rowid(row_id_t global_row_id) {
    std::shared_lock lock(m_table_mutex);
    auto imcu_id = global_row_id / m_metadata.rows_per_imcu;
    if (imcu_id >= m_imcus.size()) return nullptr;
    return m_imcus[imcu_id];
  }

  virtual int register_transaction(Transaction *trx) override;

  void add_imcu(std::shared_ptr<Imcu> imcu) override {
    std::unique_lock lock(m_table_mutex);
    m_imcus.push_back(std::move(imcu));
  }

  uint64_t count_total_rows() const override { return m_metadata.active_rows(); }

  uint64_t count_visible_rows(Rapid_scan_context *context) const override {
    if (context == nullptr) return 0;
    std::vector<std::shared_ptr<Imcu>> snapshot;
    {
      std::shared_lock lock(m_table_mutex);
      snapshot = m_imcus;
    }
    uint64_t total{0};
    for (const auto &imcu : snapshot) {
      if (!imcu) continue;
      std::shared_lock mutation_lock(imcu->mutation_mutex());
      const size_t n = imcu->get_row_count();
      if (n == 0) continue;
      /*
        Snapshot-independent fast path. When nothing in the IMCU can hide a row
        (no journal delta, no tombstone) the visible count is the physical row
        count, and is_fully_visible() is proved by the same atomics
        check_visibility_batch() uses for its own whole-chunk shortcut. This
        skips a per-IMCU bit-mask allocation, memset and popcount, which is the
        dominant cost of COUNT(*) on a table whose IMCU has no DML delta yet.

        Visibility of an IMCU that does carry deltas is ReadView/SCN dependent
        and must still be evaluated per row: it cannot be served from IMCU
        metadata.
      */
      // is_fully_visible() reads the counter that backs del_mask, so like every
      // other del_mask reader it must be read under the header lock.  The lock
      // is released before check_visibility_batch(), which takes it itself.
      bool fully_visible{false};
      {
        std::shared_lock lock(imcu->header_mutex());
        fully_visible = imcu->is_fully_visible();
      }
      if (fully_visible) {
        total += n;
        continue;
      }
      bit_array_t mask(n);
      imcu->check_visibility_batch(context, 0, n, mask);
      total += mask.count_ones();
    }
    return total;
  }

  std::shared_ptr<Utils::MemoryPool> get_memory_pool() const override { return m_memory_pool; }

 private:
  bool is_field_null(int field_index, const uchar *rowdata, const ulong *null_byte_offsets,
                     const ulong *null_bitmasks) {
    ulong byte_offset = null_byte_offsets[field_index];
    ulong bitmask = null_bitmasks[field_index];

    // gets null byte.
    uchar null_byte = rowdata[byte_offset];

    // check null bit.
    return (null_byte & bitmask) != 0;
  }

  inline void create_initial_imcu() {
    // RpdTable's ctor leaves m_memory_pool null when the global Rapid pool has
    // no room left for this table's sub-pool. Callers do check has_memory_pool()
    // and raise a clean out-of-memory error, but that check runs after this
    // ctor has already run: CU::CU() dereferences the pool unconditionally, so
    // without this guard an exhausted pool is a SIGSEGV rather than an error.
    if (!m_memory_pool) return;

    auto imcu = std::make_shared<Imcu>(this, m_metadata,
                                       0,  // global start_row
                                       m_metadata.rows_per_imcu, m_memory_pool);

    m_imcus.push_back(imcu);

    m_imcu_index.clear();
    m_imcu_index.reserve(m_imcus.size());

    for (auto &entry : m_imcus) {
      ImcuIndex idx(entry->owner()->meta().num_columns);
      idx.start_row = entry->get_start_row();
      idx.end_row = entry->get_end_row();
      idx.imcu = entry;
      m_imcu_index.push_back(idx);
    }
  }

  std::shared_ptr<Imcu> get_or_create_write_imcu() {
    // fast path: check last without lock
    {
      std::shared_lock read_lock(m_table_mutex);
      if (!m_imcus.empty()) {
        auto cur = m_imcus.back();
        if (cur && !cur->is_full()) return cur;
      }
    }

    std::unique_lock lock(m_table_mutex);
    if (!m_imcus.empty()) {
      auto cur = m_imcus.back();
      if (cur && !cur->is_full()) return cur;
    }

    return append_imcu_locked();
  }

  std::shared_ptr<Imcu> append_imcu_locked() {
    const row_id_t start_row = m_imcus.empty() ? 0 : static_cast<row_id_t>(m_imcus.size()) * m_metadata.rows_per_imcu;
    auto candidate = std::make_shared<Imcu>(this, m_metadata, start_row, m_metadata.rows_per_imcu, m_memory_pool);
    m_imcus.push_back(candidate);
    update_imcu_index(candidate);
    return candidate;
  }

  void build_imcu_index() {  // to update the all imcu indexe statistics
    m_imcu_index.clear();
    m_imcu_index.reserve(m_imcus.size());

    for (auto &imcu : m_imcus) {
      ImcuIndex idx(imcu->owner()->meta().num_columns);
      idx.start_row = imcu->get_start_row();
      idx.end_row = imcu->get_end_row();
      idx.imcu = imcu;

      m_imcu_index.push_back(idx);
    }
  }

  void update_imcu_index(const std::shared_ptr<Imcu> &imcu) {
    ImcuIndex idx(imcu->owner()->meta().num_columns);
    idx.start_row = imcu->get_start_row();
    idx.end_row = imcu->get_end_row();
    idx.imcu = imcu;

    m_imcu_index.push_back(idx);
  }

  /**
    Build metadata for all user-defined secondary indexes.

    Iterates through all KEY structures in TABLE::key_info and constructs
    corresponding in-memory Index objects. Each index is mapped by its
    key name, with associated key length and column names stored in
    m_source_keys for later lookup or index scan operations.

    @param[in]  context   Rapid load context providing TABLE definition

    @retval SHANNON_SUCCESS  All user-defined indexes successfully registered
  */
  int build_user_defined_index_memo(const Rapid_load_context *context);

  /**
    Insert a record reference into the in-memory index structure.

    RapidKeyCodec is the only code allowed to convert a MySQL row/key image into
    ART bytes.  Row-build, equality lookup and range endpoints therefore share
    one canonical key ABI instead of independently reproducing KEY formatting.
  */
  int build_index(const ArtIndexDescriptor &index_desc, row_id_t *rowids, uchar *rows, size_t count, size_t stride);

  /**
    Write one stored cell back into its Field, reversing what the load path
    wrote into the CU.

    Shared by the scan cursor and by index rebuild after a snapshot restore,
    and it has to stay shared: build_index() encodes ART bytes from the record
    image this produces, so a rebuild that reconstructed values even slightly
    differently would not fail -- it would populate the index with keys that no
    lookup can ever match, which is worse than the empty index it replaced.

    @param resolve  Returns {pointer, length} for an out-of-line varlen cell.
                    The cursor resolves through its batch chunk, recovery
                    through the owning CU's pool; the pointer only has to
                    outlive this call.
  */
 public:
  template <typename ResolveVarlen>
  static int store_cell_to_field(const TableMetadata &meta, Field *fld, uint32 col_idx, const uchar *cell, size_t width,
                                 ResolveVarlen &&resolve) {
    if (cell == nullptr) {
      fld->set_null();
      return ShannonBase::SHANNON_SUCCESS;
    }
    fld->set_notnull();

    if (Utils::Util::is_string(fld->type()) || Utils::Util::is_off_page(fld)) {
      if (fld->real_type() == MYSQL_TYPE_ENUM || fld->real_type() == MYSQL_TYPE_SET) {
        fld->pack(const_cast<uchar *>(fld->data_ptr()), cell, fld->pack_length());
        return ShannonBase::SHANNON_SUCCESS;
      }

      Utils::ColumnMapGuard guard(fld->table, Utils::ColumnMapGuard::TYPE::WRITE);
      // BLOB / TEXT must go through VarlenPool -- never dictionary-encoded.
      if (Utils::Util::is_off_page(fld)) {
        auto [data_ptr, data_len] = resolve();
        if (data_ptr && data_len > 0 && data_len != UNIV_SQL_NULL)
          Utils::Util::store_blob_data(fld, reinterpret_cast<const char *>(data_ptr), data_len);
        else
          fld->reset();
        return ShannonBase::SHANNON_SUCCESS;
      }

      auto dict = meta.fields[col_idx].dictionary;
      if (dict) {
        auto str_id = *reinterpret_cast<const uint32 *>(cell);
        // Borrow the dictionary's bytes. This runs once per cell per projected
        // column on the row-at-a-time path, so the std::string get() used to
        // return was a malloc/free per cell.
        std::string_view str_val = dict->get_view(str_id);
        SHANNON_THREAD_LOCAL std::string decoded;
        if (str_val.data() == nullptr) {  // compressed entry: nothing to borrow
          decoded = dict->get(str_id);
          str_val = decoded;
        }
        fld->store(str_val.data(), str_val.size(), fld->charset());
      } else {
        // Non-dictionary-encoded string: stored inline at full width.
        fld->store(reinterpret_cast<const char *>(cell), width, fld->charset());
      }
      return ShannonBase::SHANNON_SUCCESS;
    }

    // Native DECIMAL slots hold a scaled integer and must be re-encoded into
    // MySQL's packed record image before copying into the Field.
    if (Utils::Decimal::WidthForField(fld) != 0) {
      if (!Utils::Decimal::StoreSlotToField(fld, cell, width)) return HA_ERR_GENERIC;
      return ShannonBase::SHANNON_SUCCESS;
    }

    // Fixed-width CUs store the bytes copied from TABLE::record[] verbatim.
    // Field::pack() converts a record image to MySQL's packed/transfer image;
    // using it in the reverse direction corrupts values whose packed format is
    // not byte-identical to the record format (notably high-bit BIGINT UNSIGNED).
    const size_t record_len = fld->pack_length();
    if (width < record_len) return HA_ERR_GENERIC;
    std::memcpy(const_cast<uchar *>(fld->data_ptr()), cell, record_len);
    return ShannonBase::SHANNON_SUCCESS;
  }

  /**
    Repopulate every ART index from the rows currently in the IMCUs.

    Native snapshot restore writes cells directly rather than through
    insert_row(), which builds index entries. The indexes therefore come back
    empty, and an empty ART does not degrade to a scan -- index_read() simply
    finds nothing, so every indexed lookup answers zero rows while a full scan
    of the same table is correct. Call this once the restore is complete and
    the Field pointers are patched.

    @param source  Live TABLE whose record[0] is used as the staging image.
                   Its fields must already point into it.
  */
  int rebuild_indexes(const Rapid_load_context *context, TABLE *source);

 private:
  /** Resolve an out-of-line varlen cell through the owning CU's pool. */
  // Resolves an off-page cell to a borrowed payload. Pool-backed payloads are
  // pinned by `guard`, which the caller must keep alive until it has consumed
  // the returned pointer; inline payloads need no guard.
  static std::pair<const uchar *, size_t> resolve_varlen_cell(Imcu *imcu, uint32 col_idx, const uchar *cell,
                                                              size_t width, VarlenDataPool::VarlenReadGuard &guard);
};

// partitioned rapid table.
class PartTable : public Table {
 public:
  PartTable(const TABLE *&mysql_table, const TableConfig &config) : Table(mysql_table, config) {
    // A partitioned table owns no IMCUs of its own -- its partitions do -- and
    // those cannot share one checkpoint manifest (see recovery_supported()).
    disable_recovery();
  }

  virtual ~PartTable() {
    std::unique_lock lock(m_partitions_mutex);
    m_partitions.clear();
  }

  virtual TYPE type() const override { return TYPE::PARTTABLE; }

  virtual int register_transaction(Transaction *trx) override;

  /**
   * Build one sub-table per partition of the source table.
   *
   * @param load_watermark change-id watermark of this load. Stamped on every
   *        sub-table so change propagation skips records the scan already read
   *        out of the primary engine (see RpdTable::load_watermark()).
   */
  virtual int build_partitions(const Rapid_load_context *context, uint64_t load_watermark);

  // Restore the previous partition objects if an incremental load fails.
  int guard_partition_load(const std::function<int()> &load);

  virtual row_id_t rows(const Rapid_context *) override;

  virtual size_t garbage_collect(uint64 min_active_scn) override;

  virtual size_t compact(double delete_ratio_threshold = 0.5) override;

  virtual void compact_imcu(std::shared_ptr<Imcu> imcu) override;

  virtual void update_statistics(bool force = false) override;

  virtual void foreach_imcu(std::function<void(Imcu *)> func) override;

  // A partition appears here as soon as it is built and stays until it is
  // unloaded: the loaders fill it through insert_row() while the load holds the
  // table MDL exclusively, so no session can scan a half-populated partition.
  // Change propagation would be able to see it, which is what the sub-table's
  // load watermark is for.
  inline std::shared_ptr<ShannonBase::Imcs::RpdTable> get_partition(const std::string &part_key) {
    std::shared_lock lock(m_partitions_mutex);
    auto it = m_partitions.find(part_key);
    return it == m_partitions.end() ? nullptr : it->second;
  }

  inline void remove_partition(const std::string &part_key) {
    std::unique_lock lock(m_partitions_mutex);
    m_partitions.erase(part_key);
  }

  inline bool has_any_partition() const {
    std::shared_lock lock(m_partitions_mutex);
    return !m_partitions.empty();
  }

  std::vector<std::shared_ptr<Imcu>> get_imcus() const override {
    std::shared_lock lock(m_partitions_mutex);
    std::vector<std::shared_ptr<Imcu>> all;
    for (const auto &[_, table_ptr] : m_partitions) {
      if (!table_ptr) continue;
      auto sub = table_ptr->get_imcus();
      all.insert(all.end(), sub.begin(), sub.end());
    }
    return all;
  }

  uint64_t count_total_rows() const override {
    std::shared_lock lock(m_partitions_mutex);
    uint64_t n{0};
    for (const auto &[_, table_ptr] : m_partitions) {
      if (table_ptr) n += table_ptr->count_total_rows();
    }
    return n;
  }

  uint64_t count_visible_rows(Rapid_scan_context *context) const override {
    if (context == nullptr) return 0;
    std::shared_lock lock(m_partitions_mutex);
    uint64_t n{0};
    for (const auto &[_, table_ptr] : m_partitions) {
      if (table_ptr) n += table_ptr->count_visible_rows(context);
    }
    return n;
  }

  /** Aggregate total_imcus across all partitions. */
  size_t count_total_imcus() const {
    std::shared_lock lock(m_partitions_mutex);
    size_t n{0};
    for (const auto &[_, table_ptr] : m_partitions) {
      if (table_ptr) n += table_ptr->meta().total_imcus.load(std::memory_order_relaxed);
    }
    return n;
  }

  /**
   * Return metadata of the first partition as a representative for
   * column-level statistics (NDV, min/max, etc.).  Used by the
   * optimizer cost model when per-partition stats are not available.
   * Returns nullptr if there are no loaded partitions.
   */
  std::shared_ptr<ShannonBase::Imcs::RpdTable> representative_partition() const {
    std::shared_lock lock(m_partitions_mutex);
    if (m_partitions.empty()) return nullptr;
    return m_partitions.begin()->second;
  }

 private:
  // all the partition sub-tables.
  std::unordered_map<std::string, std::shared_ptr<ShannonBase::Imcs::RpdTable>> m_partitions;

  mutable std::shared_mutex m_partitions_mutex;

  // part_name+"#"+ part_id
  std::string m_part_key;
};
}  // namespace Imcs
}  // namespace ShannonBase
#endif  //__SHANNONBASE_RAPID_TABLE_H__
