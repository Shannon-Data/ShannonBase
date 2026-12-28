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

   The fundmental code for imcs.
*/
#ifndef __SHANNONBASE_CONTEXT_H__
#define __SHANNONBASE_CONTEXT_H__

#include <vector>

#include "sql/sql_class.h"
#include "sql/sql_lex.h"                         //Secondary_engine_execution_context
#include "sql/sql_optimizer.h"                   //JOIN::best_read
#include "storage/innobase/include/trx0types.h"  //trx_id_t
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_types.h"  // bit_array_t, row_id_t
#include "storage/rapid_engine/optimizer/query_plan.h"
#include "storage/rapid_engine/populate/log_commons.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"
#include "storage/rapid_engine/trx/transaction.h"
class trx_t;
class ReadView;
class TABLE;
class JOIN;
class THD;

namespace ShannonBase {
namespace Optimizer {
class PlanningStatistics;
}
namespace Executor::Parallel {
class PipelineWorkers;
}
class Transaction;

/**
  One column's value as a reader sees it, after version resolution.

  CU::get_visible_cell() fills this; Rapid_scan_context below owns the buffers
  the scans reuse. owned_slot backs the value when it had to be reassembled
  rather than pointed at in place, and slot then refers into it. reset() keeps
  that capacity so a reused cell does not reallocate.
*/
struct VisibleCell {
  bool is_null{true};
  size_t logical_length{0};
  const uchar *slot{nullptr};
  std::vector<uchar> owned_slot;

  void reset() {
    is_null = true;
    logical_length = 0;
    slot = nullptr;
    owned_slot.clear();
  }
};

namespace Compress {
class Dictionary;
}

namespace Imcs {
class Imcs;
class Cu;
class CU;
}  // namespace Imcs

/**
  Statement context class for the Shannon Rapid engine.
*/
class Rapid_statement_context : public Secondary_engine_statement_context {
 public:
  Rapid_statement_context() = default;
  virtual ~Rapid_statement_context() = default;

  void set_best_rapid_plan(ShannonBase::Optimizer::Plan plan) { m_best_rapid_plan = std::move(plan); }

  ShannonBase::Optimizer::PlanNode *get_best_rapid_plan() { return m_best_rapid_plan.get(); }

  bool is_primary_engine_optimal() const override {
    if (get_cached_primary_plan_info() == nullptr) return true;

    const double query_cost =
        get_primary_cost() * (ShannonBase::SHANNON_HD_READ_FACTOR + ShannonBase::SHANNON_RAM_READ_FACTOR);
    const THD *thd = current_thd;
    const double cost_threshold = thd ? thd->variables.secondary_engine_cost_threshold : 0.0;
    return query_cost <= cost_threshold;
  }

 private:
  ShannonBase::Optimizer::Plan m_best_rapid_plan;
};

class Rapid_context : public Secondary_engine_execution_context {
 public:
  class extra_info_t {
   public:
    extra_info_t() {}

    ~extra_info_t() {}

    // trxid of this innodb rows.
    Transaction::ID m_trxid{0};

    Transaction::ID m_scn{0};

    Compress::ENCODING_TYPE m_algo{Compress::ENCODING_TYPE::SORTED};

    // index scan info.
    // the active key no.
    ushort m_keynr{MAX_FIELDS};

    // the active index name.
    std::string m_key_name;

    ha_rkey_function m_find_flag{HA_READ_INVALID};

    // the active key length.
    uint m_key_len{0};

    // the active key memo.
    std::shared_ptr<uchar[]> m_key_buff{nullptr};

    // partition info.
    std::unordered_map<std::string, uint> m_partition_infos;

    // active partitio info.
    static SHANNON_THREAD_LOCAL std::string m_active_part_key;

    // Physical partition routing for change propagation. Set from the change
    // record before a COPY_INFO record is applied: m_old_part_key names the
    // partition holding the pre-image, m_part_key the one the post-image
    // belongs to. Both empty for a non-partitioned table.
    std::string m_part_key;
    std::string m_old_part_key;

