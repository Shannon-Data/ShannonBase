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

   The fundmental code for imcs optimizer.
*/
#ifndef __SHANNONBASE_EXECUTOR_H__
#define __SHANNONBASE_EXECUTOR_H__

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <vector>

#include "storage/rapid_engine/resource_management/res_mgmt.h"

class THD;
class IB_thread;

namespace ShannonBase {
namespace ResMgmt {
class BoundedMemoryResource;
}

namespace Executor {
class ColumnChunk;
struct DataChunk;

namespace Parallel {

struct MorselRange {
  size_t partition{0};
  size_t begin{0};
  size_t count{0};
};

// Shared scan-range queue, built by the coordinator and then immutable except
// for the claim cursor. A morsel is a physical interval, including rows
// rejected by visibility/filter.
//
// Workers claim ranges dynamically. The queue stores one row range per
// partition and hands out fixed-size slices from a single atomic cursor, so a
// worker that finishes early takes the next slice instead of waiting for the
// slowest pre-split chunk. Static splitting made the tail of an uneven
// partition (visibility, predicates, dictionary misses) run on one thread while
// the rest idled; that whole tail is gone once the slice size, not the
// partition size, bounds the imbalance.
class ParallelScanState {
 public:
  // Claim granularity: small enough that one slow claim cannot strand the rest
  // of the workers, large enough that the claim itself stays noise next to a
  // slice's materialization work.
  static constexpr size_t kClaimRows{4096};

  explicit ParallelScanState(std::pmr::memory_resource *memory) : m_ranges(memory) {}

  // Records [0, rows) of one partition. Partitions must be added once each.
  // Every partition starts on a kClaimRows boundary of the global cursor. The
  // cursor advances by a fixed kClaimRows per claim, so a partition whose size
  // is not a multiple of it would otherwise leave the next claim landing in the
  // middle of its neighbour and skip that neighbour's leading rows. The padding
  // is never handed out: NextTask() skips claims that begin past a partition's end.
  void Add(size_t partition, size_t rows) {
    if (rows == 0) return;
    m_ranges.push_back({partition, m_total_rows, rows});
    m_total_rows += (rows + kClaimRows - 1) / kClaimRows * kClaimRows;
  }

  bool NextTask(MorselRange *range) {
    for (;;) {
      const size_t base = m_next.fetch_add(kClaimRows, std::memory_order_relaxed);
      if (base >= m_total_rows) return false;
      // A claim never straddles a partition: a slice that would cross the
      // boundary is cut at it, and the next claim continues in the neighbour.
      const size_t range_index = FindRange(base);
      if (range_index >= m_ranges.size()) return false;

      const auto &entry = m_ranges[range_index];
      const size_t begin = base - entry.start;
      if (begin >= entry.rows) continue;

      *range = {entry.partition, begin, std::min(kClaimRows, entry.rows - begin)};
      return true;
    }
  }

  // Upper bound on how many claims the queue can hand out, which is what a
  // caller needs to decide whether parallel execution is worth starting.
  size_t size() const { return (m_total_rows + kClaimRows - 1) / kClaimRows; }

 private:
  struct Range {
    size_t partition;
    size_t start;  // Global row offset of this partition.
    size_t rows;
  };

  size_t FindRange(size_t row) const {
    size_t low = 0, high = m_ranges.size();
    while (low + 1 < high) {
      const size_t mid = (low + high) / 2;
      if (m_ranges[mid].start <= row)
        low = mid;
      else
        high = mid;
    }
    return m_ranges.empty() ? m_ranges.size() : low;
  }

  std::pmr::vector<Range> m_ranges;
  size_t m_total_rows{0};
  std::atomic<size_t> m_next{0};
};

// Result of one worker's scan of a ParallelSource. kSerialRetry means the
// speculative parallel attempt failed for a recoverable reason (most often a
// budget refusal) and the caller must replay serially; kError is a real
// failure. Cancellation is reported as kSuccess: whoever set `cancelled`
// already owns the error.
enum class ParallelResult : uint8_t { kSuccess, kSerialRetry, kError };

// DuckDB's pull protocol. A local source state returns kHaveMoreOutput when it
// filled the caller's chunk, kFinished at end of input, and kBlocked when it
// cannot make progress right now (synchronous Rapid sources never block).
enum class ParallelResultType : uint8_t { kHaveMoreOutput, kFinished, kBlocked };

// A one-shot completion. The wakeup may arrive before GetData returns,
// after cancellation, or on an unrelated I/O thread.
class PipelineEvent {
 public:
  void Signal();
  void Subscribe(std::function<void()> resume);

