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

   The fundmental code for imcs. for transaction.
*/
#ifndef __SHANNONBASE_TRANSACTION_H__
#define __SHANNONBASE_TRANSACTION_H__
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "sql/current_thd.h"

#include "storage/innobase/include/read0types.h"  //ReadView
#include "storage/innobase/include/trx0trx.h"     // trx_t

#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/utils/utils.h"
class THD;
class trx_t;
class ReadView;

namespace ShannonBase {
namespace Imcs {
class Imcu;
}  // namespace Imcs
}  // namespace ShannonBase

namespace ShannonBase {
class TransactionCoordinator;

// Scopes the source transaction's isolation level for the duration of a load.
struct TrxIsolationGuard {
  trx_t *trx{nullptr};
  trx_t::isolation_level_t saved;

  TrxIsolationGuard(trx_t *t, trx_t::isolation_level_t target)
      : trx(t), saved(t ? t->isolation_level : trx_t::REPEATABLE_READ) {
    if (trx) trx->isolation_level = target;
  }

  ~TrxIsolationGuard() {
    if (trx) trx->isolation_level = saved;
  }
};

/**
 * Subscriber contract for statement lifecycle events.
 *
 * Transaction keeps only non-owning subscriber pointers. Subscribers must
 * unsubscribe before their lifetime ends. Default no-op callbacks let a
 * subscriber override only the events it cares about.
 */
class TransactionSubscriber {
 public:
  virtual ~TransactionSubscriber() = default;

  virtual void on_transaction_rollback(THD *) {}

  virtual void on_statement_commit(THD *) {}

  virtual void on_statement_rollback(THD *) {}

  virtual void on_savepoint_rollback(THD *, const char *reason = nullptr) {}

  virtual void on_transaction_detach(THD *) {}
};

class Transaction : public MemoryObject {
 public:
  // here, we use innodb's trx_id_t as ours. the defined in innodb is: typedef ib_id_t trx_id_t;
  using ID = uint64_t;
  static constexpr ID MAX_ID = std::numeric_limits<uint64_t>::max();

  enum class CoordState : uint8_t { UNREGISTERED = 0, ACTIVE, FINALIZING };

  class VersionManager {
   public:
    static VersionManager &instance() {
      static VersionManager vm;
      return vm;
    }

    VersionManager(const VersionManager &) = delete;
    VersionManager &operator=(const VersionManager &) = delete;

    inline uint64_t get_current_scn() const { return m_global_scn.load(std::memory_order_acquire); }

    inline uint64_t allocate_scn() { return m_global_scn.fetch_add(1, std::memory_order_acq_rel); }

    // Recovery observes SCNs from a previous process. Never allocate below
    // that frontier when replaying or accepting subsequent source commits.
    void observe_scn(uint64_t scn) {
      const uint64_t next = scn == UINT64_MAX ? scn : scn + 1;
      uint64_t current = m_global_scn.load(std::memory_order_relaxed);
      while (current < next && !m_global_scn.compare_exchange_weak(current, next, std::memory_order_acq_rel)) {
      }
    }

    /**
     * Update minimum active SCN (called when transaction commits/aborts)
     * @param active_txns Current active transaction list with their start SCNs
     */
    void update_min_active_scn(const std::unordered_map<Transaction::ID, uint64_t> &active_txns) {
      if (active_txns.empty()) {
        m_min_active_scn.store(get_current_scn(), std::memory_order_release);
        return;
      }

      uint64_t min_scn = UINT64_MAX;
      for (const auto &[txn_id, start_scn] : active_txns) {
        if (start_scn < min_scn) min_scn = start_scn;
      }

      m_min_active_scn.store(min_scn, std::memory_order_release);
    }

    /**
     * Publish the GC floor already computed by TransactionCoordinator.
     *
     * SQL snapshot visibility is owned by InnoDB ReadView, so the coordinator
     * must include both write transactions and read-only ReadViews when deriving
     * this floor. VersionManager only stores the resulting watermark.
     */
    inline void set_min_active_scn(uint64_t min_scn) { m_min_active_scn.store(min_scn, std::memory_order_release); }

    inline uint64_t get_min_active_scn() const { return m_min_active_scn.load(std::memory_order_acquire); }

