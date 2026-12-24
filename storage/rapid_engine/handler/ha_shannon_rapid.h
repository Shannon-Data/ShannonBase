/* Copyright (c) 2018, 2024, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is designed to work with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have either included with
   the program or referenced in the documentation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

   Copyright (c) 2023, Shannon Data AI and/or its affiliates.
    */

#ifndef __SHANNONBASE_HA_SHANNON_RAPID_H__
#define __SHANNONBASE_HA_SHANNON_RAPID_H__
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "my_base.h"
#include "sql/handler.h"
#include "sql/sql_error.h"
#include "thr_lock.h"

#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/include/rapid_table_info.h"
#include "storage/rapid_engine/include/rapid_types.h"
class THD;
struct TABLE;
struct TABLE_SHARE;

// Records `msg` as the reason a query could not be offloaded to (or failed while executing in)
// the secondary engine, and optionally raises ER_SECONDARY_ENGINE. Defined in ha_shannon_rapid.cc;
// declared here so other Rapid TUs (e.g. cost/cost.cpp) can report offload failures too.
bool SetSecondaryEngineOffloadFailedReason(const THD *thd, std::string_view msg, bool raise_error = true);

// Keeps an advisory DDL notification hook from leaving an error on the running statement.
// Conditions it raises are logged and dropped instead of surviving into my_ok().
class Notify_hook_da_guard {
 public:
  Notify_hook_da_guard();
  ~Notify_hook_da_guard();

  Notify_hook_da_guard(const Notify_hook_da_guard &) = delete;
  Notify_hook_da_guard &operator=(const Notify_hook_da_guard &) = delete;

 private:
  THD *m_thd{nullptr};
  Diagnostics_area m_da{false};
};

namespace dd {
class Table;
}

namespace ShannonBase {
handlerton *shannon_rapid_hton() noexcept;
void set_shannon_rapid_hton(handlerton *hton) noexcept;
class Transaction;
class Rapid_load_context;

namespace Imcs {
class RpdTable;
class RapidCursor;
class Predicate;
}  // namespace Imcs

class ha_rapidpart;

namespace Executor {
struct IndexProbeWindow;
class VectorizedTableScanIterator;
class VectorizedRecordIterator;

namespace detail {
class VectorizedLookup;
}  // namespace detail
}  // namespace Executor

struct RapidShare {
  THR_LOCK lock;

  RapidShare() { thr_lock_init(&lock); }

  ~RapidShare() { thr_lock_delete(&lock); }

  // Not copyable. The THR_LOCK object must stay where it is in memory
  // after it has been initialized.
  RapidShare(const TABLE &table)
      : m_db_name(table.s->db.str, table.s->db.length),
        m_table_name(table.s->table_name.str, table.s->table_name.length) {
    thr_lock_init(&lock);
  }

  RapidShare(const RapidShare &) = delete;
  RapidShare &operator=(const RapidShare &) = delete;

  bool is_partitioned{false};
  ulonglong m_tableid{0};
  std::string m_db_name, m_table_name;
  handler *file{nullptr};
};

/**
 * The SB storage engine is used for testing MySQL server functionality
 * related to secondary storage engines.
 *
 * There are currently no secondary storage engines mature enough to be merged
 * into mysql-trunk. Therefore, this bare-minimum storage engine, with no
 * actual functionality and implementing only the absolutely necessary handler
 * interfaces to allow setting it as a secondary engine of a table, was created
 * to facilitate pushing MySQL server code changes to mysql-trunk with test
 * coverage without depending on ongoing work of other storage engines.
 *
 * @note This shannon storage engine does not support being set as a primary
 * storage engine.
 */
class ha_rapid : public handler {
 public:
  ha_rapid(handlerton *hton, TABLE_SHARE *table_share);

  /** Store extra description for EXPLAIN output (predicates, etc.). */
  void set_extra_description(const std::string &desc) { m_extra_description = desc; }

  /**
   * Fill `source` into the column store without a handler instance.
   * The autopilot self-load and restart recovery share this entry.
   */
  static int load_table(Rapid_load_context *context, const TABLE *source);

 protected:
  ShannonBase::Imcs::RpdTable *m_rpd_table{nullptr};
  std::unique_ptr<ShannonBase::Imcs::RapidCursor> m_cursor;

  int open(const char *name, int mode, unsigned int test_if_locked, const dd::Table *table_def) override;

  int close() override;

  /** Statement end: the only place the internal counters are sampled. */
  int reset() override;

  int index_init(uint keynr, bool sorted) override;

  int index_end() override;

 private:
  int create(const char *, TABLE *, HA_CREATE_INFO *, dd::Table *) override { return HA_ERR_WRONG_COMMAND; }

  int rnd_init(bool scan) override;

  int rnd_end() override;

  int rnd_next(uchar *buf) override;