 private:
  std::mutex m_mutex;
  bool m_ready{false};
  std::vector<std::function<void()>> m_waiters;
};

// Per-worker execution context, the analogue of DuckDB's ExecutionContext.
// `result` carries terminal errors or a speculative retry request out of
// GetData(); cancellation is observed through `cancelled`.
struct ExecutionContext {
  THD *worker{nullptr};
  ResMgmt::BoundedMemoryResource *memory{nullptr};
  const std::atomic<bool> *cancelled{nullptr};
  ParallelResult result{ParallelResult::kSuccess};

  std::shared_ptr<PipelineEvent> blocked{};
  ParallelResultType BlockOn(std::shared_ptr<PipelineEvent> event) {
    blocked = std::move(event);
    return ParallelResultType::kBlocked;
  }

  inline bool Cancelled() const { return cancelled != nullptr && cancelled->load(std::memory_order_acquire); }
  inline bool Ok() const { return result == ParallelResult::kSuccess; }
  inline void RequestSerialRetry() {
    if (result != ParallelResult::kError) result = ParallelResult::kSerialRetry;
  }
  inline void Fail() { result = ParallelResult::kError; }
};

// Per-worker scan state, the analogue of LocalSourceState. All
// mutable chunks and scratch belong here; the global ParallelSource is
// immutable once workers start.
class LocalSourceState {
 public:
  virtual ~LocalSourceState() = default;

  // Pulls the next batch into `chunk`. Sources initialize `chunk` on first
  // use and clear it before filling it. Terminal failure is recorded in
  // `context.result`; cancellation returns kFinished with kSuccess.
  virtual ParallelResultType GetData(ExecutionContext &context, DataChunk &chunk) = 0;
};

// Shared (global) source state and operator identity, the analogue of
// PhysicalOperator + GlobalSourceState. Immutable SQL metadata is compiled by
// the foreground thread. Workers create their own LocalSourceState through
// CreateLocalState() and pull batches with GetData(). The coordinator must not
// advance a transaction/cursor or release pins until every worker has joined
// and the source is destroyed. Ordinals encode serial input order, including
// build-row fanout at joins.
class ParallelSource {
 public:
  // Transport capacity shared by scan/filter/join sources and their budget estimates.
  static constexpr size_t kBatchRows{1024};

  // Push adapter used by operators that consume batches synchronously. The
  // callback receives a batch that is valid only for the duration of the call.
  using BatchSink = std::function<bool(const DataChunk &)>;

  virtual ~ParallelSource() = default;

  // Upper bound on desired threads for this source, as in
  // GlobalSourceState::MaxThreads(); it is a claim-count bound, not a promise
  // that this many workers will be started.
  virtual size_t MaxThreads() const = 0;

  // Upper bound on the output ordinal range (ShannonBase-specific contract).
  virtual uint64_t MaxOrdinal() const = 0;

  // True when each underlying table row is emitted at most once, as for a base
  // table scan or a filter over one. A join or aggregate can repeat rows.
  virtual bool ProducesUniqueRows() const { return false; }

  // Complete per-worker scratch requirement in bytes (DuckDB has no direct
  // analogue; the allocator accounts for it there).
  virtual size_t LocalStateBytes() const { return 0; }

  // Called once by the coordinator after all workers join and the consumer
  // accepts the complete result. Speculative retries discard pending stats.
  virtual void CommitStats() {}

  virtual std::unique_ptr<LocalSourceState> CreateLocalState(ExecutionContext &context) = 0;

  // Convenience push adapter over CreateLocalState()/GetData(). It exists so
  // consuming operators can keep their synchronous batch callback; the source
  // protocol itself is pull-based.
  ParallelResult Execute(THD *worker, ResMgmt::BoundedMemoryResource *memory, const std::atomic<bool> &cancelled,
                         const BatchSink &sink);

