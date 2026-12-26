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
#include "storage/rapid_engine/populate/log_binlog.h"
#include "storage/rapid_engine/utils/background_session.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string_view>
#include <thread>
#include <unordered_map>

#include "include/scope_guard.h"
#include "sql/binlog.h"
#include "sql/binlog/decompressing_event_object_istream.h"
#include "sql/binlog_reader.h"
#include "sql/debug_sync.h"
#include "sql/field.h"
#include "sql/log_event.h"
#include "sql/rpl_utility.h"
#include "sql/sql_base.h"
#include "sql/sql_class.h"
#include "sql/table.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/populate/log_propagation.h"
#include "storage/rapid_engine/utils/binlog_position.h"
#ifdef SHANNON_POSIX_PLATFORM
#include <sys/stat.h>
#endif

#include "sql/log.h"
#include "sql/mysqld.h"
#include "sql/rpl_filter.h"
#include "sql/sql_lex.h"
#include "sql/xa.h"
#include "storage/innobase/include/os0thread-create.h"
#include "storage/innobase/include/srv0srv.h"
#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/imcs/table0persistence.h"
#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/populate/log_change_notification.h"
#include "storage/rapid_engine/populate/log_copy_info.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Populate {
bool split_binlog_file(std::string_view name, std::string_view &prefix, uint64_t &sequence) noexcept {
  const auto dot = name.rfind('.');
  if (dot == std::string::npos) return false;

  prefix = name.substr(0, dot);
  const auto *begin = name.data() + dot + 1;
  const auto *end = name.data() + name.size();
  if (begin == end) return false;

  const auto result = std::from_chars(begin, end, sequence);
  return result.ec == std::errc{} && result.ptr == end;
}

namespace {
using namespace mysql::binlog::event;
using Position = BinlogPosition;
constexpr size_t kBinlogReaderBufferSize = 64 * SHANNON_MB;
constexpr const char *kAllocationFailure = "binlog reader allocation or decoding failed; unload and reload the table";

std::string basename(const char *file) { return std::filesystem::path(file).filename().string(); }

bool position_before(const Position &lhs, const Position &rhs) {
  if (lhs.file == rhs.file) return lhs.offset < rhs.offset;

  std::string_view lhs_prefix, rhs_prefix;
  uint64_t lhs_sequence{0}, rhs_sequence{0};
  if (!split_binlog_file(lhs.file, lhs_prefix, lhs_sequence) ||
      !split_binlog_file(rhs.file, rhs_prefix, rhs_sequence) || lhs_prefix != rhs_prefix)
    return false;
  return lhs_sequence < rhs_sequence;
}

bool covered(const Position &floor, const std::string &file, uint64_t offset) {
  if (file == floor.file) return offset <= floor.offset;

  std::string_view file_prefix, floor_prefix;
  uint64_t file_sequence{0}, floor_sequence{0};
  if (!split_binlog_file(file, file_prefix, file_sequence) ||
      !split_binlog_file(floor.file, floor_prefix, floor_sequence) || file_prefix != floor_prefix)
    return false;
  return file_sequence < floor_sequence;
}

BinlogFileIdentity file_identity(const char *path) noexcept {
  BinlogFileIdentity identity;
#ifdef SHANNON_POSIX_PLATFORM
  struct stat status {};
  if (path != nullptr && ::stat(path, &status) == 0) {
    identity.device = static_cast<uint64_t>(status.st_dev);
    identity.inode = static_cast<uint64_t>(status.st_ino);
    identity.size = static_cast<uint64_t>(status.st_size);
  }
#else
  (void)path;
#endif
  return identity;
}

// Field::unpack is the server's same-schema row decoder. Images and off-page
// values are detached before releasing the event's storage.
bool unpack(TABLE *table, table_def &definition, const MY_BITMAP *columns, const uchar *&cursor, const uchar *end,
            uchar *destination, change_record_buff_t::off_page_data_t &offpage) {
  if (!definition.is_valid() || definition.size() != table->s->fields || columns->n_bits != definition.size() ||
      !bitmap_is_set_all(columns))
    return false;

  const size_t null_bytes = (definition.size() + 7) / 8;
  if (static_cast<size_t>(end - cursor) < null_bytes) return false;

  const uchar *nulls = cursor;
  cursor += null_bytes;
  std::memcpy(table->record[0], table->s->default_values, table->s->rec_buff_length);
  for (uint i = 0; i < definition.size(); ++i) {
    auto *field = table->field[i];
    if (definition.binlog_type(i) != field->binlog_type()) return false;

    if (nulls[i / 8] & (1U << (i % 8))) {
      if (!field->is_nullable()) return false;

      field->set_null();
      continue;
    }
    field->set_notnull();

    std::array<uchar, 16> prefix{};
    std::memcpy(prefix.data(), cursor, std::min<size_t>(end - cursor, prefix.size()));
    const uint32 length = definition.calc_field_size(i, prefix.data());
    if (length == UINT_MAX || length > static_cast<uint64_t>(end - cursor)) return false;

    const bool large_object = field->is_flag_set(BLOB_FLAG) || field->real_type() == MYSQL_TYPE_JSON ||
                              field->real_type() == MYSQL_TYPE_GEOMETRY || field->real_type() == MYSQL_TYPE_VECTOR;
    if (!large_object && length > field->pack_length()) return false;

    const uchar *next = field->unpack(field->field_ptr(), cursor, definition.field_metadata(i));
    if (!next || next != cursor + length) return false;

    cursor = next;

    // Blob pointers produced by unpack reference event bytes; retain owned data
    // before another row or compressed event reuses that storage.
    if (field->is_flag_set(BLOB_FLAG) || field->real_type() == MYSQL_TYPE_JSON ||
        field->real_type() == MYSQL_TYPE_GEOMETRY || field->real_type() == MYSQL_TYPE_VECTOR) {
      auto *blob = static_cast<Field_blob *>(field);
      const size_t bytes = blob->get_length();
      auto data = std::shared_ptr<uchar[]>(new uchar[bytes ? bytes : 1]);
      if (bytes) std::memcpy(data.get(), blob->get_blob_data(), bytes);

      offpage.emplace(i, std::make_pair(bytes, std::move(data)));
    }
  }

  std::memcpy(destination, table->record[0], table->s->rec_buff_length);
  return true;
}
}  // namespace

bool BinlogParser::supports(const TABLE *table) {
  // FK cascades are executed inside InnoDB and are not independent child row
  // events. Generated/array columns need an image reconstruction contract.
  if (!table || table->s->primary_key == MAX_KEY || table->s->foreign_keys || table->s->foreign_key_parents)
    return false;

  for (uint i = 0; i < table->s->fields; ++i)
    if (table->field[i]->gcol_info || table->field[i]->is_array()) return false;

  return true;
}

bool FinalizeBinlogRow(TABLE *table, change_record_buff_t &record) {
#ifndef NDEBUG
  record.m_schema_name = table->s->db.str;
  record.m_table_name = table->s->table_name.str;
#endif
  // The decoder leaves the current/after image in record[0]. MySQL's update
  // partition resolver requires that exact buffer as new_data.
  return !table->part_info || resolve_change_partitions(table, record, record.m_buff0.get(), table->record[0]);
}

