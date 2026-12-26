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

   Copyright (c) 2026, Shannon Data AI and/or its affiliates.

   Committed binary-log change propagation.
*/
/*
 * COMMITTED_BINLOG propagation:
 *   DML hooks -> activity hint and logging coverage checks (no row capture).
 *   after_commit -> monotone, authoritative committed binlog position.
 *   background reader -> complete transactions -> EnqueueRowChange -> apply.
 *   publication -> one SCN after every affected table has applied; AP queries
 *                  wait for their captured commit position and pin that view.
 * Source DML never waits for apply or queue space. The reader waits on a full
 * queue. Periodic (200 ms), backlog (64 MiB), and query-demand triggers apply.
 *
 * Requires ROW/FULL logging, strict durability, ordered commits, a primary key,
 * and full-table loads. FK cascades and generated/array columns are unsupported.
 * AP queries require autocommit=1 outside explicit transactions/XA. Oversize
 * transactions, invalid logging, and lost/corrupt logs quarantine the secondary
 * copy: FORCED errors, ON falls back, and reload restores eligibility.
 * Initial limits: sequential transaction decoding/publication, global query
 * synchronization, <=64 MiB decoded transactions and 32-bit file offsets.
 *
 * Public HeatWave documentation establishes asynchronous propagation, query
 * synchronization, stale-table rejection and transaction eligibility. Its
 * private decoder/queue implementation is inferred, not publicly established.
 * References:
 * https://dev.mysql.com/doc/heatwave/en/mys-hw-change-propagation.html
 * https://dev.mysql.com/doc/heatwave/en/heatwave-errors.html (1001, 1142, 1144)
 * https://github.com/Shannon-Data/ShannonBase/issues/924
 */
#ifndef __SHANNONBASE_LOG_BINLOG_PARSER_H__
#define __SHANNONBASE_LOG_BINLOG_PARSER_H__

#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <vector>
#include "storage/rapid_engine/include/rapid_const.h"

class THD;
struct TABLE;
struct LEX;

namespace ShannonBase {
namespace Populate {
struct change_record_buff_t;

bool split_binlog_file(std::string_view name, std::string_view &prefix, uint64_t &sequence) noexcept;

struct BinlogPosition {
  std::string file;
  uint64_t offset{0};
  std::string prefix_digest;

  bool valid() const { return !file.empty() && offset >= 4; }
};

// Cheap local-file identity used to chain binlog verification across batches
// without re-hashing the whole prefix. Populated on POSIX platforms.
struct BinlogFileIdentity {
  uint64_t device{0};
  uint64_t inode{0};
  uint64_t size{0};

  bool valid() const noexcept { return device != 0 || inode != 0; }
};

// One bounded, ordered read of the local binlog. No SQL or replication apply is
// executed. Only complete source transactions at or below committed_end escape.
class BinlogParser {
 public:
  // Identifies which opened source TABLE a decoded row change belongs to.
  struct BinlogTableBinding {
    TABLE *table;          // Opened source handle; stays open for the whole batch.
    table_id_t id;         // Source table id recorded in each change record.
    BinlogPosition floor;  // Earliest binlog position pending for this table.
    const char *db{nullptr};
    const char *name{nullptr};
  };

  // One complete source transaction and the position just past its commit.
  struct BinlogTransaction {
    BinlogPosition end;
    std::vector<change_record_buff_t> changes;
  };

  static bool read_batch(THD *, const std::vector<BinlogTableBinding> &, const BinlogPosition &start,
                         const BinlogPosition &committed_end, std::vector<BinlogTransaction> &,
                         BinlogPosition &assembled_end, const char **failure_reason = nullptr,
                         const std::atomic<bool> *cancel = nullptr, bool recovery = false,
                         BinlogFileIdentity *assembled_identity = nullptr,
                         const BinlogFileIdentity *expected_identity = nullptr) noexcept;

  // True when row changes can be decoded and applied: the table has a primary
  // key, no foreign keys, and no generated or array columns.
  static bool supports(const TABLE *);
};

// Applies complete source transactions to an unpublished restored table.
// The caller holds write-excluding source MDL and discards the image on failure.
class BinlogReplay {
 public:
  static bool replay(THD *, TABLE *, const BinlogPosition &, const std::function<bool(change_record_buff_t &)> &apply);
};

// Shared with the load/capture code: resolve partitions and own off-page bytes
// while the decoded event and TABLE record buffers are still alive.
bool FinalizeBinlogRow(TABLE *, change_record_buff_t &);
// Binlog producer entry: ownership stays with the reader on BUFFER_FULL.
int EnqueueRowChange(change_record_buff_t &) noexcept;

class CommittedBinlog {
 public:
  static const char *check_configuration(THD *, bool for_load = false);
  static bool attach(THD *, TABLE *, const BinlogPosition &baseline);
  static void detach(table_id_t);

  static void shutdown();
  static void notify_dml(THD *, TABLE *, table_id_t) noexcept;

  // Called only from the authoritative after_commit observer. No row capture,
  // allocation, disk I/O, queue-space wait or Rapid transaction participant.
  // after_commit supplies this transaction's end, never get_current_log().
  // With binlog_order_commits=ON the commit stage completes the flush group
  // before followers run this hook, so every preceding transaction is committed.
  static void publish_commit(const char *file, uint64_t offset) noexcept;
  static void notify_source_reset() noexcept;
  static const char *prepare_query(THD *, LEX *, uint64_t &view_scn);
  static uint64_t query_scn(THD *);
  static const char *table_failure_reason(table_id_t);
};
}  // namespace Populate
}  // namespace ShannonBase
#endif
