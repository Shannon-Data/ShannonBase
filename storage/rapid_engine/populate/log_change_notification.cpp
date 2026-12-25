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
*/
#include "storage/rapid_engine/populate/log_change_notification.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <string_view>

#include "sql/dd/types/foreign_key.h"
#include "sql/field.h"
#include "sql/log.h"
#include "sql/partition_info.h"
#include "sql/sp.h"
#include "sql/sql_class.h"
#include "sql/sql_data_change.h"
#include "sql/sql_lex.h"
#include "sql/sql_partition.h"
#include "sql/table.h"

#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/include/rapid_table_info.h"
#include "storage/rapid_engine/populate/log_binlog.h"
#include "storage/rapid_engine/populate/log_copy_info.h"
#include "storage/rapid_engine/populate/log_propagation.h"
#include "storage/rapid_engine/recovery/recovery.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Populate {
/**
 * Copy the out-of-line bytes of every off-page column of @a record.
 *
 * The row image only stores a length plus a pointer into the primary engine's
 * blob heap, and that heap is released when the originating statement ends --
 * long before the asynchronous propagation worker parses the record. So the
 * payload has to be copied here, at capture time, for *both* the pre- and the
 * post-image: RowBuffer::extract_field_data() otherwise falls through to the
 * raw-pointer path and dereferences freed memory.
 *
 * Columns are admitted regardless of the statement's read_set. An UPDATE need
 * not read a blob column it does not touch, but the apply side still has to
 * encode that column into the row's index keys, and a map that is non-empty
 * yet missing an entry is exactly the shape extract_field_data() cannot
 * resolve.
 */
static bool read_off_page_data(TABLE *table, const uchar *record,
                               change_record_buff_t::off_page_data_t &off_page_data) {
  if (!table_has_off_page_blob_data(table) || record == nullptr) return true;

  RecordImageGuard image(table, record);
  ShannonBase::Utils::ColumnMapGuard columns(table, ShannonBase::Utils::ColumnMapGuard::TYPE::READ);

  for (uint idx = 0; idx < table->s->fields; idx++) {
    try {
      Field *fld = *(table->field + idx);
      if (!bitmap_is_set(table->read_set, idx) || fld->is_flag_set(NOT_SECONDARY_FLAG)) continue;

      // Must admit exactly the types RowBuffer::extract_field_data() reads back
      // out of this map. JSON, GEOMETRY and VECTOR are Field_blob subclasses
      // whose data is off-page just like a BLOB's, but they report their own
      // field type, so a BLOB-only filter left them uncaptured. The reader then
      // found a non-empty map without an entry for that column and asserted.
      if (!ShannonBase::Utils::Util::is_off_page(fld)) continue;
      if (fld->is_null()) continue;

      auto bfld = down_cast<Field_blob *>(fld);
      const size_t data_len = bfld->get_length();
      const uchar *actual_blob_data = bfld->get_blob_data();
      if (actual_blob_data == nullptr) continue;

      std::unique_ptr<uchar[]> blob_copy(new (std::nothrow) uchar[data_len ? data_len : 1]);
      if (!blob_copy) {
        off_page_data.clear();
        return false;
      }
      std::memcpy(blob_copy.get(), actual_blob_data, data_len);
      off_page_data.emplace(idx, std::make_pair(data_len, std::shared_ptr<uchar[]>(blob_copy.release())));
    } catch (const std::bad_alloc &) {
      off_page_data.clear();
      return false;
    }
  }

  return true;
}

/**
 * @brief Resolve which partition(s) a captured row change belongs to.
 *
 * The propagation worker owns no TABLE and cannot evaluate a partition
 * function, so the routing decision is made here while partition_info and the
 * row images are still in hand. An UPDATE is allowed to move a row between
 * partitions, hence the separate pre-image / post-image keys.
 *
 * Both keys stay empty for a non-partitioned table.
 *
 * @return false when the partition cannot be resolved. The caller must then
 *         quarantine the table instead of enqueueing a record that the apply
 *         worker would not be able to route.
 */
