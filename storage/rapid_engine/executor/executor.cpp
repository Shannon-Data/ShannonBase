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
#include "storage/rapid_engine/executor/executor.h"
#include "storage/rapid_engine/executor/iterators/iterator.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <optional>
#include <thread>

#include "mysql/psi/mysql_thread.h"
#include "sql/debug_sync.h"
#include "sql/sql_base.h"
#include "sql/sql_class.h"
#include "sql/sql_thd_internal_api.h"
#include "storage/innobase/include/os0thread-create.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"
#include "storage/rapid_engine/trx/transaction.h"

namespace ShannonBase {
namespace Executor {
namespace Parallel {
namespace {
// Rapid owns this instrument. A default-constructed mysql_pfs_key_t would
// incorrectly add it to InnoDB's startup key-registration count, before Rapid
// initializes. Wrap the registered PSI key only when creating a native thread.
PSI_thread_key parallel_thread_key;
std::once_flag thread_registration;
}  // namespace

ParallelResult ParallelSource::Execute(THD *worker, ResMgmt::BoundedMemoryResource *memory,
                                       const std::atomic<bool> &cancelled, const BatchSink &sink) {
  // Cancellation is not this source's failure: whoever set `cancelled` already
  // recorded the error that ScheduleParallel reports, so report success here.
  if (cancelled.load(std::memory_order_acquire)) return ParallelResult::kSuccess;
#ifndef NDEBUG
  // Test-only hook; keep it off the production path. A refusal is reported the
  // same way a real one is: this source requests a serial replay.
  if (m_test_budget_refusal) return ParallelResult::kSerialRetry;
#endif
  ExecutionContext context{worker, memory, &cancelled, ParallelResult::kSuccess};
  DataChunk chunk(memory);
  // Operator bodies mostly use non-throwing allocation, but reserve()/push_back()
  // on a pmr vector and Reservation's constructor throw when the worker's budget
  // is refused. Left to unwind, that skipped the retry check below and turned a
  // budget refusal into a hard query error. Anything that is not a budget
  // refusal keeps propagating to ScheduleParallel.
  try {
    auto local = CreateLocalState(context);
    if (!local && context.Ok()) context.Fail();
    while (context.Ok() && !context.Cancelled()) {
      const auto result = local->GetData(context, chunk);
      if (!context.Ok() || result == ParallelResultType::kFinished) break;
      if (result == ParallelResultType::kBlocked) {
        // This synchronous adapter has no wake-up event. Abandon the
        // speculative pipeline instead of spinning or publishing a prefix.
        context.RequestSerialRetry();
        break;
      }
      if (sink && sink(chunk)) context.Fail();
    }
  } catch (const std::bad_alloc &) {
    if (!memory->budget_refused()) throw;
    context.RequestSerialRetry();
  }
  if (cancelled.load(std::memory_order_acquire)) return ParallelResult::kSuccess;
  // The flag is sticky: last_failure() would be erased by any allocation that
  // succeeded between the refusal and this return, losing the serial retry.
  if (!context.Ok() && memory->budget_refused()) return ParallelResult::kSerialRetry;
  return context.result;
}

void RegisterParallelThreads() {
#ifdef UNIV_PFS_THREAD
  std::call_once(thread_registration, [] {
    // PSI_FLAG_AUTO_SEQNUM formats the OS name as "<os_name>-%d", so the OS name
    // has to leave room for the suffix: it must be shorter than
    // PFS_MAX_OS_NAME_LENGTH - 3 (13). "rapid_worker" is 12 characters, which
    // fits; a longer name aborts the server in register_thread_class().
    PSI_thread_info info[] = {{&parallel_thread_key, "parallel_worker", "rapid_worker",
                               PSI_FLAG_THREAD_SYSTEM | PSI_FLAG_AUTO_SEQNUM, 0, PSI_DOCUMENT_ME}};
    mysql_thread_register("rapid", info, 1);
  });
#endif
}

ScheduleResult ScheduleParallel(THD *coordinator, size_t workers, const WorkerTask &work) {
  if (!coordinator || !workers) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid parallel executor requires a coordinator and 1+ workers");
    return ScheduleResult::kError;
  }
  // Capacity belongs to the running process, so an oversized request is
  // clamped: refusing would turn a busy machine into a failed query.
  workers = std::min<size_t>(workers, SHANNON_HARDWARE_WORKERS);
  auto admission = ResMgmt::work_governor().try_acquire_parallel_workers(workers);
  if (!admission) return ScheduleResult::kRetry;
  return ScheduleParallel(coordinator, admission, work);
}

ScheduleResult ScheduleParallel(THD *coordinator, const ResMgmt::WorkGovernor::WorkerLease &admission,
                                const WorkerTask &work) {
  return WorkerTeam(coordinator, admission).Finish(work);
}

struct WorkerTeam::State {
  State(THD *owner, size_t count) : coordinator(owner), workers(count), threads(new(std::nothrow) IB_thread[count]) {}

  THD *const coordinator;
  const size_t workers;
  std::unique_ptr<IB_thread[]> threads;
  size_t started{0};
  std::atomic<bool> cancelled{false};
  std::mutex mutex;
  std::condition_variable launch_cv, done_cv;
  size_t generation{0}, finished{0};
  bool stopping{false}, final_phase{false};
  const WorkerTask *task{nullptr};
  uint error_code{0};
  std::array<char, 512> error{};

