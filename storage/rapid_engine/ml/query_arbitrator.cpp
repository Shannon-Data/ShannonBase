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

   The fundmental code for imcs.

   Copyright (c) 2023, Shannon Data AI and/or its affiliates.
*/

#include "query_arbitrator.h"

#include <mutex>

#include <cmath>

#include "ml/infra_component/ort_runtime.h"
#include "sql/item.h"
#include "sql/log.h"
#include "sql/sql_class.h"
#include "sql/sql_lex.h"
#include "sql/sql_optimizer.h"

#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/populate/log_populate.h"
#include "storage/rapid_engine/utils/utils.h"

extern char mysql_home[FN_REFLEN];
extern char mysql_llm_home[FN_REFLEN];

namespace ShannonBase {
namespace ML {
std::atomic<std::shared_ptr<Query_arbitrator>> Query_arbitrator::s_instance;

bool Query_arbitrator::initialize(const std::string &model_path) {
  if (s_instance.load(std::memory_order_acquire) != nullptr) return true;

  // decision_tree_classifier() initializes lazily from a query thread, so this
  // is not the single-threaded plugin-init call the old comment assumed. Two
  // queries arriving together both saw nullptr, both built an ONNX session, and
  // the second store() leaked the first arbitrator and its session for the
  // lifetime of the server. Serialize the construction and re-check inside.
  static std::mutex init_mutex;
  std::lock_guard<std::mutex> init_guard(init_mutex);
  if (s_instance.load(std::memory_order_acquire) != nullptr) return true;

  auto *raw = new (std::nothrow) Query_arbitrator();
  if (!raw) {
    sql_print_error("Query_arbitrator::initialize: allocation failed");
    return false;
  }
  // Take ownership before anything can fail: load_model() throwing or
  // returning false now releases the arbitrator on the way out.
  std::shared_ptr<Query_arbitrator> qa(raw);

  if (!qa->load_model(model_path)) {
    sql_print_error("Query_arbitrator::initialize: load_model failed for %s", model_path.c_str());
    return false;
  }

  s_instance.store(std::move(qa), std::memory_order_release);
  sql_print_information("Query_arbitrator: singleton initialized from %s", model_path.c_str());
  return true;
}

std::shared_ptr<Query_arbitrator> Query_arbitrator::instance() { return s_instance.load(std::memory_order_acquire); }

void Query_arbitrator::shutdown() {
  // Drop only the engine's reference. Whichever thread holds the last one --
  // this call, or a predict() still inside Ort::Session::Run() -- runs the
  // destructor, which releases Ort::Session → Ort::Env → the ONNX Runtime
  // thread pool. Freeing here unconditionally would pull those out from under
  // an inference in flight.
  s_instance.store(nullptr, std::memory_order_release);
}

bool Query_arbitrator::load_model(const std::string &model_path) {
  if (model_path.empty()) {
    sql_print_warning("Query_arbitrator: Model path is empty");
    return false;
  }

  m_model_path = model_path;

  try {
    // Initialize ONNX Runtime environment
    m_env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_ERROR, "QueryArbitrator");

    // Create session options
    m_session_options = std::make_unique<Ort::SessionOptions>();
    m_session_options->SetIntraOpNumThreads(1);
    m_session_options->SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_EXTENDED);

    OrtRuntime::execute(*m_session_options, "QueryArbitrator", OrtRuntime::file_size(model_path));

    // Load the ONNX model
#ifdef SHANNON_WIN_PLATFORM
    int len = MultiByteToWideChar(CP_UTF8, 0, model_path.c_str(), -1, nullptr, 0);
    std::wstring wmodel_path(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, model_path.c_str(), -1, wmodel_path.data(), len);
    m_session = std::make_unique<Ort::Session>(*m_env, wmodel_path.c_str(), *m_session_options);
#else
    m_session = std::make_unique<Ort::Session>(*m_env, model_path.c_str(), *m_session_options);
#endif

    // Get input/output metadata
    Ort::AllocatorWithDefaultOptions allocator;

    // Input metadata
    size_t num_input_nodes = m_session->GetInputCount();
    if (num_input_nodes != 1) {
      sql_print_error("Query_arbitrator: Expected 1 input node, got %zu", num_input_nodes);
      return false;
    }

