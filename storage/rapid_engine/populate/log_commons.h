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

   The fundmental code for imcs. The chunk is used to store the data which
   transfer from row-based format to column-based format.

   Copyright (c) 2023, 2024, Shannon Data AI and/or its affiliates.

   The fundmental code for imcs. Interface of Log of Rapid.
*/

/*********************************************************************************************************************
 *
 * Rapid change propagation has two synchronization mechanisms. Each record is
 * self-describing through Source and CopyInfoMode; the shared per-table buffer
 * and apply worker dispatch on that source without a separate global mode.
 *
 * (1) COPY_INFO: detached MySQL row images (Source::COPY_INFO). Two producer
 *     modes exist:
 *
 *   a) NOTIFICATION (default). The storage-engine hooks
 *      (notify_after_insert/update/delete) capture primary row images directly.
 *      Records are enqueued immediately with commit_scn == 0, meaning ACTIVE in
 *      Rapid MVCC. The source transaction's COMMIT/ROLLBACK is observed by
 *      PropagationTransactionTracker, which finalizes each version to a Rapid commit SCN or
 *      aborts it. SQL visibility always follows the primary InnoDB ReadView.
 *
 *   b) COMMITTED_BINLOG. Hooks do not capture rows; after_commit publishes the
 *      authoritative committed binlog position. A background reader decodes
 *      complete local binlog transactions and enqueues COPY_INFO records tagged
 *      with this mode. AP queries wait for their captured commit position and
 *      pin the matching published SCN, so changes become visible only after
 *      every affected table has applied. Requires ROW/FULL row images,
 *      sync_binlog=1, innodb_flush_log_at_trx_commit=1 and binlog_order_commits=ON.
 *
 * (2) REDO_LOG: serialized InnoDB redo/mtr records (Source::REDO_LOG) parsed by
 *     RedoLog::RedoLogParser. The dispatch entry is retained so a redo producer can
 *     feed the same buffer independently or alongside COPY_INFO records.
 *
 * A COPY_INFO record must never be interpreted as redo, and REDO_LOG must never
 * be interpreted as a MySQL row image. An unknown Source quarantines the table.
 *
 *     DML hooks (/NOTIFICATION) ----------------+
 *                                               |
 *     binlog reader (/COMMITTED_BINLOG) --------+--> per-table buffer --> apply worker
 *                                               |                      (COPY_INFO / REDO_LOG)
 *     redo producer (/REDO_LOG) ----------------+
 *
 *******************************************************************************************************************/
#ifndef __SHANNONBASE_LOG_COMMONS_H__
#define __SHANNONBASE_LOG_COMMONS_H__

#include <stddef.h>
#include <stdint.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>

#include "my_inttypes.h"
#include "storage/rapid_engine/include/rapid_arch_inf.h"
#include "storage/rapid_engine/include/rapid_const.h"       // SHANNON_ALIGNAS
#include "storage/rapid_engine/include/rapid_table_info.h"  // stale_reason_t
#include "storage/rapid_engine/include/rapid_types.h"       // MemoryObject
#include "storage/rapid_engine/populate/log_binlog.h"
#include "storage/rapid_engine/populate/log_buffer.h"