bool resolve_change_partitions(TABLE *table, change_record_buff_t &record, const uchar *old_row, const uchar *new_row) {
  using OperType = change_record_buff_t::OperType;

  partition_info *part_info = table->part_info;
  ut_a(part_info != nullptr);

  uint32 part_id{NOT_A_PARTITION_ID}, old_part_id{NOT_A_PARTITION_ID};
  longlong func_value{0};
  int error{0};

  // The partitioning fields are not necessarily in the statement's read_set;
  // mark them readable exactly like Partition_helper::ph_write_row() does.
  ShannonBase::Utils::ColumnMapGuard guard(table, ShannonBase::Utils::ColumnMapGuard::TYPE::READ);
  switch (record.m_oper) {
    case OperType::INSERT:
      error = part_info->get_partition_id(part_info, &part_id, &func_value);
      old_part_id = part_id;
      break;
    case OperType::DELETE:
      error = get_part_for_delete(old_row, table->record[0], part_info, &old_part_id);
      part_id = old_part_id;
      break;
    case OperType::UPDATE:
      error = get_parts_for_update(old_row, new_row, table->record[0], part_info, &old_part_id, &part_id, &func_value);
      break;
    default:
      error = HA_ERR_GENERIC;
      break;
  }

  if (error != 0) return false;

  record.m_part_key = ShannonBase::Utils::rapid_partition_key(part_info, part_id);
  record.m_old_part_key = ShannonBase::Utils::rapid_partition_key(part_info, old_part_id);
  return !record.m_part_key.empty() && !record.m_old_part_key.empty();
}

/**
 * True when @a field holds a different value in the two raw row images.
 */
static bool FieldDiffersBetweenRows(const Field *field, const uchar *old_row, const uchar *new_row) {
  if (field->is_nullable()) {
    const bool was_null = (old_row[field->null_offset()] & field->null_bit) != 0;
    const bool is_null = (new_row[field->null_offset()] & field->null_bit) != 0;
    if (was_null != is_null) return true;
    if (was_null) return false;
  }
  const ptrdiff_t off = field->offset(field->table->record[0]);
  return field->cmp_binary(old_row + off, new_row + off) != 0;
}

// The parent share does not identify the referenced columns. Include
// nonunique indexes: existing nonstandard foreign keys can reference them.
static bool ParentKeyChanged(const TABLE *table, const uchar *old_row, const uchar *new_row) {
  if (table->key_info == nullptr) return true;  // cannot tell: stay conservative

  for (uint k = 0; k < table->s->keys; ++k) {
    const KEY &key = table->key_info[k];
    for (uint part = 0; part < key.user_defined_key_parts; ++part) {
      const Field *field = key.key_part[part].field;
      if (field != nullptr && FieldDiffersBetweenRows(field, old_row, new_row)) return true;
    }
  }

  return false;
}

// A failed row notification has no SQL error channel: the callback runs after
// write_record() and must not touch the statement diagnostics. Quarantine the
// affected tables instead, so Rapid stops serving rows it did not capture.
static void QuarantineFailedNotification(const TABLE *table) noexcept {
  if (!table || !table->s) return;

  auto *imcs = ShannonBase::Imcs::Imcs::instance();
  auto loaded = imcs->get_rpd_table_by_name(table->s->db.str, table->s->table_name.str);
  if (loaded) QuarantinePropagationTable(loaded->meta().table_id);

  // The callback failed after primary DML. Either cascade may already have run;
  // visit the existing FK metadata without constructing a temporary ID vector.
  for (uint i = 0; table->s->foreign_key_parent && i < table->s->foreign_key_parents; ++i) {
    const auto &fk = table->s->foreign_key_parent[i];
    auto child = imcs->get_rpd_table_by_name(fk.referencing_table_db.str, fk.referencing_table_name.str);
    if (child) QuarantinePropagationTable(child->meta().table_id);
  }

  sql_print_error("Rapid row notification failed; affected loaded tables require reload");
}

