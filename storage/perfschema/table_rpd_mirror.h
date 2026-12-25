/*
   Copyright (c) 2014, 2023, Oracle and/or its affiliates.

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
*/

#ifndef __TABLE_SHANNONBASE_RPD_MIRROR_H__
#define __TABLE_SHANNONBASE_RPD_MIRROR_H__
/**
  @file storage/perfschema/table_rpd_mirror.h
  Table table_rpd_mirror (declarations).
*/

#include <stddef.h>
#include <sys/types.h>

#include "my_base.h"
#include "my_inttypes.h"
#include <vector>

#include "mysql_com.h"  // NAME_LENGTH
#include "mysql_com.h"
#include "sql-common/json_dom.h"
#include "sql/sql_const.h"  // UUID_LENGTH

#include "storage/perfschema/pfs_engine_table.h"
#include "storage/rapid_engine/autopilot/loader.h"
/**
  @addtogroup performance_schema_mirror
  @{
*/

/**
  The rpd_mirror table keeps track of all existing tables in the DB System, whose engine is InnoDB.
*/
struct st_row_rpd_mirror {
  // The schema name.
  char schema_name[NAME_LEN]{0};
  // The table name.
  char table_name[NAME_LEN]{0};
  // Number of times the table has been accessed by the DB System.
  ulonglong msyql_access_count{0};
  // Number of times the table has been accessed by the MySQL HeatWave Cluster.
  ulonglong rpd_access_count{0};
  // importance.
  double importance{1.0};
  // The timestamp of the last DB System query that referenced the table.
  ulonglong last_queried_timestamp{0};
  // The timestamp of the last MySQL HeatWave query that referenced the table.
  ulonglong last_queried_in_rpd_timestamp{0};
  // The table state: loaded or not loaded.
  ulonglong state{0};
  // recommend read thread num.
  int recommend_thr_num{0};
  // query partition
  Json_wrapper query_partitions;
};

/** Table PERFORMANCE_SCHEMA.RPD_TABLES. */
class table_rpd_mirror : public PFS_engine_table {
  typedef PFS_simple_index pos_t;

 private:
  int make_row(uint index);

  /// Number of rows in this scan's own snapshot.  get_row_count() is static
  /// (it is a function pointer in PFS_engine_table_share) and can only return
  /// a global estimate, so scan bounds must come from the instance instead.
  ha_rows row_count() const { return m_tables.size(); }

  /** Table share lock. */
  static THR_LOCK m_table_lock;
  /** Table definition. */
  static Plugin_table m_table_def;

  /** Current row */
  st_row_rpd_mirror m_row;
  /** Current position. */
  pos_t m_pos;
  /** Next position. */
  pos_t m_next_pos;

  /// Per-instance snapshot of the RPD Mirror, taken once in the constructor.
  /// Replaces a bare map iterator: make_row() used to ignore its `index` and
  /// just advance the iterator, so rnd_pos() (ORDER BY, join-buffer re-reads)
  /// returned whatever row the iterator happened to sit on, and the iterator
  /// could be dereferenced past end().
  std::vector<ShannonBase::RpdMirror::Registry::TableInfoSnapshot> m_tables;

 protected:
  /**
    Read the current row values.
    @param table            Table handle
    @param buf              row buffer
    @param fields           Table fields
    @param read_all         true if all columns are read.
  */

  int read_row_values(TABLE *table, unsigned char *buf, Field **fields, bool read_all) override;

  table_rpd_mirror();

 public:
  ~table_rpd_mirror() override;

  /** Table share. */
  static PFS_engine_table_share m_share;
  static PFS_engine_table *create(PFS_engine_table_share *);
  static ha_rows get_row_count();
  int rnd_next() override;
  int rnd_pos(const void *pos) override;
  void reset_position() override;
};

/** @} */
#endif  //__TABLE_SHANNONBASE_RPD_MIRROR_H__