namespace ShannonBase {
namespace Populate {
// Source selects which parser owns a change record's payload.
enum class Source : uint8 {
  UN_KNOWN = 0, /** unset/invalid; quarantines the table */
  REDO_LOG,     /** serialized InnoDB redo/mtr records */
  COPY_INFO     /** detached MySQL row images from notification or committed binlog */
};

// COPY_INFO producer mode carried by each record. NOTIFICATION captures row
// images in the DML hooks; COMMITTED_BINLOG decodes committed binlog instead.
enum class CopyInfoMode : uint8 { NOTIFICATION = 0, COMMITTED_BINLOG };

// Row operation carried by a COPY_INFO change record.
enum class OperType : uint8 { UNSET = 0, INSERT, DELETE, UPDATE };

// Loads and unloads hold shared ownership through publication or worker shutdown.
// A mode change takes exclusive ownership and requires no loaded tables or active
// propagation. try_lock in the sysvar callbacks avoids waiting while holding
// MySQL global system-variable locks.
inline std::shared_mutex propagation_mode_mutex;

// The configured backend is sampled at load admission and stays fixed until
// all tables have been unloaded and propagation has stopped.
inline std::atomic<CopyInfoMode> configured_change_propagation_mode{CopyInfoMode::NOTIFICATION};

constexpr bool propagation_query_supported(CopyInfoMode mode, bool autocommit, bool explicit_transaction) {
  return mode == CopyInfoMode::NOTIFICATION || (autocommit && !explicit_transaction);
}

constexpr bool propagation_backend_available(CopyInfoMode mode) {
  return mode == CopyInfoMode::NOTIFICATION || mode == CopyInfoMode::COMMITTED_BINLOG;
}
}  // namespace Populate
}  // namespace ShannonBase

// Change record types use the propagation enums above.
#include "storage/rapid_engine/populate/log_change_record.h"

class THD;
struct TABLE;

namespace ShannonBase {
class Rapid_load_context;
namespace Populate {
// Common interface and shared result/context handling for buffered change
// record parsers owned by source-specific subclasses.
class LogParser : public MemoryObject {
 public:
  /**
   * Result of offering one buffered change record to the module that owns its
   * record format (log_redolog.cc / log_copy_info.cc).
   *
   * The propagation worker uses this to decide whether to advance the apply
   * watermark, retry the same record in place, or quarantine the table. Keeping
   * that classification here, rather than re-deriving it from Source inside the
   * worker, is what lets the worker stay free of per-source knowledge.
   */
  struct SHANNON_ALIGNAS ChangeApplyResult {
    enum class Status : uint8_t {
      APPLIED = 0, /** record fully consumed; the apply watermark may advance */
      RETRYABLE,   /** transient failure; retry the same record in place */
      PERMANENT    /** unrecoverable; the table must be quarantined */
    };

    Status status{Status::RETRYABLE};
    size_t parsed_bytes{0};
    // Why the table goes stale if this result ends in quarantine. A retryable
    // failure that exhausts the retry budget also reuses this reason.
    stale_reason_t stale_reason{stale_reason_t::UNIDENTIFIED_ERROR};
  };

  virtual ~LogParser() = default;

  // Parses and applies one buffered change record. change_id is the
  // process-local identity used for partition load-watermark skipping.
  virtual ChangeApplyResult apply_change(Rapid_load_context &context, change_record_buff_t &record,
                                         uint64_t change_id) = 0;

  // Producer-side invariant check for the record format owned by this parser.
  // start_lsn is the ordering position when the source provides one (0 otherwise).
  virtual bool validate_record(const change_record_buff_t &record, uint64_t start_lsn) const = 0;

 protected:
  // Build the worker-facing result from consumed bytes and failure mode.
  static ChangeApplyResult make_result(const change_record_buff_t &record, size_t parsed_bytes, bool permanent_failure,
                                       stale_reason_t stale_reason);

  // Reset the fields shared by all record formats before applying a record.
  static void reset_context(Rapid_load_context &context);

  // reset_context() plus the row-image fields carried by a buffered record.
  static void prepare_context(Rapid_load_context &context, change_record_buff_t &record, uint64_t change_id,
                              uint64_t scn);
};

struct SHANNON_ALIGNAS change_candidate_t {
  uint64_t change_id{0};  // process-local unique id; never overload LSN as identity
  uint64_t lsn{0};
  change_record_buff_t record;

  change_candidate_t() = default;

  change_candidate_t(uint64_t id, uint64_t l, change_record_buff_t &&change_rec)
      : change_id(id), lsn(l), record(std::move(change_rec)) {}