static void QuarantineCascadeChildren(const TABLE *table, bool for_delete) {
  if (table == nullptr || table->s == nullptr) return;
  // Single integer test on the hot path: almost no table is an FK parent.
  if (table->s->foreign_key_parents == 0 || table->s->foreign_key_parent == nullptr) return;

  auto quarantine = [&](const char *db, const char *name) {
    auto child = ShannonBase::Imcs::Imcs::instance()->get_rpd_table_by_name(db, name);
    if (!child) {
      ShannonBase::Recovery::revoke_unregistered_table_image(db, name);
      return;
    }

    if (child->propagation_broken()) return;

    QuarantinePropagationTable(child->meta().table_id);
    sql_print_warning("Rapid: %s on %s.%s cascades into loaded table %s.%s; reload required",
                      for_delete ? "DELETE" : "UPDATE", table->s->db.str, table->s->table_name.str, db, name);
  };

  bool cascades{false};
  for (uint i = 0; i < table->s->foreign_key_parents; ++i) {
    const auto &fk = table->s->foreign_key_parent[i];
    const auto rule = for_delete ? fk.delete_rule : fk.update_rule;
    // NO ACTION / RESTRICT reject the parent DML instead of touching the child.
    if (rule != dd::Foreign_key::RULE_CASCADE && rule != dd::Foreign_key::RULE_SET_NULL &&
        rule != dd::Foreign_key::RULE_SET_DEFAULT)
      continue;

    cascades = true;
    quarantine(fk.referencing_table_db.str, fk.referencing_table_name.str);
  }
  if (!cascades) return;

  // SQL prelocking recursively collects writable descendants, including
  // those reached through an intermediate table that Rapid never loaded.
  const auto visit = [&](const LEX *lex) {
    if (!lex) return;

    for (auto *entry = lex->sroutines_list.first; entry; entry = entry->next) {
      if (entry->type() == Sroutine_hash_entry::FK_TABLE_ROLE_CHILD_DELETE ||
          entry->type() == Sroutine_hash_entry::FK_TABLE_ROLE_CHILD_UPDATE)
        quarantine(entry->db(), entry->name());
    }
  };

  THD *thd = table->in_use;
  if (thd == nullptr) return;
  visit(thd->lex);
  if (thd->in_sub_stmt && thd->lex != thd->query_plan.get_lex()) visit(thd->query_plan.get_lex());
}

/**
 * Capture one row change as a COPY_INFO record and hand it to change propagation.
 *
 * @param pre   image copied into buff0: the old row, or record[0] for INSERT
 * @param post  image copied into buff1 (UPDATE only), otherwise nullptr
 * @param partition_role  wording for the "cannot resolve partition" warning
 */
static bool BuildRowChange(TABLE *table, ShannonBase::table_id_t table_id, change_record_buff_t::OperType oper,
                           const uchar *pre, const uchar *post, const char *partition_role, change_record_buff_t &rec) {
#ifndef NDEBUG
  rec.m_schema_name = table->s->db.str;
  rec.m_table_name = table->s->table_name.str;
#endif
  rec.m_oper = oper;
  rec.m_table_id = table_id;

  if (table->part_info && !resolve_change_partitions(table, rec, pre, post ? post : pre)) {
    QuarantinePropagationTable(table_id);
    sql_print_warning("Rapid COPY_INFO could not resolve the %s on table %llu", partition_role,
                      static_cast<unsigned long long>(table_id));
    return false;
  }

  // read_off_page_data() is a no-op for tables without blob-like columns.
  std::memcpy(rec.m_buff0.get(), pre, table->s->rec_buff_length);
  if (!read_off_page_data(table, pre, rec.m_offpage_data0)) {
    QuarantinePropagationTable(table_id);
    sql_print_warning("Rapid COPY_INFO could not copy the off-page columns of table %llu",
                      static_cast<unsigned long long>(table_id));
    return false;
  }

  if (post) {
    std::memcpy(rec.m_buff1.get(), post, table->s->rec_buff_length);
    if (!read_off_page_data(table, post, rec.m_offpage_data1)) {
      QuarantinePropagationTable(table_id);
      sql_print_warning("Rapid COPY_INFO could not copy the off-page columns of table %llu",
                        static_cast<unsigned long long>(table_id));
      return false;
    }
  }

  return true;
}