  void Fail(const char *message, uint code = 0) {
    std::lock_guard lock(mutex);
    if (error[0]) return;
    std::snprintf(error.data(), error.size(), "%s", (message && *message) ? message : "Rapid parallel worker failed");
    error_code = code;
    cancelled.store(true, std::memory_order_release);
    done_cv.notify_one();
  }

  void Worker(size_t index) {
    THD *worker{nullptr};
    std::optional<ResMgmt::WorkerRegistration> registration;
    try {
      registration.emplace();
      worker = create_internal_thd();
      if (!worker) {
        Fail("Rapid parallel worker could not create its internal THD");
        return;
      }
      worker->system_thread = SYSTEM_THREAD_BACKGROUND;
      worker->store_globals();
      size_t seen{0};
      for (;;) {
        thd_proc_info(worker, "Rapid parallel pipeline: waiting for launch");
        std::unique_lock lock(mutex);
        launch_cv.wait(lock, [&] { return stopping || generation != seen; });
        if (stopping || cancelled.load(std::memory_order_acquire)) break;
        seen = generation;
        const WorkerTask *current = task;
        lock.unlock();

        thd_proc_info(worker, "Rapid parallel pipeline: executing");
        const char *message = (*current)(index, worker, cancelled);
        if (worker->is_error()) {
          Fail(worker->get_stmt_da()->message_text(), worker->get_stmt_da()->mysql_errno());
          break;
        }
        if (message) {
          Fail(message);
          break;
        }
        lock.lock();
        if (final_phase) break;
        if (++finished == workers) done_cv.notify_one();
      }
    } catch (const std::bad_alloc &) {
      Fail("Rapid parallel worker exhausted its memory share");
    } catch (...) {
      Fail("Rapid parallel worker failed");
    }
    try {
      if (worker) {
        Transaction::free_trx_from_thd(worker);
        close_thread_tables(worker);
        worker->mdl_context.release_transactional_locks();
        destroy_internal_thd(worker);
      }
    } catch (...) {
      Fail("Rapid parallel worker failed during teardown");
    }
    std::lock_guard lock(mutex);
    if (final_phase && ++finished == workers) done_cv.notify_one();
  }

  void Join() {
    if (!started) return;
    {
      std::lock_guard lock(mutex);
      stopping = true;
    }
    launch_cv.notify_all();
    for (size_t index = 0; index < started; ++index) threads[index].join();
    started = 0;
  }

  ~State() { Join(); }
};

WorkerTeam::WorkerTeam(THD *coordinator, const ResMgmt::WorkGovernor::WorkerLease &lease)
    : m_state(new(std::nothrow) State(coordinator, std::min<size_t>(lease.size(), SHANNON_HARDWARE_WORKERS))) {}

WorkerTeam::~WorkerTeam() = default;

ScheduleResult WorkerTeam::Run(const WorkerTask &task) { return Dispatch(task, false); }

ScheduleResult WorkerTeam::Finish(const WorkerTask &task) { return Dispatch(task, true); }

ScheduleResult WorkerTeam::Dispatch(const WorkerTask &task, bool final) {
  if (!m_state || !m_state->threads || !m_state->workers || !m_state->coordinator || m_state->stopping) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid could not reserve its parallel worker slots");
    return ScheduleResult::kError;
  }
  auto &state = *m_state;
  THD *coordinator = state.coordinator;
  if (state.started == 0) {
    RegisterParallelThreads();
    for (size_t index = 0; index < state.workers; ++index) {
      try {
        state.threads[index] =
            os_thread_create(mysql_pfs_key_t(parallel_thread_key), 0, [&state, index] { state.Worker(index); });
        state.threads[index].start();
      } catch (...) {
        state.Fail("Rapid could not start a parallel worker thread");
        break;
      }
      ++state.started;
      RAPID_COUNT(query_parallel_workers_total, 1);
    }
    DEBUG_SYNC(coordinator, "rapid_parallel_workers_started");
  }
  {
    // The callback and its captures stay alive until all workers reach the
    // phase boundary or Join completes. A generation prevents lost wakeups.
    std::unique_lock lock(state.mutex);
    state.task = &task;
    state.finished = 0;
    state.final_phase = final;
    ++state.generation;
    if (coordinator->killed) state.cancelled.store(true, std::memory_order_release);
    state.launch_cv.notify_all();
    while (state.finished < state.workers && !state.cancelled.load(std::memory_order_acquire)) {
      // KILL QUERY does not notify this condition variable.
      state.done_cv.wait_for(lock, std::chrono::milliseconds(10));
      if (coordinator->killed) state.cancelled.store(true, std::memory_order_release);
    }
  }
  if (final || state.cancelled.load(std::memory_order_acquire)) state.Join();
  if (coordinator->killed) {
    coordinator->send_kill_message();
    return ScheduleResult::kError;
  }
  if (!final && !state.cancelled.load(std::memory_order_acquire)) return ScheduleResult::kSuccess;
  if (state.error[0]) {
    if (state.error_code == 0)
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), state.error.data());
    else
      my_message(state.error_code, state.error.data(), MYF(0));
    return ScheduleResult::kError;
  }
  return ScheduleResult::kSuccess;
}
}  // namespace Parallel
}  // namespace Executor
}  // namespace ShannonBase