    // Get input name - Store string copy to avoid dangling pointer
    auto input_name_ptr = m_session->GetInputNameAllocated(0, allocator);
    m_input_node_names_storage.push_back(std::string(input_name_ptr.get()));
    m_input_node_names.push_back(m_input_node_names_storage.back().c_str());

    // Get input dimensions
    Ort::TypeInfo type_info = m_session->GetInputTypeInfo(0);
    auto tensor_info = type_info.GetTensorTypeAndShapeInfo();
    m_input_node_dims = tensor_info.GetShape();

    if (m_input_node_dims.size() != 2) {
      sql_print_error("Query_arbitrator: Invalid input shape dimensions");
      return false;
    }

    // Validate expected feature count (18 features)
    int64_t expected_features = 18;
    int64_t model_features = m_input_node_dims[1];
    if (model_features != -1 && model_features != expected_features) {
      sql_print_warning("Query_arbitrator: Model expects %lld features, but we provide %lld", model_features,
                        expected_features);
    }

    // Output metadata
    size_t num_output_nodes = m_session->GetOutputCount();
    if (num_output_nodes < 1) {
      sql_print_error("Query_arbitrator: No output nodes found");
      return false;
    }

    // Get output name
    auto output_name_ptr = m_session->GetOutputNameAllocated(0, allocator);
    m_output_node_names_storage.push_back(std::string(output_name_ptr.get()));
    m_output_node_names.push_back(m_output_node_names_storage.back().c_str());
  } catch (const Ort::Exception &e) {
    sql_print_error("Query_arbitrator: failed to load model from %s: %s", model_path.c_str(), e.what());
    m_session.reset();
    m_session_options.reset();
    m_env.reset();
    return false;
  } catch (const std::exception &e) {
    sql_print_error("Query_arbitrator: failed to load model from %s: %s", model_path.c_str(), e.what());
    m_session.reset();
    m_session_options.reset();
    m_env.reset();
    return false;
  }

  m_model_loaded = true;
  sql_print_information("Query_arbitrator: Successfully loaded model from %s", model_path.c_str());
  sql_print_information("Query_arbitrator: Input node: %s, shape: [%lld, %lld]", m_input_node_names[0],
                        m_input_node_dims[0], m_input_node_dims[1]);
  sql_print_information("Query_arbitrator: Output node: %s", m_output_node_names[0]);

  return true;
}

// Helper function to estimate table cardinality at pre-prepare stage
static double estimate_table_cardinality(TABLE *table) {
  if (!table || !table->file) return 0.0;

  // Get statistics from storage engine
  ha_rows records = table->file->stats.records;

  // If stats are stale or unavailable, try to get fresh stats
  if (records == 0) {
    table->file->info(HA_STATUS_VARIABLE | HA_STATUS_NO_LOCK);
    records = table->file->stats.records;
  }

  return static_cast<double>(records);
}

static void walk_item_for_subqueries(Item *item, double &total_scan_rows, double &total_cost, int depth = 0);

static void accumulate_subquery_cost(Query_block *qb, double &total_scan_rows, double &total_cost, int depth = 0) {
  if (!qb || depth > 8) return;

  for (Table_ref *tl = qb->get_table_list(); tl != nullptr; tl = tl->next_local) {
    if (tl->is_view_or_derived() || !tl->table) continue;
    double card = estimate_table_cardinality(tl->table);
    if (qb->where_cond() && tl->table->s->keys > 0) {
      total_scan_rows += card * 0.1;
      total_cost += card * 0.1 * 1.1;
    } else {
      total_scan_rows += card;
      total_cost += card * 1.1;
    }
  }

  for (Item *item : qb->fields) walk_item_for_subqueries(item, total_scan_rows, total_cost, depth);

  // dealing with subqueries in HAVING and WHERE clauses.
  walk_item_for_subqueries(qb->having_cond(), total_scan_rows, total_cost, depth);
  walk_item_for_subqueries(qb->where_cond(), total_scan_rows, total_cost, depth);
}

// `depth` is carried through rather than restarted at 1 on every descent: it
// used to be passed as the literal 1 here, so accumulate_subquery_cost()'s
// `depth > 8` guard could never fire and nesting was bounded only by the
// query's own nesting.
static void walk_item_for_subqueries(Item *item, double &total_scan_rows, double &total_cost, int depth) {
  if (!item || depth > 8) return;
  if (auto *sub = dynamic_cast<Item_subselect *>(item)) {
    if (Query_expression *unit = sub->query_expr()) {
      for (Query_block *inner = unit->first_query_block(); inner != nullptr; inner = inner->next_query_block())
        accumulate_subquery_cost(inner, total_scan_rows, total_cost, depth + 1);
    }
    return;
  }

  if (item->type() == Item::COND_ITEM) {
    auto *cond = static_cast<Item_cond *>(item);
    List_iterator<Item> it(*cond->argument_list());
    while (Item *child = it++) walk_item_for_subqueries(child, total_scan_rows, total_cost, depth);
  }
}