 protected:
  bool m_test_budget_refusal{false};
};

/**
 * A source whose rows are an immutable, memory-resident block can be read more
 * than once, by any thread, in any order. Operators that rescan their input
 * once per outer row (nested loop join) need that: ParallelSource::GetData() is
 * one-shot by contract, so a plain source cannot be re-entered.
 *
 * ScanRange() appends block rows [from, from + count) into caller-owned chunks
 * that the caller bound to the same fields the source was created with.
 * Implementations are read-only and thread-safe.
 */
class ReplayableSource {
 public:
  virtual ~ReplayableSource() = default;
  virtual size_t RowCount() const = 0;
  virtual bool ScanRange(size_t from, size_t count, std::pmr::vector<ColumnChunk> &chunks) = 0;
};

// A worker costs a thread, an admission slot and its own scratch, and that cost
// does not shrink with the input: the same fixed work is paid on a 100k-row
// build as on a 10M-row one. Entering the parallel phase is only worth it when
// every worker gets enough input to amortise it.
inline constexpr size_t kMinWindowsPerWorker{4};

// The session setting is a ceiling. A small source can still use a smaller
// team. MaxOrdinal is inclusive and the last claim may be only partly full.
inline size_t WorkersForSource(const ParallelSource &source, size_t limit) {
  constexpr uint64_t rows_per_worker = kMinWindowsPerWorker * ParallelSource::kBatchRows;
  const uint64_t last = source.MaxOrdinal();
  const uint64_t by_rows = last / rows_per_worker + (last % rows_per_worker == rows_per_worker - 1);
  return std::min<uint64_t>({limit, source.MaxThreads(), std::max<uint64_t>(1, by_rows)});
}

// Session-configured worker limit (capped by hardware), the analogue of a
// pipeline's MaxThreads(THD*).
unsigned MaxThreads(THD *thd);

// Background workers cannot run in a user AP group or on AUTO's TP cores.
inline bool WorkersAllowed(ResMgmt::IsolationMode mode) {
  return mode != ResMgmt::IsolationMode::AUTO && mode != ResMgmt::IsolationMode::STRICT_CPU;
}

void RegisterParallelThreads();
// Uses the same os_thread_create / IB_thread / internal THD lifecycle as
// change propagation. The statement joins parked workers at teardown.
// Only the coordinator raises the statement error.
enum class ScheduleResult { kSuccess, kRetry, kError };
using WorkerTask = std::function<const char *(size_t, THD *, const std::atomic<bool> &)>;

// Each slot owns its continuation. A blocked slot can resume on another
// worker, so keep mutable state on the slot and never capture a worker THD.
class PipelineScheduler {
 public:
  using Task = std::function<ParallelResultType(size_t, ExecutionContext &)>;

  explicit PipelineScheduler(size_t tasks) : m_queue(std::make_shared<Queue>(tasks)) {}
  ParallelResult Drain(ExecutionContext &context, const Task &task);

 private:
  struct Queue {
    explicit Queue(size_t count) : ready(count), pending(count), remaining(count) {
      for (size_t i = 0; i < count; ++i) ready[i] = i;
    }

    void Push(size_t slot) {
      // A slot is either queued, executing or subscribed to one event.
      ready[(head + pending++) % ready.size()] = slot;
    }

    void Enqueue(size_t slot) {
      std::lock_guard lock(mutex);
      Push(slot);
      available.notify_one();
    }

    std::mutex mutex;
    std::condition_variable available;
    std::vector<size_t> ready;

    size_t head{0}, pending{0}, remaining{0};
    ParallelResult result{ParallelResult::kSuccess};
  };
  std::shared_ptr<Queue> m_queue;
};

// Owns the parked worker threads shared between WorkerScheduler dispatches. One
// generation runs one WorkerTask across `active` slots; the coordinator waits
// on done_cv and workers wait on launch_cv between phases.
class PipelineWorkers {
 public:
  PipelineWorkers(THD *owner, size_t count);
  ~PipelineWorkers();

  void Fail(const char *message, uint code = 0);
  void Worker(size_t index);
  void Join();

  THD *const coordinator{nullptr};
  const size_t workers{0};

  std::unique_ptr<IB_thread[]> threads;
  size_t started{0}, active{0};
  bool reuse_traced{false};

  std::atomic<bool> cancelled{false};
  std::mutex mutex;
  std::condition_variable launch_cv, done_cv;

  size_t generation{0}, finished{0};
  bool stopping{false}, final_phase{false};
  const WorkerTask *task{nullptr};
  uint error_code{0};
  std::array<char, 512> error{};
};

// Admission covers a dispatch. Between pipelines the statement may park
// the underlying threads. Both Run and Finish wait for all callbacks.
// Tasks must never wait on locks held by the coordinating statement.
class WorkerScheduler {
 public:
  WorkerScheduler(THD *coordinator, const ResMgmt::WorkGovernor::WorkerLease &lease);
  ~WorkerScheduler() = default;

  ScheduleResult Run(const WorkerTask &task) { return Dispatch(task, false); }
  ScheduleResult Finish(const WorkerTask &task) { return Dispatch(task, true); }

  static ScheduleResult ScheduleParallel(THD *coordinator, size_t workers, const WorkerTask &work);
  // Reuse admission across sequential phases. The caller retains the lease until
  // all phases finish; this overload never reacquires slots or returns kRetry.
  static ScheduleResult ScheduleParallel(THD *coordinator, const ResMgmt::WorkGovernor::WorkerLease &admission,
                                         const WorkerTask &work);

 private:
  std::shared_ptr<PipelineWorkers> m_state;
  size_t m_workers{0};
  bool m_reusable{false};
  ScheduleResult Dispatch(const WorkerTask &task, bool final);
};
}  // namespace Parallel
}  // namespace Executor
}  // namespace ShannonBase
#endif  //__SHANNONBASE_EXECUTOR_H__