bool BinlogParser::read_batch(THD *thd, const std::vector<BinlogTableBinding> &bindings, const Position &start,
                              const Position &committed_end, std::vector<BinlogTransaction> &batch,
                              Position &assembled_end, const char **failure_reason, const std::atomic<bool> *cancel,
                              bool recovery, BinlogFileIdentity *assembled_identity,
                              const BinlogFileIdentity *expected_identity) noexcept {
  if (failure_reason)
    *failure_reason =
        "Change propagation failed: missing, corrupt or unsupported committed binlog input; unload and reload the "
        "table";

  batch.clear();
  if (!thd || !start.valid() || !committed_end.valid() || !mysql_bin_log.is_open()) return false;
  if (position_before(committed_end, start)) return false;

  const auto allocation_failed = [&] {
    batch.clear();
    if (failure_reason) *failure_reason = kAllocationFailure;
    return false;
  };

  struct InputFile {
    std::string name;
    std::string path;
    std::unique_ptr<Binlog_file_reader> reader;
    BinlogFileIdentity identity;
  };

  Position identity;
  std::vector<InputFile> inputs;
  std::ifstream prefix_stream;
  try {
    identity = start;
    assembled_end = start;
    mysql_mutex_lock(mysql_bin_log.get_index_lock());
    auto unlock = create_scope_guard([&] { mysql_mutex_unlock(mysql_bin_log.get_index_lock()); });
    LOG_INFO scan;
    if (mysql_bin_log.find_log_pos(&scan, nullptr, false)) return false;

    while (basename(scan.log_file_name) != start.file)
      if (mysql_bin_log.find_next_log(&scan, false)) return false;

    if (!start.prefix_digest.empty()) {
      prefix_stream.open(scan.log_file_name, std::ios::binary);
      if (!prefix_stream) return false;
    }

    uint64_t offset = start.offset;
    for (;;) {
      if (cancel && cancel->load()) return false;

      DBUG_EXECUTE_IF("rapid_committed_decode_bad_alloc", { throw std::bad_alloc(); });

      std::unique_ptr<Binlog_file_reader> reader(new (std::nothrow) Binlog_file_reader(true, kBinlogReaderBufferSize));
      if (!reader) return allocation_failed();

      if (reader->open(scan.log_file_name, offset)) return false;

      inputs.push_back(
          {basename(scan.log_file_name), scan.log_file_name, std::move(reader), file_identity(scan.log_file_name)});
      if (inputs.back().name == committed_end.file) break;
      if (mysql_bin_log.find_next_log(&scan, false)) return false;

      offset = 4;
    }
  } catch (const std::bad_alloc &) {
    return allocation_failed();
  }

  auto identity_for = [&](const std::string &name) {
    BinlogFileIdentity identity{};
    for (const auto &input : inputs)
      if (input.name == name) {
        identity = input.identity;
        break;
      }
    return identity;
  };

  if (expected_identity != nullptr && expected_identity->valid()) {
    const auto actual = inputs.empty() ? BinlogFileIdentity{} : inputs.front().identity;
    if (!actual.valid() || actual.device != expected_identity->device || actual.inode != expected_identity->inode ||
        actual.size < start.offset)
      return false;
  }

  DBUG_SIGNAL_WAIT_FOR(thd, "rapid_pause_committed_decode", "rapid_decode_opened", "rapid_decode_continue");

  // Open handles preserve file identity across RESET as well as PURGE. Neither
  // hashing nor decoding holds LOCK_index, so rotation can proceed concurrently.
  try {
    if (!start.prefix_digest.empty() && (!Utils::BinlogPositionReader::certify_stream(prefix_stream, identity) ||
                                         identity.prefix_digest != start.prefix_digest))
      return false;
  } catch (const std::bad_alloc &) {
    return allocation_failed();
  }

  struct Map {
    std::shared_ptr<Table_map_log_event> event;
    const BinlogTableBinding *binding;
  };

  std::unordered_map<uint64_t, Map> maps;
  BinlogTransaction transaction;
  size_t transaction_bytes{0}, batch_bytes{0};
  size_t budget = std::min<size_t>(RpdEngineConfig::Configuration().pop_buff_sz_max, 64ULL * SHANNON_MB);

  DBUG_EXECUTE_IF("rapid_committed_small_budget", { budget = SHANNON_MB; });

  bool in_payload{false};
  uint64_t scanned{0};
  for (auto &input : inputs) {
    auto &file = input.name;
    auto &reader = *input.reader;
    uint64_t previous_offset = reader.position();
    binlog::Decompressing_event_object_istream stream(reader);
    stream.set_verify_checksum(true);
    auto grow = stream.get_grow_calculator();
    grow.set_max_size(budget);
    stream.set_grow_calculator(grow);
    auto check_stream = create_scope_guard([&] { (void)stream.has_error(); });
    const bool last = file == committed_end.file;

    while (!last || static_cast<uint64_t>(reader.position()) < committed_end.offset || in_payload) {
      if (thd->killed || (cancel && cancel->load())) return false;

      std::shared_ptr<Log_event> event;
      try {
        stream >> event;
      } catch (const std::bad_alloc &) {
        return allocation_failed();
      }
      if (!event) {
        if (stream.has_error() || last) return false;

        break;
      }

      const uint64_t end_offset = reader.position();
      scanned += end_offset - previous_offset;
      previous_offset = end_offset;
      if (last && end_offset > committed_end.offset) return false;

      bool terminal{false};
      switch (event->get_type_code()) {
        case TRANSACTION_PAYLOAD_EVENT:
          in_payload = true;
          break;
        case TABLE_MAP_EVENT: {
          auto map = std::static_pointer_cast<Table_map_log_event>(event);
          const BinlogTableBinding *binding{nullptr};
          for (const auto &candidate : bindings)
            if (std::strcmp(map->get_db_name(), candidate.table->s->db.str) == 0 &&
                std::strcmp(map->get_table_name(), candidate.table->s->table_name.str) == 0) {
              binding = &candidate;
              break;
            }
          const uint64_t id = static_cast<uint64_t>(map->get_table_id());
          if (binding) {
            try {
              maps[id] = {std::move(map), binding};
            } catch (const std::bad_alloc &) {
              return allocation_failed();
            }
          } else
            maps.erase(id);  // A reused id supersedes even a previously tracked table.
          break;
        }
        case WRITE_ROWS_EVENT:
        case UPDATE_ROWS_EVENT:
        case DELETE_ROWS_EVENT: {
          auto *rows = static_cast<Rows_log_event *>(event.get());
          auto found = maps.find(static_cast<uint64_t>(rows->get_table_id()));
          if (found == maps.end()) break;

          const auto &binding = *found->second.binding;
          if (covered(binding.floor, file, end_offset)) break;

          auto *table = binding.table;
          auto &map = *found->second.event;
          try {
            Table_map_log_event::Optional_metadata_fields optional(map.m_optional_metadata,
                                                                   map.m_optional_metadata_len);
            table_def definition(map.m_coltype, map.m_colcnt, map.m_field_metadata, map.m_field_metadata_size,
                                 map.m_null_bits, map.m_flags, optional.m_vector_dimensionality);
            const uchar *cursor = rows->get_rows_begin(), *end = rows->get_rows_end();
            while (cursor < end) {
              if (thd->killed || (cancel && cancel->load())) return false;

              DBUG_EXECUTE_IF("rapid_committed_row_bad_alloc", { throw std::bad_alloc(); });
              const size_t image_size =
                  DBUG_EVALUATE_IF("rapid_committed_row_image_unavailable", SIZE_MAX, table->s->rec_buff_length);
              change_record_buff_t record(Source::COPY_INFO, image_size);
              if (!record.has_row_image()) return allocation_failed();

              record.m_copy_info_mode = CopyInfoMode::COMMITTED_BINLOG;
              record.m_table_id = binding.id;
              const auto type = event->get_type_code();
              record.m_oper = type == WRITE_ROWS_EVENT    ? change_record_buff_t::OperType::INSERT
                              : type == UPDATE_ROWS_EVENT ? change_record_buff_t::OperType::UPDATE
                                                          : change_record_buff_t::OperType::DELETE;
              if (!unpack(table, definition, rows->get_cols(), cursor, end, record.m_buff0.get(),
                          record.m_offpage_data0))
                return false;

              if (type == UPDATE_ROWS_EVENT && !unpack(table, definition, rows->get_cols_ai(), cursor, end,
                                                       record.m_buff1.get(), record.m_offpage_data1))
                return false;

              if (!FinalizeBinlogRow(table, record)) return false;

              const size_t bytes = record.payload_bytes();
              if (bytes > budget || transaction_bytes > budget - bytes) {
                if (failure_reason)
                  *failure_reason =
                      "Change propagation failed: committed transaction exceeds the reader memory budget; unload and "
                      "reload the table";
                return false;
              }
              transaction_bytes += bytes;
              transaction.changes.push_back(std::move(record));
            }
          } catch (const std::bad_alloc &) {
            return allocation_failed();
          }
          break;
        }
        case XID_EVENT:
          terminal = true;
          break;
        case QUERY_EVENT: {
          auto *query = static_cast<Query_log_event *>(event.get());
          const std::string_view text(query->query, query->q_len);
          if (text == "BEGIN") {
            if (!transaction.changes.empty()) return false;

            maps.clear();
          } else if (text == "COMMIT")
            terminal = true;
          else if (text.starts_with("SAVEPOINT ") || text.starts_with("RELEASE SAVEPOINT ")) {
            // InnoDB rollback-to-savepoint truncates the transaction cache;
            // surviving savepoint markers do not end a committed transaction
            // and must not fail recovery replay.
          } else if (text == "ROLLBACK") {
            transaction.changes.clear();
            terminal = true;
          } else {
            // Source DDL is serialized by MDL and current schema/id validation
            // on every batch. Statement-logged DML is caught by sentinels.
            // XA and mixed-engine savepoint streams have no supported lifecycle.
            if (!transaction.changes.empty() || text.starts_with("XA ") || text.starts_with("ROLLBACK TO "))
              return false;

            terminal = true;
          }
          break;
        }
        case GTID_LOG_EVENT:
        case GTID_TAGGED_LOG_EVENT:
        case ANONYMOUS_GTID_LOG_EVENT:
          if (!transaction.changes.empty()) return false;

          maps.clear();
          break;
        case FORMAT_DESCRIPTION_EVENT:
        case ROTATE_EVENT:
        case STOP_EVENT:
        case PREVIOUS_GTIDS_LOG_EVENT:
        case HEARTBEAT_LOG_EVENT:
        case ROWS_QUERY_LOG_EVENT:
          break;
        case INTVAR_EVENT:
        case RAND_EVENT:
        case USER_VAR_EVENT:
          if (recovery) return false;

          break;
        default:
          return false;
      }
      if (terminal) {
        in_payload = false;
        try {
          transaction.end = {file, end_offset, {}};
          assembled_end = transaction.end;
          batch_bytes += transaction_bytes;
          if (!transaction.changes.empty()) batch.push_back(std::move(transaction));
        } catch (const std::bad_alloc &) {
          return allocation_failed();
        }
        transaction = {};
        maps.clear();
        transaction_bytes = 0;

        if (batch.size() >= 256 || batch_bytes >= budget / 2 || scanned >= budget) {
          if (assembled_identity != nullptr) *assembled_identity = identity_for(assembled_end.file);
          return true;
        }
      }
    }

    if (last) {
      if (in_payload || !transaction.changes.empty()) return false;

      try {
        assembled_end = committed_end;
      } catch (const std::bad_alloc &) {
        return allocation_failed();
      }
      if (assembled_identity != nullptr) *assembled_identity = identity_for(assembled_end.file);
      return true;
    }
  }
  return false;
}