Query_arbitrator::QueryFeatures Query_arbitrator::extract_features(THD *thd, Query_block *qb) {
  QueryFeatures features;
  if (!qb) return features;

  /*
    The primary engine has already been optimized by the time this runs
    (SecondaryEnginePrePrepareHook calls cache_primary_plan_info() first), so
    four of these features exist as measured facts about the plan MySQL chose.
    Prefer them over re-deriving approximations from the parse tree: the
    approximations below cost the same to compute and are strictly worse --
    `base_table_sum_nrows * 1.1 * table_count` in particular is unrelated to
    the optimizer's cost, and "there is a WHERE and the table has an index"
    is unrelated to whether the plan actually reaches it through one.

    A context with no tables means no plan was cached (or the statement has no
    base tables); the heuristics stay as the fallback for that case.
  */
  auto *stmt_context = thd != nullptr ? thd->secondary_engine_statement_context() : nullptr;
  const bool have_primary_plan = stmt_context != nullptr && !stmt_context->get_query_tables().empty();

  Table_ref *tables_list = qb->get_table_list();

  int table_count = 0;
  int base_table_count = 0;
  double base_table_sum_nrows = 0.0;

  features.mysql_total_ts_nrows = 0.0;
  features.count_ref_index_ts = 0;
  features.are_all_ts_index_ref = true;

  // One pass over the table list, not two. estimate_table_cardinality() issues
  // a real handler::info(HA_STATUS_VARIABLE) whenever stats.records is 0, and
  // the two loops this replaces each called it for the same table -- so a
  // table with cold stats paid for two storage-engine calls on the optimizer
  // path of every query considered for offload.
  const bool has_where = qb->where_cond() != nullptr;
  for (Table_ref *tl = tables_list; tl != nullptr; tl = tl->next_local) {
    ++table_count;
    if (tl->is_view_or_derived()) continue;

    // Counted for every base table, with or without a resolved TABLE -- as
    // before; only the cardinality and the access classification need one.
    ++base_table_count;
    TABLE *table = tl->table;
    if (table == nullptr) continue;

    const double card = estimate_table_cardinality(table);
    base_table_sum_nrows += card;

    if (has_where && table->s->keys > 0) {
      ++features.count_ref_index_ts;
    } else {
      features.mysql_total_ts_nrows += card;
      features.are_all_ts_index_ref = false;
    }
  }

  features.table_count = table_count;
  features.count_all_base_tables = base_table_count;
  features.base_table_sum_nrows = base_table_sum_nrows;

  features.mysql_cost = base_table_sum_nrows * 1.1 * (table_count > 1 ? table_count : 1);

  if (have_primary_plan) {
    // f_MySQLCost: the primary optimizer's own estimate for the plan it chose.
    features.mysql_cost = stmt_context->get_primary_cost();
    // f_BaseTableSumNrows: handler row counts of the base tables in that plan.
    features.base_table_sum_nrows = static_cast<double>(stmt_context->get_base_table_rows());
    // f_count_ref_index_ts / f_are_all_ts_index_ref: how the plan reaches its
    // tables, read off the access paths instead of guessed from key presence.
    features.count_ref_index_ts = static_cast<int>(stmt_context->get_count_ref_index_ts());
    features.are_all_ts_index_ref = stmt_context->are_all_ts_index_ref();
    // Rows still reached by a full scan. No cached per-table access type to
    // subtract, so this stays an approximation -- but of real cardinalities:
    // nothing when every table is index-reached, the whole input otherwise.
    features.mysql_total_ts_nrows = features.are_all_ts_index_ref ? 0.0 : features.base_table_sum_nrows;
  }

  features.estimated_rows = features.base_table_sum_nrows;

  if (qb->where_cond()) features.estimated_rows *= 0.1;
  if (qb->group_list.elements > 0) features.estimated_rows *= 0.01;
  if (qb->has_limit() && qb->select_limit) {
    ha_rows lv = qb->select_limit->val_uint();
    if (static_cast<double>(lv) < features.estimated_rows) features.estimated_rows = static_cast<double>(lv);
  }

  features.has_having = (qb->having_cond() != nullptr);
  features.has_group_by = (qb->group_list.elements > 0);
  features.has_rollup = (qb->olap == ROLLUP_TYPE);
  features.has_order_by = (qb->order_list.elements > 0);
  features.has_limit = qb->has_limit();
  features.has_join = (table_count > 1);
  features.has_subquery =
      (qb->has_sj_candidates() || qb->materialized_derived_table_count > 0 || qb->n_scalar_subqueries > 0);

  features.has_aggregation = features.has_group_by;
  if (!features.has_aggregation) {
    for (Item *item : qb->fields) {
      if (item->type() == Item::SUM_FUNC_ITEM) {
        features.has_aggregation = true;
        break;
      }
    }
  }

  features.select_list_size = static_cast<int>(qb->fields.size());
  features.where_condition_count = 0;
  if (Item *cond = qb->where_cond()) {
    if (cond->type() == Item::COND_ITEM)
      features.where_condition_count = static_cast<int>(static_cast<Item_cond *>(cond)->argument_list()->size());
    else
      features.where_condition_count = 1;
  }

  if (features.has_subquery) {
    double sub_scan = 0.0, sub_cost = 0.0;
    walk_item_for_subqueries(qb->having_cond(), sub_scan, sub_cost);
    walk_item_for_subqueries(qb->where_cond(), sub_scan, sub_cost);
    // SELECT list scalar subqueries（such as: SELECT (SELECT ...) ...）
    for (Item *item : qb->fields) walk_item_for_subqueries(item, sub_scan, sub_cost);

    features.mysql_total_ts_nrows += sub_scan;
    features.mysql_cost += sub_cost;
  }

  return features;
}