    // Process-local change id of the record being applied; 0 outside the
    // propagation apply path. Compared against RpdTable::load_watermark().
    uint64_t m_change_id{0};

    enum class OperType : uint8_t { PROPAGATION = 0, LOAD };
    OperType m_oper{OperType::PROPAGATION};
  };

  // current openning schema name and table name.
  std::string m_schema_name, m_table_name, m_sch_tb_name;

  // current openning table extra information.
  extra_info_t m_extra_info;
};

/**
  Execution context class for the RAPID engine. It allocates some data
  on the heap when it is constructed, and frees it when it is
  destructed, so that LeakSanitizer and Valgrind can detect if the
  server doesn't destroy the object when the query execution has
  completed.
*/
class Rapid_execution_context : public Rapid_context {
 public:
  struct TableImcsCostInfo {
    double cost{0.0};
    double effective_rows{0};
    double imcu_skip_ratio{0.0};
    bool can_use_si{false};
  };

  Rapid_execution_context() {}

  std::shared_ptr<Optimizer::PlanningStatistics> m_planning_statistics;
  std::vector<std::shared_ptr<void>> m_runtime_join_key_sets;

  void RegisterRuntimeJoinKeySet(std::shared_ptr<void> key_set) {
    if (key_set) m_runtime_join_key_sets.push_back(std::move(key_set));
  }

  ResMgmt::WorkScope m_resource_scope;
  // Destroy idle workers before releasing the statement's resource scope.
  std::shared_ptr<Executor::Parallel::PipelineWorkers> m_pipeline_workers;
  std::shared_ptr<void> m_committed_binlog_pin;
  bool m_committed_binlog_view{false};
  uint64_t m_committed_binlog_scn{0};
  /**
    Checks if the specified cost is the lowest cost seen so far for executing
    the given JOIN.
  */
  bool BestPlanSoFar(const JOIN &join, double cost);

  inline void RegisterTableImcsCost(TABLE *table, double cost, double rows, double skip_ratio,
                                    bool can_use_si = false) {
    m_table_costs[table] = {cost, rows, skip_ratio, can_use_si};
  }

  inline void UpdateTableSICost(TABLE *table, double new_cost) {
    auto it = m_table_costs.find(table);
    if (it != m_table_costs.end()) {
      it->second.cost = new_cost;
      it->second.can_use_si = true;
    }
  }

  inline const TableImcsCostInfo *GetTableCost(TABLE *table) const {
    auto it = m_table_costs.find(table);
    return (it != m_table_costs.end()) ? &it->second : nullptr;
  }

  inline bool IsHypergraphMode() const { return m_hypergraph_mode; }

  inline void SetHypergraphMode(bool v) { m_hypergraph_mode = v; }

  inline void IncrementRejectedCount() { ++m_rejected_path_count; }

  inline int RejectedPathCount() const { return m_rejected_path_count; }

 private:
  std::unordered_map<TABLE *, TableImcsCostInfo> m_table_costs;
  bool m_hypergraph_mode{false};
  int m_rejected_path_count{0};

  /// The JOIN currently being optimized.
  const JOIN *m_current_join{nullptr};
  /// The cost of the best plan seen so far for the current JOIN.
  double m_best_cost{0.0};
};

class Rapid_pop_context : public Rapid_context {
 public:
  uint64_t m_start_lsn;
  // current schema name and table name.
  std::string m_schema_name, m_table_name;
  // trx id.
  Transaction::ID m_trxid{0};

  // key length, DATA_ROW_ID_LEN OR KEY LEN;
  uint8 m_key_len{0};

  // key info. which is rowid or primary key/unique key.
  std::unique_ptr<uchar[]> m_key_buff{nullptr};
};

class ha_rapid;

// used in imcs.
class Rapid_ha_data {
 public:
  Rapid_ha_data() : m_trx(nullptr) {}

  ~Rapid_ha_data() {}

  ShannonBase::Transaction *get_trx() const { return m_trx; }