  change_candidate_t(const change_candidate_t &) = default;
  change_candidate_t &operator=(const change_candidate_t &) = default;
  change_candidate_t(change_candidate_t &&) = default;
  change_candidate_t &operator=(change_candidate_t &&) = default;
};

inline uint64_t next_buffer_generation() noexcept {
  static std::atomic<uint64_t> counter{0};
  return counter.fetch_add(1, std::memory_order_relaxed) + 1;
}

typedef struct SHANNON_ALIGNAS table_pop_buffer_t {
  static constexpr size_t kMaxCandidates = Ringbuffer<change_candidate_t>::capacity;

  // Multiple client THDs may notify the same table concurrently. This short
  // queue-transfer lock serializes producer queue insertion/watermark publication
  // with coordinator queue removal/accounting, making table-local successful
  // insertion order identical to change_id order. It never covers Rapid apply.
  std::mutex enqueue_mutex;
  Ringbuffer<change_candidate_t> candidates;  // Protected by enqueue_mutex.

  std::atomic<bool> queried{false};        // legacy query hint; retained for compatibility
  std::atomic<bool> pending_flush{false};  // coordinator should flush this table now
  std::atomic<bool> broken{false};         // propagation failed; reload before offload
  std::atomic<bool> detached{false};       // buffer was unloaded/replaced/shut down
  std::atomic<size_t> data_size{0};        // bytes still resident in the ring
  std::atomic<size_t> inflight_size{0};    // bytes handed to / retained by the worker
  std::atomic<uint32_t> publish_fence{0};  // explicit bulk/rebuild publication fence

  // The query barrier is based on change identity, not queue emptiness.  A
  // query waits only for the watermark it captured after acquiring ReadView,
  // so continuous OLTP traffic cannot starve a Rapid query.
  std::atomic<uint64_t> enqueued_change_id{0};
  std::atomic<uint64_t> applied_change_id{0};
  // Identifies this incarnation; see next_buffer_generation().
  const uint64_t generation{next_buffer_generation()};
  mutable std::mutex barrier_mutex;
  std::condition_variable barrier_cv;

  bool has_pending() const noexcept {
    return broken.load(std::memory_order_acquire) || publish_fence.load(std::memory_order_acquire) > 0 ||
           applied_change_id.load(std::memory_order_acquire) < enqueued_change_id.load(std::memory_order_acquire) ||
           data_size.load(std::memory_order_acquire) > 0 || inflight_size.load(std::memory_order_acquire) > 0;
  }
} table_pop_buffer;

class Populator : public MemoryObject {
 public:
  enum class TablePropagationWaitResult : uint8_t { APPLIED = 0, PENDING, BROKEN, GONE };

  /**
   * Query-side physical propagation barrier.
   *
   * required_change_id is captured only after the primary InnoDB ReadView has
   * been acquired.  A Rapid scan may start once every table has physically
   * resolved through that watermark; later DML is intentionally not chased.
   */
  struct PropagationBarrier {
    enum class State : uint8_t { READY = 0, PENDING, BROKEN, GONE };
    State state{State::READY};
    uint64_t required_change_id{0};
    uint64_t applied_change_id{0};
    uint64_t buffer_generation{0};

    bool needs_wait() const noexcept { return state == State::PENDING; }
  };

  /**
   * Whether the log pop main thread is active or not. true is alive, false dead.
   */
  static bool active();

  /**
   * To launch log pop main thread.
   */
  static void start();

  // Stack-owned preparation for one load operation; THD/TABLE remain borrowed.
  struct LoadState {
   private:
    friend class Populator;
    THD *thd{nullptr};
    TABLE *table{nullptr};
    CopyInfoMode mode{CopyInfoMode::NOTIFICATION};
    BinlogPosition baseline;
  };

  // Call before copying rows, then start(state) after publishing the loaded table.
  // Keep propagation_mode_mutex shared and the source MDL until start returns;
  // the state borrows THD/TABLE and must not outlive the load operation.
  static const char *prepare_load(THD *thd, TABLE *table, LoadState &state, bool partial_load = false);
  static const char *start(const LoadState &state);