std::vector<float> Query_arbitrator::features_to_vector(const QueryFeatures &features) const {
  // CRITICAL: Feature order must match training data exactly
  return {
      static_cast<float>(features.mysql_total_ts_nrows),   // 0
      static_cast<float>(features.mysql_cost),             // 1
      static_cast<float>(features.count_all_base_tables),  // 2
      static_cast<float>(features.count_ref_index_ts),     // 3
      static_cast<float>(features.base_table_sum_nrows),   // 4
      features.are_all_ts_index_ref ? 1.0f : 0.0f,         // 5
      static_cast<float>(features.table_count),            // 6
      features.has_having ? 1.0f : 0.0f,                   // 7
      features.has_group_by ? 1.0f : 0.0f,                 // 8
      features.has_rollup ? 1.0f : 0.0f,                   // 9
      features.has_order_by ? 1.0f : 0.0f,                 // 10
      features.has_limit ? 1.0f : 0.0f,                    // 11
      features.has_join ? 1.0f : 0.0f,                     // 12
      features.has_subquery ? 1.0f : 0.0f,                 // 13
      features.has_aggregation ? 1.0f : 0.0f,              // 14
      static_cast<float>(features.select_list_size),       // 15
      static_cast<float>(features.where_condition_count),  // 16
      static_cast<float>(features.estimated_rows)          // 17
  };
}