  void set_trx(ShannonBase::Transaction *t) { m_trx = t; }

 private:
  ShannonBase::Transaction *m_trx;
};

class Rapid_load_context : public Rapid_context {
 public:
  Rapid_load_context() : m_trx(nullptr), m_table(nullptr), m_local_dict(nullptr), m_thd{nullptr} {}

  Rapid_load_context(const std::string &schema, const std::string &table) : Rapid_load_context() {
    m_schema_name = schema;
    m_table_name = table;
    m_sch_tb_name = schema + "." + table;
  }

  virtual ~Rapid_load_context() = default;

  // current transaction.
  Transaction *m_trx{nullptr};

  // the loading table id.
  ulonglong m_table_id{0};

  // the primary key of this table.
  TABLE *m_table{nullptr};

  // the dictionary for this Cu.
  Compress::Dictionary *m_local_dict{nullptr};

  Populate::change_record_buff_t::off_page_data_t *m_offpage_data0{nullptr};
  Populate::change_record_buff_t::off_page_data_t *m_offpage_data1{nullptr};

  /*
    True when the row images this context points at are detached copies taken
    at capture time, not live MySQL record buffers.

    It matters for off-page columns. A row image stores a length plus a
    pointer into the primary engine's blob heap, and in a detached copy that
    pointer is dangling by the time the propagation worker reads it -- the
    heap went away with the statement that produced it. So for a detached
    image the out-of-line bytes MUST come from m_offpage_data0/1, and falling
    back to the in-row pointer is a use-after-free rather than a slow path.
    extract_field_data() refuses instead.
  */
  bool m_detached_row_image{false};
  // current thd here.
  THD *m_thd{nullptr};
};

class Rapid_scan_context : public Rapid_context {
 public:
  size_t limit{SIZE_MAX}, rows_returned;

  // current transaction.
  Transaction *m_trx{nullptr};

  // the primary key of this table.
  TABLE *m_table{nullptr};

  // current thd here.
  THD *m_thd{nullptr};

  /**
    Working set for the vectorized scans driven by this context.

    A point lookup materializes one row, and rebuilding these buffers per call
    cost more than the row did -- six heap allocations, one of them an 8KB id
    buffer. The context already accompanies every scan and shares the cursor's
    lifetime, so the buffers live here and get reused.

    One context drives one scan at a time: RapidCursor owns a context per
    cursor, and next_async() runs on a pool thread but its caller blocks on the
    future, so two scans never touch these concurrently.

  */
  std::vector<const uchar *> row_buffer;
  // Pointer list built by evaluate_simple_predicate_vectorized() for fixed-width
  // batches. Reused here so every predicate evaluation does not allocate.
  std::vector<const uchar *> predicate_values;
  std::vector<VisibleCell> visible_cells;
  VisibleCell probe_cell;

  std::vector<row_id_t> scan_ids;
  std::vector<Imcs::CU *> proj_cus;
  std::vector<bit_array_t *> proj_null_masks;

  // A bit-packed column has no per-row address, so a scan decodes the whole
  // batch into these buffers once and hands out pointers into them.
  std::vector<std::vector<uchar>> packed_scratch;
  std::vector<size_t> packed_widths;

  // bit_array_t sizes its storage in its constructor and reports is_all_*()
  // over exactly `rows`, so it is rebuilt only when the batch width changes.
  std::unique_ptr<bit_array_t> visibility_mask;
  std::unique_ptr<bit_array_t> predicate_mask;

  // bit_array_t's constructor zeroes its storage and callers rely on that, so a
  // reused mask is cleared to the same state.
  static bit_array_t &reuse_mask(std::unique_ptr<bit_array_t> &slot, size_t rows) {
    if (!slot || slot->rows != rows) {
      slot = std::make_unique<bit_array_t>(rows);
    } else if (slot->data != nullptr) {
      std::memset(slot->data, 0x0, slot->size);
    }
    return *slot;
  }
};

}  // namespace ShannonBase
#endif