int EnqueueRowChange(change_record_buff_t &record) noexcept { return Populator::write(nullptr, 0, &record); }
}  // namespace Populate
}  // namespace ShannonBase

namespace ShannonBase {
namespace Populate {
namespace {
using Position = BinlogPosition;
using Clock = std::chrono::steady_clock;
// Keep the full byte offset: a transaction can take a binlog beyond 4 GiB
// before rotation. The source hook uses only this allocation-free watermark.
using CommitPosition = std::pair<uint64_t, uint64_t>;

CommitPosition commit_position(const char *file, uint64_t offset) noexcept {
  if (!file || offset < 4) return {};

  std::string_view prefix;
  uint64_t sequence{0};
  if (!split_binlog_file(file, prefix, sequence)) return {};
  return {sequence, offset};
}

CommitPosition commit_position(const Position &pos) { return commit_position(pos.file.c_str(), pos.offset); }

std::string schema_signature(const TABLE *table) {
  std::string result = std::to_string(table->s->rec_buff_length) + '|' + std::to_string(table->s->primary_key);
  for (uint i = 0; i < table->s->fields; ++i) {
    auto *f = table->field[i];
    result += ':' + std::string(f->field_name) + ':' + std::to_string(f->real_type()) + ':' +
              std::to_string(f->pack_length()) + ':' + std::to_string(f->field_length) + ':' +
              std::to_string(f->all_flags()) + ':' + std::to_string(f->charset()->number);
  }
  for (uint k = 0; k < table->s->keys; ++k) {
    const KEY &key = table->key_info[k];
    result +=
        '|' + std::to_string(k) + ':' + std::to_string(key.flags) + ':' + std::to_string(key.user_defined_key_parts);
    for (uint part = 0; part < key.user_defined_key_parts; ++part) {
      const Field *field = key.key_part[part].field;
      result += ':' + (field != nullptr ? std::string(field->field_name) : std::string());
    }
  }

  return result;
}

// Process-wide state shared by the CommittedBinlog API, the after_commit hook
// and the background binlog reader. Catalog fields are guarded by mutex;
// lifecycle operations (attach/detach/shutdown) additionally hold lifecycle.
struct Consumer {
  // One attached source table. generation changes on every attach so queued
  // work and old handles cannot affect a reload of the same table id.
  struct Loaded {
    table_id_t id;
    uint64_t generation;
    std::string db, table;
    std::string schema;                     // Column signature validated before each pass.
    Position floor;                         // Binlog position captured when the table was attached.
    const char *failure_reason{nullptr};    // Quarantine reason, if any.
    Clock::time_point open_failed_since{};  // Start of transient open failure.
  };