    struct Statistics {
      uint64_t current_scn;
      uint64_t min_active_scn;
      uint64_t scn_range;  // current_scn - min_active_scn
    };

    Statistics get_statistics() const {
      Statistics stats;
      stats.current_scn = get_current_scn();
      stats.min_active_scn = get_min_active_scn();
      stats.scn_range = stats.current_scn - stats.min_active_scn;
      return stats;
    }

   private:
    VersionManager() : m_global_scn(1), m_min_active_scn(UINT64_MAX) {}

    // Global SCN counter (monotonically increasing)
    // This is the SINGLE SOURCE OF TRUTH for SCN allocation
    std::atomic<uint64_t> m_global_scn;

    // Minimum active SCN (for garbage collection watermark)
    std::atomic<uint64_t> m_min_active_scn;
  };

  Transaction(THD *thd = current_thd);
  virtual ~Transaction();

  enum class ISOLATION_LEVEL : uint8 { READ_UNCOMMITTED = 0, READ_COMMITTED, READ_REPEATABLE, SERIALIZABLE };

  enum class STATUS : uint8 { NOT_START = 0, ACTIVE, PREPARED, COMMITTED_IN_MEMORY };

  static Transaction *get_or_create_trx(THD *thd);

  // Lookup only. Unlike get_or_create_trx(), this never creates either Rapid
  // THD state or the primary InnoDB transaction facade.
  static Transaction *find_trx(THD *const thd);

  static void free_trx_from_thd(THD *const thd);

  static void subscribe(TransactionSubscriber *subscriber);
  static void unsubscribe(TransactionSubscriber *subscriber);

  ISOLATION_LEVEL isolation_level() const { return m_iso_level; }

  // SQL transaction identity comes from the bound InnoDB transaction.
  // Read-only transactions may legitimately have id == 0.
  Transaction::ID get_id() const {
    return m_primary_trx != nullptr ? static_cast<Transaction::ID>(m_primary_trx->id) : 0;
  }

  // Isolation is derived from the bound THD at begin time. Callers must not
  // provide or mutate a second copy of the SQL transaction isolation level.
  virtual int begin();
  virtual int commit();
  virtual int rollback();

  virtual int begin_stmt();
  virtual int commit_stmt();
  virtual int rollback_stmt();
  virtual int rollback_to_savepoint(void *const savepoint);

  // The constructor binds this facade to the THD's primary InnoDB trx_t.
  // The pointer is strictly non-owning; InnoDB owns the transaction and its
  // SQL-visible ReadView for the whole lifetime of the THD transaction.

  virtual ::ReadView *acquire_snapshot();
  virtual int release_snapshot();
  virtual bool changes_visible(Transaction::ID trx_id, const char *table_name);
  virtual bool has_snapshot() const;
  virtual ::ReadView *get_snapshot() const;

  virtual bool is_auto_commit() const { return m_primary_trx != nullptr && m_primary_trx->auto_commit; }

  virtual bool is_active() const { return m_primary_trx != nullptr && trx_is_started(m_primary_trx); }

  void register_imcu_modification(std::shared_ptr<ShannonBase::Imcs::Imcu> imcu);

  void reconcile_on_external_abort();

  uint64_t get_start_scn() const { return m_start_scn; }

  uint64_t get_commit_scn() const { return m_commit_scn; }

 private:
  friend class TransactionCoordinator;
  friend class TransactionGuard;

  int commit_internal();
  int rollback_internal();
  void sync_coordinator_state(CoordState intent);
  CoordState m_coord_state{CoordState::UNREGISTERED};

  THD *m_thd{nullptr};

  // Borrowed primary InnoDB transaction.  This is the *only* SQL transaction
  // identity used by embedded Rapid.  Rapid never commits, rolls back or frees
  // this trx_t.  Rapid's own SCN/journal/coordinator below are a physical MVCC
  // layer for version publication/retention, not a second SQL snapshot.
  trx_t *m_primary_trx{nullptr};

  ISOLATION_LEVEL m_iso_level{ISOLATION_LEVEL::READ_REPEATABLE};

  bool m_stmt_active{false};
  // begin() can be called by several cursors in the same SQL statement.
  uint64_t m_read_statement_id{0};
  bool m_read_only{true};