Query_arbitrator::WHERE2GO Query_arbitrator::predict_with_features(const QueryFeatures &features) {
  if (!m_model_loaded || !m_session) {
    sql_print_warning("Query_arbitrator: Model not loaded, defaulting to PRIMARY");
    return WHERE2GO::TO_PRIMARY;
  }

  std::vector<float> feature_values = features_to_vector(features);
  if (m_input_node_dims.size() != 2) return WHERE2GO::TO_PRIMARY;
  for (float value : feature_values) {
    if (!std::isfinite(value)) return WHERE2GO::TO_PRIMARY;
  }
  if (m_input_node_dims[1] != -1 && static_cast<int64_t>(feature_values.size()) != m_input_node_dims[1]) {
    sql_print_error("Query_arbitrator: Feature count mismatch. Expected %lld, got %zu", m_input_node_dims[1],
                    feature_values.size());
    return WHERE2GO::TO_PRIMARY;
  }

  // Inference is advisory: a model that fails must not escape into the SQL
  // layer or fail an otherwise executable primary-engine query.
  float prediction_score = 0.0f;
  try {
    std::vector<int64_t> input_shape = {1, static_cast<int64_t>(feature_values.size())};
    Ort::MemoryInfo memory_info = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);

    Ort::Value input_tensor = Ort::Value::CreateTensor<float>(memory_info, feature_values.data(), feature_values.size(),
                                                              input_shape.data(), input_shape.size());

    auto output_tensors = m_session->Run(Ort::RunOptions{nullptr}, m_input_node_names.data(), &input_tensor, 1,
                                         m_output_node_names.data(), 1);

    if (output_tensors.size() != 1 || !output_tensors[0].IsTensor()) return WHERE2GO::TO_PRIMARY;
    auto type_info = output_tensors[0].GetTensorTypeAndShapeInfo();
    if (type_info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) return WHERE2GO::TO_PRIMARY;
    const auto shape = type_info.GetShape();
    const auto count = type_info.GetElementCount();
    const bool scalar_score = (shape == std::vector<int64_t>{1} || shape == std::vector<int64_t>{1, 1});
    const bool class_scores = shape == std::vector<int64_t>{1, 2};
    if ((!scalar_score && !class_scores) || count != (class_scores ? 2u : 1u)) return WHERE2GO::TO_PRIMARY;
    const float *output_data = output_tensors[0].GetTensorData<float>();
    prediction_score = output_data[class_scores ? 1 : 0];
  } catch (const std::exception &error) {
    sql_print_warning("Query_arbitrator: Inference failed; using PRIMARY: %s", error.what());
    return WHERE2GO::TO_PRIMARY;
  } catch (...) {
    sql_print_warning("Query_arbitrator: Inference failed; using PRIMARY");
    return WHERE2GO::TO_PRIMARY;
  }
  if (!std::isfinite(prediction_score)) return WHERE2GO::TO_PRIMARY;

  // Apply threshold
  int olap_score = (int)features.has_group_by + (int)features.has_having + (int)features.has_aggregation +
                   (int)features.has_order_by + (int)features.has_subquery;
  float effective_threshold = TO_RAPID_THRESHOLD;
  if (olap_score >= Query_arbitrator::OLAP_FEATURE_THRESHOLD)
    effective_threshold *= Query_arbitrator::OLAP_FACTOR;  // Reduce threshold for complex OLAP queries

  WHERE2GO decision = prediction_score > effective_threshold ? WHERE2GO::TO_SECONDARY : WHERE2GO::TO_PRIMARY;

#ifndef NDEBUG
  // effective_threshold, not TO_RAPID_THRESHOLD: the OLAP adjustment above is
  // what the comparison actually used, and a log that disagrees with the
  // decision it explains is worse than no log.
  sql_print_information("Query_arbitrator: Prediction score=%.4f, threshold=%.2f, decision=%s", prediction_score,
                        effective_threshold, decision == WHERE2GO::TO_SECONDARY ? "TO_SECONDARY" : "TO_PRIMARY");
#endif
  return decision;
}

void Query_arbitrator::log_decision(const QueryFeatures &features, WHERE2GO decision) {
  std::ostringstream log;
  log << "Selective offload classifier: ";
  log << "f_MySQLCost=" << features.mysql_cost << ", ";
  log << "f_mysql_total_ts_nrows=" << features.mysql_total_ts_nrows << ", ";
  log << "f_count_all_base_tables=" << features.count_all_base_tables << ", ";
  log << "f_count_ref_index_ts=" << features.count_ref_index_ts << ", ";
  log << "f_BaseTableSumNrows=" << features.base_table_sum_nrows << ", ";
  log << "f_are_all_ts_index_ref=" << (features.are_all_ts_index_ref ? "true" : "false") << ", ";
  log << "table_count=" << features.table_count << ", ";
  log << "has_aggregation=" << (features.has_aggregation ? "true" : "false") << ", ";
  log << "has_group_by=" << (features.has_group_by ? "true" : "false") << ", ";
  log << "has_join=" << (features.has_join ? "true" : "false") << " | ";
  log << "outcome=" << (decision == WHERE2GO::TO_SECONDARY ? "TO_SECONDARY(1)" : "TO_PRIMARY(0)");

  sql_print_information("%s", log.str().c_str());
}