  /**
   * To stop log pop main thread.
   */
  static void shutdown();

  /**
   * To stop propagation oper for sche table
   */
  static void unload(const table_id_t &table_id);

  /**
   * Send the log buffer to system pop buffer via any type of connection.
   * Such as file handler or socket handler, ect.
   */
  static int write(FILE *file, uint64_t start_lsn, change_record_buff *changed_rec);

  /**
   * To print thread infos.
   */
  static void print_info(FILE *file);

  /**
   * To test whether the table is loaded or not.
   */
  static inline bool is_loaded_table(std::string sch_name, std::string table_name) {
    return get_impl()->is_loaded_table_impl(sch_name, table_name);
  }

  /**
   * Mark a table as query-required and capture the currently enqueued physical
   * change watermark. PENDING is normal asynchronous propagation, not an
   * offload failure. The caller may wait for exactly required_change_id.
   */
  static inline PropagationBarrier request_table_barrier(const table_id_t &table_id) {
    return get_impl()->request_table_barrier_impl(table_id);
  }

  /**
   * Event-driven timed wait used by the query execution boundary. A short
   * timeout lets the caller observe THD kill/shutdown without busy polling.
   */
  // buffer_generation is mandatory on purpose: it used to default to 0, which
  // silently disabled the generation check inside the wait, and one of the two
  // call sites had been omitting it. Pass PropagationBarrier::buffer_generation
  // from the barrier this watermark came from.
  static inline TablePropagationWaitResult wait_table_applied_for(const table_id_t &table_id,
                                                                  uint64_t required_change_id, uint64_t wait_ms,
                                                                  uint64_t buffer_generation) {
    return get_impl()->wait_table_applied_for_impl(table_id, required_change_id, wait_ms, buffer_generation);
  }

  /**
   * Compatibility wrapper for old callers. New query code must use the barrier
   * API so normal PENDING state is not confused with BROKEN.
   */
  static inline bool mark_table_required(const table_id_t &table_id) {
    return get_impl()->mark_table_required_impl(table_id);
  }

 public:
  // Internal implementation interface
  class Impl {
   public:
    virtual ~Impl() = default;

    /**
     * Whether the log pop main thread is active or not. true is alive, false dead.
     */
    virtual bool active_impl() = 0;

    /**
     * To launch log pop main thread.
     */
    virtual void start_impl() = 0;

    /**
     * To stop propagation oper for sche table
     */
    virtual void unload_impl(const table_id_t &table_id) = 0;

    /**
     * To stop log pop main thread.
     */
    virtual void end_impl() = 0;

    /**
     * Send the log buffer to system pop buffer via any type of connection.
     * Such as file handler or socket handler, ect.
     */
    virtual int write_impl(FILE *file, uint64_t start_lsn, change_record_buff *changed_rec) = 0;

    /**
     * To print thread infos.
     */
    virtual void print_info_impl(FILE *file) = 0;

    /**
     * To test table is loaded or not.
     */
    virtual bool is_loaded_table_impl(std::string sch_name, std::string table_name) = 0;

    virtual PropagationBarrier request_table_barrier_impl(const table_id_t &table_id) = 0;
    virtual TablePropagationWaitResult wait_table_applied_for_impl(const table_id_t &table_id,
                                                                   uint64_t required_change_id, uint64_t wait_ms,
                                                                   uint64_t buffer_generation) = 0;

    /** Compatibility interface retained for callers not yet migrated. */
    virtual bool mark_table_required_impl(const table_id_t &table_id) = 0;
  };

  // Get implementation instance
  static std::unique_ptr<Impl> &get_impl();

  // Prevent instantiation
  Populator() = delete;
  ~Populator() = delete;

 private:
  static std::unique_ptr<Populator::Impl> m_impl;
};
}  // namespace Populate
}  // namespace ShannonBase
#endif  //__SHANNONBASE_LOG_COMMONS_H__