  uint64_t m_start_scn{0};
  uint64_t m_commit_scn{0};

  // Immutable while a Rapid physical mutation transaction is registered. The
  // live primary trx_t::id may be reset by InnoDB before Rapid's handlerton
  // commit callback runs, depending on engine callback order. SQL readers use
  // get_id(); physical finalization uses this captured source writer identity.
  std::atomic<Transaction::ID> m_physical_txn_id{0};

  // GC protection for the active InnoDB ReadView. Read-only RR transactions
  // are intentionally not registered as Rapid write transactions, but their
  // snapshots still have to keep Rapid before-images alive.
  bool m_snapshot_registered{false};
  uint64_t m_snapshot_scn{0};
};

class TransactionCoordinator {
 public:
  struct TransactionInfo {
    Transaction::ID txn_id{0};
    Transaction *trx{nullptr};
    uint64_t start_scn{0};
    uint64_t commit_scn{0};
    std::chrono::system_clock::time_point start_time{};
    std::chrono::system_clock::time_point commit_time{};

    enum Status { ACTIVE, PREPARING, COMMITTED, ABORTED } status{ACTIVE};

    std::vector<std::shared_ptr<ShannonBase::Imcs::Imcu>> modified_imcus;
  };

  struct Statistics {
    size_t active_count;
    size_t total_committed;
    size_t total_aborted;
    uint64_t current_scn;
    uint64_t min_active_scn;
  };

  static TransactionCoordinator &instance() {
    static TransactionCoordinator coordinator;
    return coordinator;
  }

  TransactionCoordinator(const TransactionCoordinator &) = delete;
  TransactionCoordinator &operator=(const TransactionCoordinator &) = delete;

  uint64_t register_transaction(Transaction *trx, Transaction::ISOLATION_LEVEL iso_level);

  bool commit_transaction(Transaction *trx);

  bool rollback_transaction(Transaction *trx);

  void unregister_transaction(Transaction *trx);

  void register_imcu_modification(Transaction::ID txn_id, std::shared_ptr<ShannonBase::Imcs::Imcu> imcu);

  // Register the SQL snapshot lifetime. COMMITTED_BINLOG retains its exact
  // SCN, and CAPTURE uses the native InnoDB creator horizon for GC.
  void register_snapshot(Transaction *trx, uint64_t snapshot_scn);
  void unregister_snapshot(Transaction *trx);
  // Exact SCN lifetime fence for committed-binlog publication and queries.
  std::shared_ptr<void> pin_scn(uint64_t scn);

  inline uint64_t get_current_scn() const { return m_max_observed_commit_scn.load(std::memory_order_acquire); }

  inline uint64_t allocate_scn() { return Transaction::VersionManager::instance().allocate_scn(); }

  // Notification propagation commits outside the legacy Transaction* physical
  // coordinator. Publish those commit SCNs into the same physical clock so GC
  // and non-SQL internal readers never lag behind COPY_INFO commits.
  void observe_commit_scn(uint64_t commit_scn);

  inline uint64_t get_min_active_scn() const { return Transaction::VersionManager::instance().get_min_active_scn(); }

  uint64_t get_gc_safe_scn() const { return get_min_active_scn(); }

  uint64_t get_gc_source_trx_limit() const;

  inline size_t get_active_txn_count() const {
    std::shared_lock lock(m_txns_mutex);
    return m_active_txns.size();
  }

  std::optional<TransactionInfo> get_transaction_info(Transaction::ID txn_id) const;

  std::vector<TransactionInfo> get_active_transactions() const;

  bool is_transaction_active(Transaction::ID txn_id) const;

  void dump_active_transactions(std::ostream &out) const;

  Statistics get_statistics() const;

 private:
  TransactionCoordinator() = default;
  ~TransactionCoordinator() = default;

  bool commit_transaction(Transaction *trx, uint64_t commit_scn);

  void update_min_active_scn();

  bool commit_transaction_internal(Transaction *trx, uint64_t commit_scn);

  // Transaction tracking
  mutable std::shared_mutex m_txns_mutex;
  std::unordered_map<Transaction::ID, TransactionInfo> m_active_txns;
  std::unordered_map<Transaction *, uint64_t> m_active_snapshots;
  std::unordered_map<const void *, uint64_t> m_scn_pins;

