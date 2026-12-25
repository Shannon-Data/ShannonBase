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

   The fundmental code for imcs. The chunk is used to store the data which
   transfer from row-based format to column-based format.
*/

#ifndef __SHANNONBASE_POPULATE_H__
#define __SHANNONBASE_POPULATE_H__
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "storage/innobase/include/log0test.h"
#include "storage/innobase/include/mtr0types.h"
#include "storage/innobase/include/rem0types.h"
#include "storage/innobase/include/trx0types.h"

#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/populate/log_change_notification.h"
#include "storage/rapid_engine/populate/log_commons.h"
#include "storage/rapid_engine/trx/transaction.h"

class IB_thread;

namespace ShannonBase {
namespace Populate {
// HeatWave-compatible normal change-propagation triggers:
//   1) periodic batch every 200ms,
//   2) global buffered bytes reaching 64MiB,
//   3) a Rapid query requesting data from a changed table.
// Internal propagation outcomes; primary DML must not fail or wait on these.
enum class PROPAGATION_FAILED : int { WRITE_REJECTED = 1, BUFFER_FULL = 2, ALLOCATION_FAILED = 3 };
constexpr uint64 POP_MAX_WAIT_TIMEOUT{200};  // coordinator periodic batch interval in ms.
constexpr uint64 CHANGE_PROPAGATION_BUFFER_TRIGGER_BYTES = 64ULL * 1024ULL * 1024ULL;

// Coordinator ticks between table-health refreshes (~5s at a 200ms tick).
constexpr uint64 PROPAGATION_HEALTH_REFRESH_TICKS{25};
constexpr uint64 QUERY_PROPAGATION_WAIT_SLICE_MS{200};
constexpr uint64 TABLE_WORKER_IDLE_TIMEOUT = 5000;  // if 5s no incoming new data,the exit the table-level workers.
constexpr uint16_t BATCH_PROCESS_NUM{256};
static constexpr size_t POP_SHARD_COUNT{16};

struct SHANNON_ALIGNAS PopBufferShard {
  mutable std::shared_mutex mutex;
  std::unordered_map<table_id_t, std::shared_ptr<table_pop_buffer_t>> buffers;
};

/**
 * Process-wide change-propagation state, owned behind one accessor rather than
 * free globals so shutdown and tests can reason about its lifetime.
 */
struct PropagationState {
  PopBufferShard shards[POP_SHARD_COUNT];
  std::atomic<uint64> data_size{0};
  std::shared_mutex tables_mutex;
  std::multiset<std::string> tables;
  std::atomic<bool> thread_started{false};
};

PropagationState &propagation_state() noexcept;

inline PopBufferShard &get_pop_shard(table_id_t tid) noexcept {
  return propagation_state().shards[tid & (POP_SHARD_COUNT - 1)];
}

inline bool pop_buff_contains(table_id_t table_id) noexcept {
  auto &shard = get_pop_shard(table_id);
  std::shared_lock<std::shared_mutex> lk(shard.mutex);
  auto it = shard.buffers.find(table_id);
  return it != shard.buffers.end() && it->second && it->second->has_pending();
}

inline bool pop_buff_empty() noexcept {
  for (auto &shard : propagation_state().shards) {
    std::shared_lock<std::shared_mutex> lk(shard.mutex);
    for (const auto &[_, tbuf] : shard.buffers)
      if (tbuf && tbuf->has_pending()) return false;
  }
  return true;
}

inline size_t pop_buff_table_count() noexcept {
  size_t n{0};
  for (auto &shard : propagation_state().shards) {
    std::shared_lock<std::shared_mutex> lk(shard.mutex);
    for (const auto &[_, tbuf] : shard.buffers)
      if (tbuf && tbuf->has_pending()) ++n;
  }
  return n;
}

struct ResourceSnapshot {
  size_t buffers{0}, ring_storage_bytes{0}, queued_bytes{0}, inflight_bytes{0};
  size_t logical_workers{0}, physical_workers{0}, ready_tables{0}, running_tables{0};
};

ResourceSnapshot resource_snapshot();

size_t get_populator_worker_thread_count() noexcept;
uint64_t get_populator_worker_pending_bytes() noexcept;
uint64_t get_populator_loop_counter() noexcept;

// Explicit publication fences retained for bulk/rebuild paths. Immediate
// notification DML does not hold a transaction-long table fence: data_size /
// inflight_size cover physical propagation lag, while ACTIVE-version visibility
// is resolved by the primary InnoDB ReadView.
void BeginCommittedTransactionPublish(const std::vector<table_id_t> &table_ids);
void EndCommittedTransactionPublish(const std::vector<table_id_t> &table_ids);
// Mark each table's propagation buffer broken, and durably revoke any fast
// recovery proof for it so a restart reloads from the primary instead of
// fast-restoring an image this instance could not certify.
void QuarantinePropagationTable(table_id_t table_id) noexcept;
void QuarantinePropagationTables(const std::vector<table_id_t> &table_ids);

// A broken table requires a reload before propagation can resume.
bool IsPropagationBroken(table_id_t table_id) noexcept;

class PopulatorImpl : public Populator::Impl {
 public:
  bool active_impl() override;
  void start_impl() override;
  void unload_impl(const table_id_t &table_id) override;
  void end_impl() override;

  // Queue a detached change locally. COMMITTED_BINLOG retains the record on
  // BUFFER_FULL so its reader can retry without blocking the primary writer.
  int write_impl(FILE *to, uint64_t start_lsn, change_record_buff *changed_rec) override;

  void print_info_impl(FILE *file) override;
  bool is_loaded_table_impl(std::string sch_name, std::string table_name) override;

  // Capture the table's enqueue watermark and request a flush for the reader.
  Populator::PropagationBarrier request_table_barrier_impl(const table_id_t &table_id) override;
  Populator::TablePropagationWaitResult wait_table_applied_for_impl(const table_id_t &table_id,
                                                                    uint64_t required_change_id, uint64_t wait_ms,
                                                                    uint64_t buffer_generation) override;
  bool mark_table_required_impl(const table_id_t &table_id) override;
};
}  // namespace Populate
}  // namespace ShannonBase
#endif  //__SHANNONBASE_POPULATE_H__