// Returns SHANNON_SUCCESS when the change was enqueued. A row image that cannot
// be reserved, or an enqueue that fails, quarantines the table and is reported
// to the caller: capture runs inside the SQL layer, so it never throws.
static int EnqueueNotificationChange(THD *thd, TABLE *table, const std::shared_ptr<ShannonBase::Imcs::RpdTable> &loaded,
                                     change_record_buff_t::OperType oper, const uchar *pre, const uchar *post,
                                     const char *partition_role) {
  if (!loaded) return ShannonBase::SHANNON_SUCCESS;

  const table_id_t table_id = loaded->meta().table_id;
  if (IsPropagationBroken(table_id)) return ShannonBase::SHANNON_SUCCESS;

  DBUG_EXECUTE_IF("rapid_notification_bad_alloc", QuarantineFailedNotification(table); return HA_ERR_OUT_OF_MEM;);

  try {
    change_record_buff_t record(Source::COPY_INFO, table->s->rec_buff_length);
    if (!record.has_row_image()) {
      QuarantineFailedNotification(table);
      return HA_ERR_OUT_OF_MEM;
    }

    if (!BuildRowChange(table, table_id, oper, pre, post, partition_role, record)) return HA_ERR_GENERIC;

    RegisterCopyInfoParticipant(thd);
    if (EnqueueCopyInfo(thd, std::move(record)) == ShannonBase::SHANNON_SUCCESS) return ShannonBase::SHANNON_SUCCESS;

    if (!IsPropagationBroken(table_id)) QuarantinePropagationTable(table_id);
    sql_print_warning("Rapid COPY_INFO could not enqueue row change for table %llu; reload required",
                      static_cast<unsigned long long>(table_id));
    return HA_ERR_GENERIC;
  } catch (const std::bad_alloc &) {
    QuarantineFailedNotification(table);
    return HA_ERR_OUT_OF_MEM;
  } catch (...) {
    QuarantineFailedNotification(table);
    return HA_ERR_GENERIC;
  }
}

using RowChangeOper = change_record_buff_t::OperType;

namespace {
std::shared_ptr<ShannonBase::Imcs::RpdTable> FindLoadedTable(TABLE *table) {
  if (table == nullptr || table->s == nullptr) return nullptr;

  auto *imcs = ShannonBase::Imcs::Imcs::instance();
  const table_id_t id = table->file != nullptr ? table->file->get_table_id() : table_id_t{0};
  if (id != 0) {
    auto loaded = imcs->get_rpd_table<std::shared_ptr<ShannonBase::Imcs::RpdTable>>(id);
    if (loaded) return loaded;
  }

  // Unloaded tables are the common path for the server-wide hook: reject them
  // with the O(1) loaded-table lookup before falling back to the name scan.
  if (table->s->db.str == nullptr || table->s->table_name.str == nullptr ||
      !ShannonBase::loaded_tables()->get(table->s->db.str, table->s->table_name.str))
    return nullptr;
  return imcs->get_rpd_table_by_name(table->s->db.str, table->s->table_name.str);
}
}  // namespace

void notify_insert(THD *thd, TABLE *table, COPY_INFO *info) {
  try {
    auto loaded = FindLoadedTable(table);
    if (!loaded) ShannonBase::Recovery::revoke_unregistered_table_image(table->s->db.str, table->s->table_name.str);

    switch (info->get_duplicate_handling()) {
      case DUP_REPLACE:
        QuarantineCascadeChildren(table, true);
        break;
      case DUP_UPDATE:
        QuarantineCascadeChildren(table, false);
        break;
      default:
        break;
    }

    if (configured_change_propagation_mode.load() == CopyInfoMode::COMMITTED_BINLOG) {
      if (loaded) CommittedBinlog::notify_dml(thd, table, loaded->meta().table_id);
      return;
    }

    if (thd->lex->is_ignore() || info->get_duplicate_handling() != DUP_ERROR) {
      // This server hook reports successful write_record(), not a successful
      // physical INSERT. IGNORE can report a rejected row; REPLACE can remove
      // several unique-key conflicts; ON DUPLICATE KEY can perform an UPDATE.
      // Its cumulative counters and final record buffer do not describe every
      // affected pre-image. Never certify the attempted INSERT in the WAL.
      // Keep this guard engine-local until a complete row outcome is available.
      if (loaded) QuarantinePropagationTable(loaded->meta().table_id);
      return;
    }

    (void)EnqueueNotificationChange(thd, table, loaded, RowChangeOper::INSERT, table->record[0], nullptr,
                                    "target partition of an INSERT");
  } catch (...) {
    QuarantineFailedNotification(table);
  }
}