Query_arbitrator::WHERE2GO Query_arbitrator::predict(THD *thd, Query_block *qb) {
  if (!qb) {
    sql_print_warning("Query_arbitrator: NULL Query_block pointer, defaulting to PRIMARY");
    return WHERE2GO::TO_PRIMARY;
  }

  // A local, not a member. These used to land in Query_arbitrator::
  // m_last_features -- state on a process-wide singleton, written by every
  // thread that optimizes a query. Two sessions optimizing at once raced on
  // the assignment, so predict_with_features() could classify a mixture of two
  // queries' features and the log could attribute one session's plan to
  // another's. Nothing needs the value to outlive the call.
  //
  // Extraction, inference and logging are all advisory: a failure here must not
  // fail an otherwise executable primary-engine query.
  try {
    const QueryFeatures features = extract_features(thd, qb);

    // Perform ML-based prediction
    WHERE2GO decision = predict_with_features(features);

#ifndef NDEBUG
    // Log decision
    log_decision(features, decision);
#endif
    return decision;
  } catch (const std::exception &error) {
    sql_print_warning("Query_arbitrator: Feature extraction or logging failed; using PRIMARY: %s", error.what());
    return WHERE2GO::TO_PRIMARY;
  } catch (...) {
    sql_print_warning("Query_arbitrator: Feature extraction or logging failed; using PRIMARY");
    return WHERE2GO::TO_PRIMARY;
  }
}

// cost threshold classifier for determining which engine should to go.
// returns true goes to secondary engine, otherwise, false go to innodb.
bool Query_arbitrator::standard_cost_threshold_classifier(THD *thd) {
  if (thd->variables.use_secondary_engine == SECONDARY_ENGINE_FORCED) return true;

  auto stmt_context = thd->secondary_engine_statement_context();
  assert(stmt_context);

  ShannonBase::ML::Query_arbitrator::WHERE2GO where{ShannonBase::ML::Query_arbitrator::WHERE2GO::TO_PRIMARY};
  std::string text, reason, threshold_str(std::to_string(thd->variables.secondary_engine_cost_threshold));

  if (stmt_context->get_primary_cost() > thd->variables.secondary_engine_cost_threshold) {
    reason = "The estimated query cost does exceed secondary_engine_cost_threshold, goes to secondary engine.";
    reason.append("cost: ").append(std::to_string(thd->m_current_query_cost)).append(", threshold: ");
    reason.append(threshold_str);
    text = "secondary_engine_used";
    where = ShannonBase::ML::Query_arbitrator::WHERE2GO::TO_SECONDARY;
  } else {
    reason = "The estimated query cost does not exceed secondary_engine_cost_threshold, goes to primary engine.";
    reason.append("cost: ").append(std::to_string(thd->m_current_query_cost)).append(", threshold: ");
    reason.append(threshold_str);
    text = "secondary_engine_not_used";
    where = ShannonBase::ML::Query_arbitrator::WHERE2GO::TO_PRIMARY;
  }

  ShannonBase::Utils::Util::write_trace_reason(thd, text.c_str(), reason.c_str());

  return (where == ShannonBase::ML::Query_arbitrator::WHERE2GO::TO_SECONDARY) ? true : false;
}

//  decision tree classifier for determining which engine should to go.
// returns true goes to secondary engine, otherwise, false go to innodb.
bool Query_arbitrator::decision_tree_classifier(THD *thd) {
  std::string text, reason;

  // Validate THD and query structure
  if (!thd || !thd->lex || !thd->lex->unit || !thd->lex->unit->first_query_block()) {
    text = "secondary_engine_not_used";
    reason = "Invalid query structure";
    ShannonBase::Utils::Util::write_trace_reason(thd, text.c_str(), reason.c_str());
    return false;
  }

  std::shared_ptr<ShannonBase::ML::Query_arbitrator> qa = ShannonBase::ML::Query_arbitrator::instance();
  if (!qa) {
    std::string home_path(mysql_llm_home);
    if (home_path.empty()) home_path = mysql_home;
    const std::string model_path = home_path + "llm-models/shannon_rapid_classifier.onnx";

    if (!ShannonBase::ML::Query_arbitrator::initialize(model_path)) {
      text = "secondary_engine_not_used";
      reason = "ML model not available, fallback to primary";
      ShannonBase::Utils::Util::write_trace_reason(thd, text.c_str(), reason.c_str());
      return false;
    }
    qa = ShannonBase::ML::Query_arbitrator::instance();
  }

  if (!qa) return false;  // Shutdown may race with lazy initialization.

  // Get Query_block (available at pre-prepare stage)
  Query_block *qb = thd->lex->unit->first_query_block();

  // Make prediction using Query_block instead of JOIN
  auto where = qa->predict(thd, qb);

  if (where == ShannonBase::ML::Query_arbitrator::WHERE2GO::TO_SECONDARY) {
    text = "secondary_engine_used";
    reason = "Query_arbitrator prediction: OLAP query suitable for secondary engine";
  } else {
    text = "secondary_engine_not_used";
    reason = "Query_arbitrator prediction: OLTP query, use primary engine";
  }
  ShannonBase::Utils::Util::write_trace_reason(thd, text.c_str(), reason.c_str());

  return (where == ShannonBase::ML::Query_arbitrator::WHERE2GO::TO_SECONDARY);
}