  std::atomic<size_t> m_total_committed{0};
  std::atomic<size_t> m_total_aborted{0};

  std::atomic<uint64_t> m_max_observed_commit_scn{0};
};

class TransactionGuard {
 public:
  explicit TransactionGuard(Transaction *trx) : m_trx(trx) {}

  ~TransactionGuard() {
    // Guard covers Rapid-local physical work only; do not publish the SQL/source
    // transaction outcome from an internal load/mutation scope.
    if (m_trx && !m_finished) m_trx->rollback_internal();
  }

  void commit() {
    if (m_trx && m_trx->commit_internal() == SHANNON_SUCCESS) m_finished = true;
  }

  Transaction *get() const { return m_trx; }

 private:
  Transaction *m_trx;
  bool m_finished{false};
};

class TransactionJournal {
 public:
  // Status Enum
  enum EntryStatus {
    ACTIVE = 0,     // Active (uncommitted)
    COMMITTED = 1,  // Committed
    ABORTED = 2     // Rolled back
  };

  // Number of shards for reducing lock contention on concurrent writes.
  static constexpr size_t NUM_JOURNAL_SHARDS = 32;

  TransactionJournal(size_t capacity) : m_capacity(capacity) {
    m_shards = std::make_unique<JournalShard[]>(NUM_JOURNAL_SHARDS);
  }

  virtual ~TransactionJournal() { clear(); }

  TransactionJournal(const TransactionJournal &) = delete;
  TransactionJournal &operator=(const TransactionJournal &) = delete;
  TransactionJournal(TransactionJournal &&) = delete;
  TransactionJournal &operator=(TransactionJournal &&) = delete;

  // Log Entry
  struct Entry {
    // Basic Information
    row_id_t row_id : 24;   // Local row ID (supports 16M rows)
    uint8_t operation : 2;  // INSERT/UPDATE/DELETE
    uint8_t status : 2;     // ACTIVE/COMMITTED/ABORTED
    uint32_t reserved : 4;

    // Transaction Information
    Transaction::ID txn_id;                           // Transaction ID
    uint64_t scn;                                     // System Change Number (assigned at commit)
    std::chrono::system_clock::time_point timestamp;  // Timestamp

    // Bitmap marking modified columns (256 columns, 32 bytes)
    std::bitset<SHANNON_MAX_COLUMNS> modified_columns;

    // Linked List Pointer
    Entry *prev;  // Points to previous version of the same row

    Entry() : row_id(0), operation(0), status(0), reserved(0), txn_id(0), scn(0), prev(nullptr) {}

    Entry(Entry &&other) noexcept
        : row_id(other.row_id),
          operation(other.operation),
          status(other.status),
          reserved(other.reserved),
          txn_id(other.txn_id),
          scn(other.scn),
          timestamp(std::move(other.timestamp)),
          modified_columns(std::move(other.modified_columns)),
          prev(other.prev) {
      other.prev = nullptr;
    }

    Entry &operator=(Entry &&other) noexcept {
      if (this != &other) {
        Entry *current = prev;
        while (current) {
          Entry *to_delete = current;
          current = current->prev;
          to_delete->prev = nullptr;
          delete to_delete;
        }
        row_id = other.row_id;
        operation = other.operation;
        status = other.status;
        reserved = other.reserved;
        txn_id = other.txn_id;
        scn = other.scn;
        timestamp = std::move(other.timestamp);
        modified_columns = std::move(other.modified_columns);
        prev = other.prev;
        other.prev = nullptr;
      }
      return *this;
    }

    static_assert(SHANNON_ROWS_IN_CHUNK <= (1ULL << 24), "Entry::row_id bitfield too narrow for SHANNON_ROWS_IN_CHUNK");

    Entry(const Entry &) = delete;
    Entry &operator=(const Entry &) = delete;

    ~Entry() {
      Entry *current = prev;
      while (current) {
        Entry *to_delete = current;
        current = current->prev;
        to_delete->prev = nullptr;
        delete to_delete;
      }
    }
  };

  void add_entry(Entry &&entry);