void notify_update(THD *thd, TABLE *table, const uchar *old_row, const uchar *new_row) {
  try {
    auto loaded = FindLoadedTable(table);
    if (table->s->foreign_key_parents != 0 && ParentKeyChanged(table, old_row, new_row))
      QuarantineCascadeChildren(table, /*for_delete=*/false);

    if (!loaded) {
      ShannonBase::Recovery::revoke_unregistered_table_image(table->s->db.str, table->s->table_name.str);
      return;
    }

    if (configured_change_propagation_mode.load() == CopyInfoMode::COMMITTED_BINLOG) {
      CommittedBinlog::notify_dml(thd, table, loaded->meta().table_id);
      return;
    }

    (void)EnqueueNotificationChange(thd, table, loaded, RowChangeOper::UPDATE, old_row, new_row,
                                    "target partition of an UPDATE");
  } catch (...) {
    QuarantineFailedNotification(table);
  }
}

void notify_delete(THD *thd, TABLE *table, const uchar *old_row) {
  try {
    auto loaded = FindLoadedTable(table);
    QuarantineCascadeChildren(table, /*for_delete=*/true);

    if (!loaded) {
      ShannonBase::Recovery::revoke_unregistered_table_image(table->s->db.str, table->s->table_name.str);
      return;
    }

    if (configured_change_propagation_mode.load() == CopyInfoMode::COMMITTED_BINLOG) {
      CommittedBinlog::notify_dml(thd, table, loaded->meta().table_id);
      return;
    }

    (void)EnqueueNotificationChange(thd, table, loaded, RowChangeOper::DELETE, old_row, nullptr,
                                    "source partition of a DELETE");
  } catch (...) {
    QuarantineFailedNotification(table);
  }
}

void NotificationTracker::committed(uint64_t transaction, const BinlogPosition &position) {
  std::lock_guard lock(m_mutex);
  m_active.erase(transaction);
  if (!position.valid()) {
    m_disabled = true;
    return;
  }

  if (!m_position.valid()) {
    m_position = position;
    return;
  }

  // The decimal suffix grows beyond six digits; lexical order is incorrect.
  auto basename = [](std::string_view file) { return file.substr(file.find_last_of("/\\") + 1); };
  std::string_view old_prefix, new_prefix;
  uint64_t old_number{}, new_number{};
  if (!split_binlog_file(basename(m_position.file), old_prefix, old_number) ||
      !split_binlog_file(basename(position.file), new_prefix, new_number) || old_prefix != new_prefix) {
    m_disabled = true;  // a different source cannot certify this checkpoint
    return;
  }

  if (new_number > old_number || (new_number == old_number && position.offset > m_position.offset))
    m_position = position;
}

void NotificationTracker::advance_quiescent(const BinlogPosition &position) {
  std::lock_guard lock(m_mutex);
  if (!quiescent()) return;

  const auto previous = m_position;
  committed(0, position);
  if (m_position.file != previous.file || m_position.offset != previous.offset) ++m_last;
}

void NotificationTracker::reset() {
  std::lock_guard lock(m_mutex);
  m_active.clear();
  m_pending.clear();
  m_position = {};
  m_last = 0;
  m_checkpointed = ~uint64_t{0};
  m_source_epoch = s_source_epoch.load(std::memory_order_acquire);
  m_disabled = false;
}

std::string NotificationTracker::checkpoint_blockers() {
  std::lock_guard lock(m_mutex);
  if (disabled()) return "source tracking disabled";

  if (!m_active.empty()) {
    auto oldest = std::chrono::steady_clock::now();
    for (const auto &[id, started] : m_active) oldest = std::min(oldest, started);

    const auto age = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - oldest);
    return "active source transactions: " + std::to_string(m_active.size()) +
           ", oldest age seconds: " + std::to_string(age.count());
  }
  return !m_pending.empty() ? "notifications pending apply" : "";
}
}  // namespace Populate
}  // namespace ShannonBase