// dynamic feature normalization for determining which engine should to go.
// returns true goes to secondary engine, otherwise, false go to innodb.
//
// Reached from SecondaryEnginePrePrepareHook() (ha_shannon_rapid.cc) whenever
// dynamic_offloads is ON (the default), the query is not "very fast", and
// change propagation is still in flight -- i.e. this is the routing decision
// for exactly the window in which Rapid's copy may be stale. Each guard below
// returns false for "a reason to stay on InnoDB was found", so falling through
// all of them means no such reason exists and the query may be offloaded. The
// final statement used to return false as well, which contradicted the
// contract above and kept every such query on InnoDB, making the per-table
// pop-queue guard pointless.
bool Query_arbitrator::dynamic_feature_normalization(THD *thd) {
  auto stmt_context = thd->secondary_engine_statement_context();
  assert(stmt_context);

  // If queue is too long or CP is too long, this mechanism wants to progressively start
  // shifting queries to mysql, moving gradually towards the heavier queries
  if (ShannonBase::Populate::Populator::active() &&
      ShannonBase::Populate::shannon_pop_data_sz.load(std::memory_order_relaxed) >
          ShannonBase::SHANNON_MAX_POPULATION_BUFFER_SIZE) {
    return false;
  }

  // to checkts whether query involves tables are still in pop queue. if yes, go innodb.
  if (thd->variables.use_secondary_engine != SECONDARY_ENGINE_FORCED) {
    for (auto &table_ref : stmt_context->get_query_tables()) {
      auto share = ShannonBase::shannon_loaded_tables->get(table_ref->db, table_ref->table_name);
      auto table_id = share ? share->m_tableid : 0;
      if (ShannonBase::Populate::pop_buff_contains(table_id)) return false;  // still in propation processing.
      if (ShannonBase::Populate::Populator::mark_table_required(table_id)) return false;
    }
  }

  return true;
}

// check whether the dictionary encoding projection is supported or not.
// returns true if supported to innodb, otherwise, false to secondary engine.
// RAPID info such as rapid base table cardinality,
//   |     dict encoding projection, varlen projection size, rapid queue
//   |     size in to decide if query should be offloaded to RAPID.
bool Query_arbitrator::check_dict_encoding_projection(THD *thd) {
  auto imcs_instance = ShannonBase::Imcs::Imcs::instance();
  if (!imcs_instance) return true;  // To InnoDB.

  auto table_ref = thd->lex->unit->first_query_block()->leaf_tables;
  for (; table_ref; table_ref = table_ref->next_leaf) {
    if (table_ref->is_view_or_derived()) continue;
    auto share = ShannonBase::shannon_loaded_tables->get(table_ref->db, table_ref->table_name);
    if (!share) return true;

    auto table_id = share->m_tableid;
    auto rpd_table = imcs_instance->get_rpd_table(table_id);
    if (!rpd_table) return true;

    const auto &rapid_fields = rpd_table->meta().fields;
    size_t rapid_idx = 0;
    for (auto j = 0u; j < table_ref->table->s->fields; j++) {
      auto field_ptr = *(table_ref->table->field + j);
      if (field_ptr->is_flag_set(NOT_SECONDARY_FLAG)) continue;  // not in RAPID, skip both indices

      if (rapid_idx >= rapid_fields.size()) return true;
      auto dict_entry = rapid_fields[rapid_idx].dictionary.get();
      if (!dict_entry) return true;  // defensive: unpopulated dict entry
      if (dict_entry->get_algo() == ShannonBase::Compress::ENCODING_TYPE::NONE) return true;
      ++rapid_idx;  // only advance RAPID index for columns that exist in RAPID
    }
  }

  return false;  // to offload RAPID
}

}  // namespace ML
}  // namespace ShannonBase