  std::recursive_mutex lifecycle;                 // Serializes attach/detach/shutdown/start.
  std::mutex mutex;                               // Guards loaded, cursor, prefix, failure state.
  std::condition_variable cv;                     // Wakes attach/detach and retry waits.
  std::unordered_map<table_id_t, Loaded> loaded;  // Attached source tables.
  IB_thread worker;                               // Background reader thread.
  table_id_t quarantining{0};                     // The single reader is fencing this attachment.
  // stop terminates the worker; fault fences every query; reset distinguishes a
  // source binlog reset from other faults; demand asks the worker for a pass.
  std::atomic<bool> stop{false}, fault{false}, reset{false}, demand{false};

  // Mutex-protected committed binlog position shared by the commit hook, the
  // background propagation reader and query synchronization.
  struct CommitWatermark {
   public:
    CommitPosition load() {
      std::lock_guard lock(mutex);
      return value;
    }

    // Unconditional replacement, used when attaching or restarting a consumer.
    void store(CommitPosition next) {
      std::lock_guard lock(mutex);
      value = next;
    }

    // Publish forward progress only; a late older commit cannot move it back.
    void advance(CommitPosition next) {
      std::lock_guard lock(mutex);
      value = std::max(value, next);
    }

   private:
    std::mutex mutex;
    CommitPosition value{};
  };
  CommitWatermark committed;  // Authoritative watermark from after_commit.
  CommitWatermark assembled;  // Watermark of completely decoded input.

  CommitPosition visible{};     // Last position published to AP queries.
  uint64_t next_generation{0};  // Monotone attachment generation counter.
  uint64_t view_scn{0};         // SCN pinned by publication_pin.

  Position cursor;                        // Next binlog position for the reader.
  BinlogFileIdentity cursor_identity;     // Verified identity of cursor.file on POSIX.
  const char *failure_reason{nullptr};    // Fatal worker failure for queries.
  std::shared_ptr<void> publication_pin;  // Keeps view_scn visible to AP scans.
  std::string prefix;                     // Binlog file prefix for position formatting.
  bool running{false};                    // Worker thread has been started.

  // Coalesce requests without taking the catalog mutex on the commit path.
  // Atomic wait observes requests published before the worker starts waiting.
  void request_work() {
    if (!demand.exchange(true)) demand.notify_one();
  }