  /**
    Newest writer that touched the SHANNON_BATCH_NUM-row chunk holding row_id.

    The scan fast path serves a chunk from the IMCU base image when this writer
    is one the reader's ReadView can already see; otherwise only the chunks that
    hold a newer delta fall back to the per-row version walk. One scalar per
    chunk (640 B per 81920-row IMCU), never a per-row structure.
  */
  inline uint64_t chunk_max_writer(row_id_t row_id) const {
    const size_t chunk = static_cast<size_t>(row_id) / SHANNON_BATCH_NUM;
    if (chunk >= m_chunk_max_writer.size()) return UINT64_MAX;
    return m_chunk_max_writer[chunk].load(std::memory_order_acquire);
  }

  /**
   * True when this journal still holds ACTIVE entries for txn_id.
   *
   * Commit/rollback of a source transaction walks every IMCU of a table. A
   * cheap way to skip the IMCUs the transaction never touched keeps a
   * one-row commit from paying a table-sized enumeration (mutation lock +
   * per-column version walk) on every IMCU. Shards with no in-flight
   * transaction are skipped on a relaxed load, mirroring commit_transaction().
   */
  bool has_transaction(Transaction::ID txn_id) const;

  /**
   * True when aborting txn_id would need the IMCU's tombstone bitmap, i.e. when
   * the journal still holds one of its INSERT entries.
   *
   * The bitmap is allocated on first delete, so a caller about to abort a
   * transaction must know whether handing a null bitmap to abort_transaction()
   * would silently drop the tombstones of its aborted INSERTs.
   */
  bool has_insert_entries(Transaction::ID txn_id) const;

  void commit_transaction(Transaction::ID txn_id, uint64_t commit_scn);

  /**
   * Mark every entry of txn_id ABORTED, reconciling the IMCU's physical
   * tombstones: an aborted INSERT gets its delete bit set, an aborted DELETE has
   * it cleared. Returns the number of tombstones CREATED (0->1 bit transitions),
   * so the caller can keep its tombstone counter in step with del_mask.
   * Visibility fast paths treat "tombstone counter == 0" as proof that del_mask
   * is all-clear, so this must not be dropped on the floor.
   */
  size_t abort_transaction(Transaction::ID txn_id, ShannonBase::bit_array_t *del_mask = nullptr);

  // no_journal_visible is the physical base/tombstone fallback used only
  // when this row has no remaining journal history.
  //
  // When reader_trx owns an active InnoDB ReadView, creator visibility is
  // decided by that ReadView. reader_scn is only a fallback for callers that
  // do not own a primary-engine snapshot.
  bool is_row_visible(row_id_t row_id, Transaction::ID reader_txn_id, uint64_t reader_scn,
                      bool no_journal_visible = true, Transaction *reader_trx = nullptr,
                      const char *table_name = nullptr) const;

  /**
   * True when no entry in this journal can change what reader_trx's snapshot
   * sees: every entry is committed, and every writer is below the ReadView's
   * low-water mark. The IMCU base image is then already the reader's view of
   * the rows, so a scan can skip the per-row chains.
   */
  bool all_entries_visible_to(Transaction *reader_trx) const;

  void check_visibility_batch(row_id_t start_row, size_t count, Transaction::ID reader_txn_id, uint64_t reader_scn,
                              bit_array_t &visibility_mask) const;

  ShannonBase::OPER_TYPE get_row_state_at_scn(row_id_t row_id, uint64_t target_scn,
                                              std::bitset<SHANNON_MAX_COLUMNS> *modified_columns = nullptr) const;

  size_t purge(uint64_t min_active_scn, size_t limit = SIZE_MAX, uint64_t source_trx_limit = UINT64_MAX);
  size_t purge_aborted();

  inline void clear() {
    for (size_t i = 0; i < NUM_JOURNAL_SHARDS; ++i) {
      std::unique_lock lock(m_shards[i].mutex);
      m_shards[i].entries.clear();
      m_shards[i].txn_entries.clear();
      m_shards[i].active_txns.clear();
      m_shards[i].txn_entry_count.store(0, std::memory_order_release);
    }
    m_entry_count.store(0);
    m_total_size.store(0);
    m_aborted_count.store(0);
    m_active_txn_total.store(0);
    for (auto &chunk_writer : m_chunk_max_writer) chunk_writer.store(0, std::memory_order_release);
  }