  int rnd_pos(unsigned char *buff, unsigned char *pos) override;

  int info(unsigned int) override;

  int index_read(uchar *buf, const uchar *key, uint key_len, ha_rkey_function find_flag) override;

  int index_read_last(uchar *buf, const uchar *key, uint key_len) override;

  int index_next(uchar *buf) override;

  int index_next_same(uchar *buf, const uchar *key, uint keylen) override;

  int index_prev(uchar *buf) override;

  int index_first(uchar *buf) override;

  int index_last(uchar *buf) override;

  int read_range_first(const key_range *start_key, const key_range *end_key, bool eq_range_arg, bool sorted) override;

  int read_range_next() override;

  ha_rows records_in_range(unsigned int index, key_range *min_key, key_range *max_key) override;

  void position(const unsigned char *) override;

  int records(ha_rows *num_rows) override;

  double scan_time() override;

  unsigned long index_flags(unsigned int, unsigned int, bool) const override;

#ifndef NDEBUG
  void assert_index_capability(unsigned long flag) const;
#else
  void assert_index_capability(unsigned long) const {}
#endif

  auto is_push_down() { return (pushed_idx_cond) ? true : false; }

  THR_LOCK_DATA **store_lock(THD *thd, THR_LOCK_DATA **to, thr_lock_type lock_type) override;

  Table_flags table_flags() const override;

  const char *table_type() const override;

  /** Returns extra information for EXPLAIN, including filter predicates. */
  std::string explain_extra() const override { return m_extra_description; }

  /**
   * Load table into the secondary engine.
   *
   * @param[in] table - table to be loaded
   * @param[out] skip_metadata_update - should the DD metadata be updated for
   * the load of this table
   * @return 0 if success
   */
  int load_table(const TABLE &table, bool *skip_metadata_update) override;

  /**
   * Unload the table from secondary engine
   *
   * @param[in] db_name
   * @param[in] table_name
   * @param[in] error_if_not_loaded - whether to report an error if the table is
   * already not present in the secondary engine.
   * @return 0 if success
   */
  int unload_table(const char *db_name, const char *table_name, bool error_if_not_loaded) override;

  int start_stmt(THD *const thd, thr_lock_type lock_type) override MY_ATTRIBUTE((__warn_unused_result__));

  // Vector calling convention: the same cursor read as columnar chunks instead of one row at a time.
  // The verbs keep the rnd_* names and are told apart from the row-wise handler API by signature.
  // The vectorized iterators are the only callers, so this stays private and they are friends.
  struct VectorSpec {
    std::unique_ptr<Imcs::Predicate> predicate;  // null keeps the installed one
    const std::vector<uint32_t> *projection{nullptr};
    ha_rows limit{HA_POS_ERROR};
    ha_rows offset{0};
    bool storage_index{false};
    bool reverse{false};
  };

  void rnd_init(VectorSpec spec);

  // Positions an equality prefix without reading a TABLE record.
  int rnd_pos(const uchar *key, uint length, bool reverse);

  // Append equality ranges in outer row order, preserving earlier keys.
  int append_index_range(std::pmr::vector<Executor::ColumnChunk> &chunks, size_t capacity, size_t &rows, bool &done,
                         Executor::IndexProbeWindow &window);

  // Pulls the next chunk. A non-null `selection` materializes deferred columns instead.
  int rnd_next(std::pmr::vector<Executor::ColumnChunk> &chunks, size_t max_rows, size_t &rows,
               const std::pmr::vector<uint32_t> *selection = nullptr,
               const std::vector<std::unique_ptr<Imcs::Predicate>> *join_range = nullptr);

  const std::vector<row_id_t> &vector_row_ids() const;

  void set_vector_rowid(row_id_t rid);

  std::unique_ptr<Executor::Parallel::ParallelSource> create_parallel_source(ResMgmt::BoundedMemoryResource *memory,
                                                                             const std::pmr::vector<Field *> &fields,
                                                                             bool index_reverse = false);

  friend class Executor::VectorizedTableScanIterator;
  friend class Executor::VectorizedRecordIterator;
  friend class Executor::detail::VectorizedLookup;

  THR_LOCK_DATA m_lock;

  std::shared_ptr<RapidShare> m_share;

  THD *m_thd{nullptr};

  /** Extra description for EXPLAIN output (predicates, etc.). */
  std::string m_extra_description;

  /** Direction of the index vector read, fixed by rnd_init(VectorSpec) or rnd_pos(key). */
  bool m_vector_reverse{false};

  std::string m_failed_reason;

#ifndef NDEBUG
  /** index_flags() for active_index, sampled in index_init(). */
  unsigned long m_active_index_flags{0};
#endif
};

}  // namespace ShannonBase

#endif  // __SHANNONBASE_HA_SHANNON_RAPID_H__