  ~Consumer() { CommittedBinlog::shutdown(); }
} consumer;

Position position(CommitPosition value, const std::string &prefix) {
  char suffix[24] = {0};
  std::snprintf(suffix, sizeof(suffix), "%06llu", static_cast<unsigned long long>(value.first));
  return {prefix + suffix, value.second, {}};
}

bool still_loaded(const Consumer::Loaded &entry) {
  std::lock_guard lock(consumer.mutex);
  auto it = consumer.loaded.find(entry.id);
  return it != consumer.loaded.end() && it->second.generation == entry.generation;
}

void quarantine_if_current(const Consumer::Loaded &table, const char *reason = nullptr) {
  std::unique_lock lock(consumer.mutex);
  auto it = consumer.loaded.find(table.id);
  if (it == consumer.loaded.end() || it->second.generation != table.generation) return;
  if (reason) it->second.failure_reason = reason;

  // Keep this generation attached during durable I/O. Other queries and
  // table operations can continue while the reader revokes fast recovery.
  consumer.quarantining = table.id;
  lock.unlock();
  QuarantinePropagationTable(table.id);
  lock.lock();
  consumer.quarantining = 0;
  consumer.cv.notify_all();
}

void quarantine(std::span<const Consumer::Loaded> loaded, const char *reason) {
  for (const auto &table : loaded) quarantine_if_current(table, reason);
  sql_print_warning("Rapid COMMITTED_BINLOG: %s; affected tables require reload", reason);
  consumer.cv.notify_all();
}

const char *global_configuration() {
  if (!mysql_bin_log.is_open()) return "COMMITTED_BINLOG requires an open binary log";

  if (sync_binlog_period != 1 || srv_flush_log_at_trx_commit != 1)
    return "COMMITTED_BINLOG requires sync_binlog=1 and innodb_flush_log_at_trx_commit=1";

  if (!opt_binlog_order_commits) return "COMMITTED_BINLOG requires binlog_order_commits=ON";

  return nullptr;
}

// Row decoding needs a stable definition, not a primary-engine data read.
// MDL_SHARED excludes DDL but is compatible with LOCK TABLES WRITE, so a
// locked unrelated table cannot stall propagation for the whole catalog.
TABLE *open_decode_table(THD *thd, const Consumer::Loaded &entry) {
  const char *db = strmake_root(thd->mem_root, entry.db.c_str(), entry.db.size());
  const char *name = strmake_root(thd->mem_root, entry.table.c_str(), entry.table.size());
  if (db == nullptr || name == nullptr) return nullptr;
  auto *ref = new (thd->mem_root) Table_ref(db, name, TL_READ);
  if (ref == nullptr) return nullptr;
  MDL_REQUEST_INIT(&ref->mdl_request, MDL_key::TABLE, db, name, MDL_SHARED, MDL_TRANSACTION);
  uint count{0};
  if (open_tables(thd, &ref, &count, MYSQL_OPEN_GET_NEW_TABLE | MYSQL_OPEN_IGNORE_FLUSH | MYSQL_OPEN_FORCE_SHARED_MDL))
    return nullptr;

  return ref->table;
}

// One propagation pass. Returns a quarantine reason, or nullptr when the pass
// ended deliberately (stop, retry backoff, or nothing to do).
static const char *committed_binlog_propagation_pass(Utils::BackgroundSession &session,
                                                     const std::vector<Consumer::Loaded> &catalog,
                                                     const Position &start, const std::string &prefix,
                                                     CommitPosition target);

// Returns false when the consumer must be fenced for every query.
static bool committed_binlog_propagation_loop() {
  while (!consumer.stop.load()) {
    consumer.demand.wait(false);
    consumer.demand.store(false);
    if (consumer.stop.load()) return true;

    // Initialize MySQL thread-local state before catalog allocation or DBUG hooks.
    Utils::BackgroundSession session;
    std::vector<Consumer::Loaded> catalog;
    Position start;
    std::string prefix;
    CommitPosition target{};
    try {
      DBUG_EXECUTE_IF("rapid_committed_catalog_bad_alloc", { throw std::bad_alloc(); });
      std::lock_guard lock(consumer.mutex);
      for (const auto &[id, table] : consumer.loaded)
        if (!IsPropagationBroken(id)) catalog.push_back(table);
      start = consumer.cursor;
      prefix = consumer.prefix;
      target = consumer.committed.load();
    } catch (const std::bad_alloc &) {
      return false;
    }

    if (catalog.empty()) continue;
    if (consumer.fault.load()) {
      quarantine(catalog, consumer.reset.load()
                              ? "Source binlog was reset; unload and reload the table"
                              : "Source configuration or commit position is unsupported; unload and reload the table");
      continue;
    }

    if (const char *config_error = global_configuration()) {
      quarantine(catalog, config_error);
      continue;
    }

    if (target <= commit_position(start)) continue;

    if (const char *failure = committed_binlog_propagation_pass(session, catalog, start, prefix, target)) {
      // Ordinary quarantine may allocate for durable invalidation. An allocation
      // failure instead uses the worker's allocation-free terminal fence.
      if (failure == kAllocationFailure) return false;

      quarantine(catalog, failure);
    }
  }
  return true;
}

static const char *committed_binlog_propagation_pass(Utils::BackgroundSession &session,
                                                     const std::vector<Consumer::Loaded> &catalog,
                                                     const Position &start, const std::string &prefix,
                                                     CommitPosition target) {
  // Source metadata is opened BEFORE any apply/queue lock. Never block DDL
  // or unload while holding those locks. Each batch closes its TABLEs.
  if (DBUG_EVALUATE_IF("rapid_committed_reader_stall", true, false)) return nullptr;

  THD *thd = session.thd();
  if (!thd) {
    quarantine(catalog, "cannot create reader session");
    return nullptr;
  }

  auto close_metadata = [&] {
    if (thd->open_tables) close_thread_tables(thd);
    thd->mdl_context.release_statement_locks();
    thd->mdl_context.release_transactional_locks();
  };

  auto metadata_guard = create_scope_guard(close_metadata);
  thd->variables.lock_wait_timeout = 1;
  thd->variables.use_secondary_engine = SECONDARY_ENGINE_OFF;
  // BinlogTableBinding/BinlogTransaction are nested in BinlogParser, so the
  // anonymous-namespace helpers below must qualify them.
  std::vector<BinlogParser::BinlogTableBinding> bindings;
  bool retry{false};
  for (const auto &entry : catalog) {
    TABLE *source = open_decode_table(thd, entry);
    if (!source) {
      bool expired{false};
      {
        std::lock_guard lock(consumer.mutex);
        auto found = consumer.loaded.find(entry.id);
        if (found == consumer.loaded.end() || found->second.generation != entry.generation) continue;

        auto &since = found->second.open_failed_since;
        if (since == Clock::time_point{}) since = Clock::now();

        expired =
            Clock::now() - since >= std::chrono::milliseconds(RpdEngineConfig::Configuration().query_sync_timeout_ms);
      }
      const auto error = thd->get_stmt_da()->mysql_errno();
      if (expired || error == ER_NO_SUCH_TABLE || error == ER_BAD_DB_ERROR) {
        quarantine(std::span(&entry, 1), "source table is missing or unavailable; unload and reload the table");
        thd->clear_error();
        continue;
      }
      retry = true;
      break;
    }
    {
      std::lock_guard lock(consumer.mutex);
      auto found = consumer.loaded.find(entry.id);
      if (found != consumer.loaded.end() && found->second.generation == entry.generation)
        found->second.open_failed_since = {};
    }

    bool source_matches{false};
    try {
      source_matches = source->file->get_table_id() == entry.id && BinlogParser::supports(source) &&
                       schema_signature(source) == entry.schema;
      if (source_matches) bindings.push_back({source, entry.id, entry.floor});
    } catch (const std::bad_alloc &) {
      return kAllocationFailure;
    }

    if (!source_matches) {
      quarantine(std::span(&entry, 1), "source schema or table identity changed");
      continue;
    }
    bitmap_set_all(source->read_set);
    bitmap_set_all(source->write_set);
  }

  if (retry) {
    // Unfinished input remains work even without a new commit. Back off
    // transient metadata failures, then retry with fresh TABLE handles.
    std::unique_lock lock(consumer.mutex);
    consumer.cv.wait_for(lock, std::chrono::milliseconds(20), [] { return consumer.stop.load(); });
    consumer.request_work();
    return nullptr;
  }

  std::vector<BinlogParser::BinlogTransaction> batch;
  Position assembled;
  BinlogFileIdentity assembled_identity;
  BinlogFileIdentity expected_identity;
  {
    std::lock_guard lock(consumer.mutex);
    expected_identity = consumer.cursor_identity;
  }
  const char *failure_reason{nullptr};
  Position committed_end;
  try {
    committed_end = position(target, prefix);
  } catch (const std::bad_alloc &) {
    return kAllocationFailure;
  }

  if (!BinlogParser::read_batch(thd, bindings, start, committed_end, batch, assembled, &failure_reason, &consumer.stop,
                                false, &assembled_identity, &expected_identity)) {
    if (consumer.stop.load()) return nullptr;

    return failure_reason ? failure_reason : "binlog reader allocation or decoding failed";
  }
  // Stamp a bounded batch, enqueue it in source order, and wait once per
  // table. All versions remain behind the publication fence until every
  // participant has applied its entire portion.
  uint64_t last_scn{0};
  std::vector<uint64_t> transaction_scns;
  // Reserve before allocating any SCN so recording ownership cannot throw.
  try {
    DBUG_EXECUTE_IF("rapid_committed_scn_bad_alloc", { throw std::bad_alloc(); });
    transaction_scns.reserve(batch.size());
  } catch (const std::bad_alloc &) {
    return kAllocationFailure;
  }
  auto scn_guard = create_scope_guard([&] {
    for (uint64_t scn : transaction_scns) TransactionCoordinator::instance().abandon_commit_scn(scn);
  });
  std::vector<table_id_t> touched;
  for (auto &transaction : batch) {
    std::vector<table_id_t> transaction_tables;
    try {
      const uint64_t scn = TransactionCoordinator::instance().allocate_scn();
      if (!scn) return kAllocationFailure;
      transaction_scns.push_back(scn);
      last_scn = scn;
      DBUG_EXECUTE_IF("rapid_committed_prepare_bad_alloc", { throw std::bad_alloc(); });

      for (auto &record : transaction.changes) {
        auto found = std::find_if(catalog.begin(), catalog.end(),
                                  [&](const Consumer::Loaded &t) { return t.id == record.m_table_id; });

        if (found == catalog.end() || !still_loaded(*found) || IsPropagationBroken(record.m_table_id)) continue;

        if (std::find(touched.begin(), touched.end(), record.m_table_id) == touched.end())
          touched.push_back(record.m_table_id);

        if (std::find(transaction_tables.begin(), transaction_tables.end(), record.m_table_id) ==
            transaction_tables.end())
          transaction_tables.push_back(record.m_table_id);

        record.m_commit_scn = scn;
        auto table =
            Imcs::Imcs::instance()->get_rpd_table<std::shared_ptr<ShannonBase::Imcs::RpdTable>>(record.m_table_id);
        auto *mgr = table ? table->recovery_manager() : nullptr;

        if (auto *tracker = mgr ? mgr->notifications() : nullptr) {
          record.m_notification_sequence =
              DBUG_EVALUATE_IF("rapid_committed_notify_bad_alloc", 0, tracker->notify(scn));
          if (!record.m_notification_sequence)
            return tracker->disabled() ? "checkpoint notifications disabled; reload required" : kAllocationFailure;
        }
      }

      for (auto id : transaction_tables) {
        auto table = Imcs::Imcs::instance()->get_rpd_table<std::shared_ptr<ShannonBase::Imcs::RpdTable>>(id);
        auto *mgr = table ? table->recovery_manager() : nullptr;
        if (mgr && mgr->notifications()) mgr->notifications()->committed(scn, transaction.end);
      }
    } catch (const std::bad_alloc &) {
      return kAllocationFailure;
    }
  }

  if (DBUG_EVALUATE_IF("rapid_committed_prepare_failure", true, false) && !touched.empty()) {
    quarantine(catalog, "committed batch propagation failed; reload required");
    return nullptr;
  }

  try {
    BeginCommittedTransactionPublish(touched);

    DBUG_EXECUTE_IF("rapid_committed_buffer_bad_alloc", { throw std::bad_alloc(); });
  } catch (const std::bad_alloc &) {
    EndCommittedTransactionPublish(touched);
    return kAllocationFailure;
  }
  // Caller holds consumer.mutex. Pair every post-decode queue operation
  // with the attachment generation: unload/reload can reuse the table id.
  auto current_entry = [&](table_id_t id) {
    auto old = std::find_if(catalog.begin(), catalog.end(), [id](const Consumer::Loaded &t) { return t.id == id; });
    auto now = consumer.loaded.find(id);
    return old != catalog.end() && now != consumer.loaded.end() && old->generation == now->second.generation;
  };

  auto finish_publish = [&] {
    std::lock_guard lock(consumer.mutex);
    std::erase_if(touched, [&](table_id_t id) { return !current_entry(id); });
    EndCommittedTransactionPublish(touched);
  };

  auto release_fence = create_scope_guard(finish_publish);
  // Records own detached row images. Release source metadata before queue
  // admission or apply waits, so SECONDARY_UNLOAD cannot deadlock with them.
  close_metadata();

  if (!touched.empty())
    DBUG_SIGNAL_WAIT_FOR(thd, "rapid_pause_committed_enqueue", "rapid_batch_decoded", "rapid_enqueue_continue");

  auto enqueue_current = [&](change_record_buff_t &record) {
    std::lock_guard lock(consumer.mutex);
    return current_entry(record.m_table_id) ? EnqueueRowChange(record) : SHANNON_SUCCESS;
  };

  const auto stall_timeout = std::chrono::milliseconds(RpdEngineConfig::Configuration().query_sync_timeout_ms);
  auto last_progress = Clock::now();
  bool success{true};

  for (auto &transaction : batch) {
    for (auto &record : transaction.changes) {
      if (!record.m_commit_scn) continue;

      int result;
      uint64_t progress{0};
      while ((result = enqueue_current(record)) == static_cast<int>(PROPAGATION_FAILED::BUFFER_FULL)) {
        if (consumer.stop.load()) return nullptr;

        const auto current = Populator::request_table_barrier(record.m_table_id).applied_change_id;
        if (current != progress) {
          progress = current;
          last_progress = Clock::now();
        }
        if (Clock::now() - last_progress >= stall_timeout) {
          success = false;
          break;
        }
        std::unique_lock lock(consumer.mutex);
        consumer.cv.wait_for(lock, std::chrono::milliseconds(20));
      }

      if (result == static_cast<int>(PROPAGATION_FAILED::ALLOCATION_FAILED)) return kAllocationFailure;

      if (!success || result != SHANNON_SUCCESS) {
        success = false;
        break;
      }
      last_progress = Clock::now();
    }
    if (!success) break;
  }

  finish_publish();
  release_fence.release();
  for (auto id : touched) {
    Populator::PropagationBarrier barrier;
    {
      std::lock_guard lock(consumer.mutex);
      if (!current_entry(id)) continue;
      barrier = Populator::request_table_barrier(id);
    }

    last_progress = Clock::now();
    auto progress = barrier.applied_change_id;
    while (success && barrier.needs_wait()) {
      if (consumer.stop.load()) return nullptr;

      const auto result = Populator::wait_table_applied_for(id, barrier.required_change_id,
                                                            QUERY_PROPAGATION_WAIT_SLICE_MS, barrier.buffer_generation);
      if (result == Populator::TablePropagationWaitResult::APPLIED) break;
      if (result == Populator::TablePropagationWaitResult::BROKEN ||
          result == Populator::TablePropagationWaitResult::GONE) {
        std::lock_guard lock(consumer.mutex);
        // Deliberate unload retires this participant, not the other tables.
        if (current_entry(id)) success = false;
        break;
      }

      const auto current = Populator::request_table_barrier(id).applied_change_id;
      if (current != progress) {
        progress = current;
        last_progress = Clock::now();
      }

      if (Clock::now() - last_progress >= stall_timeout) {
        success = false;
        break;
      }
    }

    if (barrier.state == Populator::Populator::PropagationBarrier::State::BROKEN) success = false;
  }

  if (!success) {
    // Only untouched tables can use this cursor. Keep their last published
    // snapshot pinned while the scope guard abandons the failed batch.
    for (const auto &entry : catalog) {
      if (std::find(touched.begin(), touched.end(), entry.id) != touched.end()) quarantine_if_current(entry);
    }
  } else if (last_scn) {
    for (uint64_t scn : transaction_scns) TransactionCoordinator::instance().observe_commit_scn(scn);
    scn_guard.release();

    std::lock_guard lock(consumer.mutex);
    try {
      DBUG_EXECUTE_IF("rapid_committed_publish_bad_alloc", { throw std::bad_alloc(); });

      consumer.publication_pin = TransactionCoordinator::instance().pin_scn(last_scn);
    } catch (const std::bad_alloc &) {
      return kAllocationFailure;
    }
    consumer.view_scn = last_scn;
  }

#ifndef SHANNON_POSIX_PLATFORM
  // Platforms without a stable inode identifier retain full certification.
  try {
    if (!Utils::BinlogPositionReader::certify(assembled)) return "assembled source position was lost";
  } catch (const std::bad_alloc &) {
    return kAllocationFailure;
  }
#endif
  {
    std::lock_guard lock(consumer.mutex);
    try {
      consumer.cursor = assembled;
      consumer.cursor_identity = assembled_identity;
    } catch (const std::bad_alloc &) {
      return kAllocationFailure;
    }

    consumer.assembled.store(commit_position(assembled));
    consumer.visible = commit_position(assembled);
    if (consumer.committed.load() > consumer.visible) consumer.request_work();
  }

  for (const auto &entry : catalog) {
    std::lock_guard lock(consumer.mutex);
    if (!current_entry(entry.id) || IsPropagationBroken(entry.id)) continue;

    auto table = Imcs::Imcs::instance()->get_rpd_table<std::shared_ptr<ShannonBase::Imcs::RpdTable>>(entry.id);
    auto *mgr = table ? table->recovery_manager() : nullptr;
    try {
      if (mgr && mgr->notifications()) mgr->notifications()->advance_quiescent(assembled);
    } catch (const std::bad_alloc &) {
      return kAllocationFailure;
    }
  }
  consumer.cv.notify_all();
  return nullptr;
}

// Allocation sites report failure through the loop's return value.
static void committed_binlog_propagation_worker() noexcept {
  if (committed_binlog_propagation_loop()) return;

  {
    std::lock_guard lock(consumer.mutex);
    consumer.failure_reason = kAllocationFailure;
    consumer.fault.store(true);

    for (auto &[id, entry] : consumer.loaded) {
      entry.failure_reason = kAllocationFailure;
      auto table = Imcs::Imcs::instance()->get_rpd_table<std::shared_ptr<Imcs::RpdTable>>(id);
      if (!table) continue;

      table->quarantine_propagation();
      RpdMirror::Registry::mark_stale(id, stale_reason_t::RPD_PARSING_OOM);
      if (auto *manager = table->recovery_manager()) {
        manager->require_recovery();
        manager->notifications()->invalidate();
      }
    }
  }

  consumer.cv.notify_all();
  // Existing durable images remain recoverable from the authoritative binlog;
  // never try to allocate filesystem paths on this low-memory failure path.
  sql_print_warning("Rapid COMMITTED_BINLOG: reader thread failed; unload and reload the table");
}

// Recovery rebuilds from the primary, so it rejects table shapes the online
// reader could otherwise decode incrementally.
bool supported(TABLE *table) {
  if (!table || table->part_info || table->s->primary_key == MAX_KEY || table->s->foreign_keys ||
      table->s->foreign_key_parents)
    return false;

  for (uint i = 0; i < table->s->fields; ++i) {
    const auto *f = table->field[i];
    if (f->is_virtual_gcol() || f->gcol_info || (f->all_flags() & BLOB_FLAG) || f->real_type() == MYSQL_TYPE_JSON ||
        f->real_type() == MYSQL_TYPE_GEOMETRY || f->real_type() == MYSQL_TYPE_VECTOR || f->is_array())
      return false;
  }
  return true;
}
}  // namespace

bool BinlogReplay::replay(THD *thd, TABLE *table, const BinlogPosition &start,
                          const std::function<bool(change_record_buff_t &)> &apply) {
  if (!thd || !supported(table) || !mysql_bin_log.is_open() || !start.valid() || start.prefix_digest.empty())
    return false;
  // The caller retains write-excluding source MDL. Preserve recovery's strict
  // rejection of statement events and its fixed physical end, independently
  // of the online reader's (possibly absent) committed watermark.
  LOG_INFO current;
  if (mysql_bin_log.get_current_log(&current) || current.encrypted_header_size) return false;

  const BinlogPosition stop{basename(current.log_file_name), current.pos, {}};
  // Bind decoded changes to the restored table; replay applies them directly
  // instead of enqueueing them for background propagation.
  const std::vector<BinlogParser::BinlogTableBinding> bindings{{table, table->file->get_table_id(), start}};
  auto cursor = start;
  const auto anchor_valid = [&] {
    auto anchor = start;
    return Utils::BinlogPositionReader::certify(anchor) && anchor.prefix_digest == start.prefix_digest;
  };

  if (!anchor_valid()) return false;

  BinlogFileIdentity expected_identity;
  while (cursor.file != stop.file || cursor.offset != stop.offset) {
    if (thd->killed) return false;

    std::vector<BinlogParser::BinlogTransaction> batch;
    BinlogPosition end;
    BinlogFileIdentity assembled_identity;
    if (!BinlogParser::read_batch(thd, bindings, cursor, stop, batch, end, nullptr, nullptr, true, &assembled_identity,
                                  &expected_identity))
      return false;

    if (end.file == cursor.file && end.offset == cursor.offset) return false;
    if (position_before(end, cursor)) return false;
    // Each bounded batch reopens input. Certify the original anchor and either
    // chain the file identity (POSIX) or fully certify the next cut.
    if (!anchor_valid()) return false;
    if (assembled_identity.valid()) {
      expected_identity = assembled_identity;
      end.prefix_digest.clear();
    } else {
      if (!Utils::BinlogPositionReader::certify(end)) return false;
      expected_identity = {};
    }

    for (auto &transaction : batch) {
      auto &coordinator = TransactionCoordinator::instance();
      const uint64_t scn = coordinator.allocate_scn();
      if (!scn) return false;
      auto abandon_scn = create_scope_guard([&] { coordinator.abandon_commit_scn(scn); });
      for (auto &record : transaction.changes) {
        if (thd->killed) return false;
        record.m_commit_scn = scn;
        if (!apply(record)) return false;
      }
      coordinator.observe_commit_scn(scn);
      abandon_scn.release();
    }
    cursor = std::move(end);
  }
  return anchor_valid();
}

const char *CommittedBinlog::check_configuration(THD *thd, bool for_load) {
  if (const char *error = global_configuration()) return error;

  if (!thd || thd->variables.binlog_format != BINLOG_FORMAT_ROW ||
      thd->variables.binlog_row_image != BINLOG_ROW_IMAGE_FULL || thd->variables.binlog_row_value_options)
    return "COMMITTED_BINLOG requires ROW format, FULL row images and no partial JSON updates";

  // The local self-loader reads the source with binary logging disabled.
  // Source DML always takes the strict path, including background writers.
  if (!thd->variables.sql_log_bin && !(for_load && thd->system_thread == SYSTEM_THREAD_BACKGROUND))
    return "COMMITTED_BINLOG requires sql_log_bin=ON";

  return nullptr;
}

bool CommittedBinlog::attach(THD *thd, TABLE *table, const Position &baseline) {
  std::lock_guard lifecycle(consumer.lifecycle);
  if (check_configuration(thd, /*for_load=*/true) || !BinlogParser::supports(table) ||
      commit_position(baseline).second == 0)
    return false;

  PropagationTransactionTracker::instance().start();
  if (!PropagationTransactionTracker::instance().subscribed()) return false;

  // Caller retains source write-excluding MDL from baseline capture through attachment.
  Position certified = baseline;
  if (!Utils::BinlogPositionReader::certify(certified)) return false;

  const auto id = table->file->get_table_id();
  std::lock_guard lock(consumer.mutex);
  try {
    consumer.loaded[id] = {
        id, ++consumer.next_generation, table->s->db.str, table->s->table_name.str, schema_signature(table), certified};
  } catch (const std::bad_alloc &) {
    return false;
  }
  if (!consumer.running) {
    consumer.stop.store(false);
    consumer.fault.store(false);
    consumer.reset.store(false);
    consumer.failure_reason = nullptr;
    consumer.committed.store(commit_position(certified));
    consumer.visible = commit_position(certified);
    consumer.assembled.store(consumer.visible);
    consumer.view_scn = TransactionCoordinator::instance().get_current_scn();
    try {
      consumer.publication_pin = TransactionCoordinator::instance().pin_scn(consumer.view_scn);
      const auto dot = certified.file.rfind('.');
      consumer.prefix = certified.file.substr(0, dot == std::string::npos ? certified.file.size() : dot + 1);
      consumer.cursor = certified;
    } catch (const std::bad_alloc &) {
      consumer.loaded.erase(id);
      return false;
    }
    consumer.cursor_identity = {};
    consumer.running = true;
    consumer.worker = os_thread_create(rapid_populate_thread_key, 0, committed_binlog_propagation_worker);
    consumer.worker.start();
  }
  consumer.request_work();
  consumer.cv.notify_all();
  return true;
}

void CommittedBinlog::detach(table_id_t id) {
  std::lock_guard lifecycle(consumer.lifecycle);
  bool last;
  {
    std::unique_lock lock(consumer.mutex);
    consumer.cv.wait(lock, [id] { return !id || consumer.quarantining != id; });
    consumer.loaded.erase(id);
    last = consumer.loaded.empty();
  }
  consumer.cv.notify_all();
  if (last) shutdown();
}

void CommittedBinlog::shutdown() {
  std::lock_guard lifecycle(consumer.lifecycle);
  consumer.stop.store(true);
  consumer.request_work();
  consumer.cv.notify_all();

  if (consumer.worker.state() != IB_thread::State::INVALID) consumer.worker.join();

  std::lock_guard lock(consumer.mutex);
  consumer.loaded.clear();
  consumer.publication_pin.reset();
  consumer.running = false;
}

void CommittedBinlog::publish_commit(const char *file, uint64_t offset) noexcept {
  if (!file || offset < 4) return;  // read-only commits have no source position

  const auto value = commit_position(file, offset);
  if (!value.second) {
    consumer.fault.store(true);
    consumer.request_work();
    consumer.cv.notify_all();
    return;
  }
  consumer.committed.advance(value);
  if (value > consumer.assembled.load()) consumer.request_work();
}

void CommittedBinlog::notify_source_reset() noexcept {
  consumer.reset.store(true);
  consumer.fault.store(true);
  consumer.request_work();
  consumer.cv.notify_all();
}

void CommittedBinlog::notify_dml(THD *thd, TABLE *table, table_id_t table_id) noexcept {
  // Validate logging coverage only. Transaction caches and row-hook positions
  // are not committed boundaries; after_commit publishes the source position.
  struct Seen {
    THD *thd{};
    query_id_t query{};
    std::array<const TABLE *, 8> tables{};
    unsigned count{};
  };

  static thread_local Seen seen;
  if (seen.thd != thd || seen.query != thd->query_id) seen = {thd, thd->query_id, {}, 0};
  for (unsigned i = 0; i < seen.count; ++i) {
    if (seen.tables[i] == table) return;
  }

  if (seen.count < seen.tables.size()) seen.tables[seen.count++] = table;
  // The authoritative commit hook wakes the consumer after logging completes;
  // individual row notifications do not schedule background work.
  if (!check_configuration(thd) && thd->is_current_stmt_binlog_format_row() && !table->no_replicate &&
      table->s->tmp_table == NO_TMP_TABLE && (thd->variables.option_bits & OPTION_BIN_LOG) &&
      binlog_filter->db_ok(table->s->db.str) && (!thd->slave_thread || opt_log_replica_updates) &&
      thd->get_transaction()->xid_state()->get_state() == XID_STATE::XA_NOTR)
    return;

  // The notification caller pins the loaded table; use that identity rather
  // than looking it up again while a propagation failure may unpublish it.

  {
    std::lock_guard lock(consumer.mutex);
    auto it = consumer.loaded.find(table_id);
    if (it != consumer.loaded.end())
      it->second.failure_reason = "source DML was not covered by ROW/FULL binlog logging; unload and reload the table";
  }

  if (!IsPropagationBroken(table_id)) QuarantinePropagationTable(table_id);
  consumer.cv.notify_all();
}

const char *CommittedBinlog::prepare_query(THD *thd, LEX *lex, uint64_t &view_scn) {
  if (thd_test_options(thd, OPTION_NOT_AUTOCOMMIT))
    return "Cannot offload query to Rapid: autocommit is disabled; set autocommit=1";

  if (thd->get_transaction()->xid_state()->get_state() != XID_STATE::XA_NOTR)
    return "Cannot offload query to Rapid: XA transactions are unsupported in COMMITTED_BINLOG mode";

  if (thd_test_options(thd, OPTION_BEGIN))
    return "Cannot offload query to Rapid: query is part of a multi-statement transaction; end the transaction first";

  if (thd->in_sub_stmt) return "Cannot offload query to Rapid: query is executed inside a stored function or trigger";

  if (const char *error = global_configuration()) return error;

  const auto deadline =
      Clock::now() + std::chrono::milliseconds(RpdEngineConfig::Configuration().query_sync_timeout_ms);
  std::unique_lock lock(consumer.mutex);
  const auto target = consumer.committed.load();
  for (;;) {
    if (!consumer.running || consumer.stop.load()) return "COMMITTED_BINLOG consumer is stopped";

    if (consumer.fault.load()) {
      if (consumer.reset.load()) return "Source binlog was reset; unload and reload the table";

      return consumer.failure_reason ? consumer.failure_reason
                                     : "COMMITTED_BINLOG source position is unsupported; unload and reload the table";
    }

    for (auto *t = lex->query_tables; t; t = t->next_global) {
      if (t->is_placeholder()) continue;

      const auto share = loaded_tables()->get(t->db, t->table_name);
      if (!share || !consumer.loaded.contains(share->m_tableid)) return "table is not admitted to COMMITTED_BINLOG";

      if (IsPropagationBroken(share->m_tableid)) {
        const auto &entry = consumer.loaded.at(share->m_tableid);
        return entry.failure_reason ? entry.failure_reason : "Change propagation failed; unload and reload the table";
      }
    }

    if (consumer.visible >= target) {
      auto *context = dynamic_cast<Rapid_execution_context *>(lex->secondary_engine_execution_context());
      if (!context) return "missing committed-binlog query context";

      try {
        context->m_committed_binlog_pin = TransactionCoordinator::instance().pin_scn(consumer.view_scn);
      } catch (const std::bad_alloc &) {
        return "COMMITTED_BINLOG could not pin the query snapshot";
      }
      view_scn = consumer.view_scn;
      return nullptr;
    }

    if (thd->killed) return "COMMITTED_BINLOG synchronization was killed";

    if (Clock::now() >= deadline) return "COMMITTED_BINLOG synchronization timed out";

    consumer.request_work();
    consumer.cv.notify_all();
    consumer.cv.wait_for(lock, std::chrono::milliseconds(QUERY_PROPAGATION_WAIT_SLICE_MS));
  }
}

uint64_t CommittedBinlog::query_scn(THD *thd) {
  if (thd && thd->lex) {
    auto *context = dynamic_cast<Rapid_execution_context *>(thd->lex->secondary_engine_execution_context());
    if (context && context->m_committed_binlog_view) return context->m_committed_binlog_scn;
  }

  if (thd && configured_change_propagation_mode.load() == CopyInfoMode::COMMITTED_BINLOG &&
      thd->secondary_engine_optimization() == Secondary_engine_optimization::SECONDARY) {
    my_error(ER_SECONDARY_ENGINE, MYF(0), "missing committed-binlog query snapshot");
    return 0;
  }

  // Primary loads/recovery are internal readers and have no secondary context.
  return TransactionCoordinator::instance().get_current_scn();
}

const char *CommittedBinlog::table_failure_reason(table_id_t id) {
  std::lock_guard lock(consumer.mutex);
  auto it = consumer.loaded.find(id);
  return it == consumer.loaded.end() ? nullptr : it->second.failure_reason;
}
}  // namespace Populate
}  // namespace ShannonBase