  inline size_t get_entry_count() const { return m_entry_count.load(); }

  /**
    Newest SCN this journal has ever carried.

    Repopulation drops the before-images in the CUs, which is only safe while no
    snapshot can still ask for one: the value has to be at or below the GC floor.
  */
  inline uint64_t max_entry_scn() const {
    uint64_t newest = 0;
    for (size_t i = 0; i < NUM_JOURNAL_SHARDS; ++i) newest = std::max(newest, m_shards[i].max_entry_scn.load());
    return newest;
  }

  inline size_t get_total_size() const { return m_total_size.load(); }

  inline size_t get_active_txn_count() const {
    size_t count = 0;
    for (size_t i = 0; i < NUM_JOURNAL_SHARDS; ++i) {
      std::shared_lock lock(m_shards[i].mutex);
      count += m_shards[i].active_txns.size();
    }
    return count;
  }

  inline bool is_all_committed() const {
    // Fast-path visibility check must not be used while aborted entries
    // still exist in the journal — their presence means some rows have
    // incorrect del_mask state (ABORTED INSERT rows are still physically
    // present in CUs, ABORTED DELETE rows still have del_mask bits set).
    if (m_aborted_count.load(std::memory_order_acquire) > 0) return false;
    return m_active_txn_total.load(std::memory_order_acquire) == 0;
  }

  void dump(std::ostream &out) const;

 private:
  struct JournalShard {
    mutable std::shared_mutex mutex;
    std::unordered_map<row_id_t, std::unique_ptr<Entry>> entries;
    std::unordered_map<Transaction::ID, std::vector<Entry *>> txn_entries;
    std::unordered_set<Transaction::ID> active_txns;

    /*
      txn_entries.size(), readable without taking the shard lock.

      commit_transaction()/abort_transaction() have to visit every shard,
      because a transaction's rows hash across all of them. Taking 32
      exclusive locks to discover that 31 shards have nothing to do is pure
      contention -- and it serializes commits of transactions that touch
      completely disjoint rows. This lets those shards be skipped on a relaxed
      load. Maintained under the shard's exclusive lock by every path that
      mutates txn_entries.
    */
    std::atomic<size_t> txn_entry_count{0};

    /*
      Highest writer id ever journaled in this shard. A reader whose ReadView
      low-water mark is above it needs no per-row chain walk (see
      all_entries_visible_to()). Entries are never lowered by purge, so a stale
      id can only over-estimate, which keeps the test conservative.
    */
    std::atomic<Transaction::ID> max_entry_txn_id{0};

    // Newest SCN journaled here. Only ever raised: a purged delta leaving a
    // high-water mark behind makes the repopulation check conservative.
    std::atomic<uint64_t> max_entry_scn{0};
  };

  static size_t shard_of(row_id_t row_id) { return row_id % NUM_JOURNAL_SHARDS; }

  // Newest writer per SHANNON_BATCH_NUM-row chunk. Only ever raised; a purged
  // delta leaves its writer behind on purpose, which keeps the test
  // conservative.
  static constexpr size_t kChunksPerImcu = (SHANNON_ROWS_IN_CHUNK + SHANNON_BATCH_NUM - 1) / SHANNON_BATCH_NUM;
  std::array<std::atomic<uint64_t>, kChunksPerImcu> m_chunk_max_writer{};

  size_t m_capacity;
  std::unique_ptr<JournalShard[]> m_shards;

  std::atomic<size_t> m_entry_count{0};
  std::atomic<size_t> m_total_size{0};
  std::atomic<size_t> m_aborted_count{0};

  // Sum of active_txns over all shards, maintained under each shard's lock, so
  // is_all_committed() no longer takes 32 locks to answer.
  std::atomic<size_t> m_active_txn_total{0};
};

static_assert(!std::is_move_constructible_v<TransactionJournal>, "TransactionJournal must not be movable");
static_assert(!std::is_move_assignable_v<TransactionJournal>, "TransactionJournal must not be move-assignable");
}  // namespace ShannonBase
#endif  //__SHANNONBASE_TRANSACTION_H__
