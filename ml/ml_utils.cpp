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

   The fundmental code for ML.

   Copyright (c) 2023-, Shannon Data AI and/or its affiliates.
*/

#include "ml_utils.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <unordered_map>

#ifdef SHANNONBASE_LIGHTGBM_CUDA
#include <cuda_runtime_api.h>
#endif

#include "include/my_inttypes.h"
#include "mysql/strings/dtoa.h"

#include "decimal.h"
#include "sql-common/json_dom.h"
#include "sql/auth/auth_common.h"
#include "sql/binlog.h"
#include "sql/current_thd.h"
#include "sql/dd/cache/dictionary_client.h"
#include "sql/derror.h"  //ER_TH
#include "sql/field.h"
#include "sql/handler.h"
#include "sql/lock.h"  // mysql_lock_tables, mysql_unlock_tables
#include "sql/sql_base.h"
#include "sql/sql_class.h"
#include "sql/table.h"
#include "sql/thd_raii.h"
#include "sql/transaction.h"  // trans_commit_stmt

#include "ml_algorithm.h"
#include "storage/rapid_engine/include/rapid_config.h"      //loaded table.
#include "storage/rapid_engine/include/rapid_table_info.h"  //loaded table.
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace ML {
namespace {
const std::string model_label_key(1, '\0');
}
// clang-format off
std::map<std::string, ML_TASK_TYPE_T, std::less<>> OPT_TASKS_MAP = {
    {"", ML_TASK_TYPE_T::UNKNOWN},
    {"CLASSIFICATION", ML_TASK_TYPE_T::CLASSIFICATION},
    {"REGRESSION", ML_TASK_TYPE_T::REGRESSION},
    {"FORECASTING", ML_TASK_TYPE_T::FORECASTING},
    {"ANOMALY_DETECTION", ML_TASK_TYPE_T::ANOMALY_DETECTION},
    {"LOG_ANOMALY_DETECTION", ML_TASK_TYPE_T::LOG_ANOMALY_DETECTION},
    {"RECOMMENDATION", ML_TASK_TYPE_T::RECOMMENDATION},
    {"TOPIC_MODELING", ML_TASK_TYPE_T::TOPIC_MODELING}};

std::map<ML_TASK_TYPE_T, std::string> TASK_NAMES_MAP = {
    {ML_TASK_TYPE_T::CLASSIFICATION, "CLASSIFICATION"},
    {ML_TASK_TYPE_T::REGRESSION, "REGRESSION"},
    {ML_TASK_TYPE_T::FORECASTING, "FORECASTING"},
    {ML_TASK_TYPE_T::ANOMALY_DETECTION, "ANOMALY_DETECTION"},
    {ML_TASK_TYPE_T::LOG_ANOMALY_DETECTION, "LOG_ANOMALY_DETECTION"},
    {ML_TASK_TYPE_T::RECOMMENDATION, "RECOMMENDATION"},
    {ML_TASK_TYPE_T::TOPIC_MODELING, "TOPIC_MODELING"}};

std::map<std::string, MODEL_PREDICTION_EXP_T, std::less<>> MODEL_EXPLAINERS_MAP = {
    {"MODEL_PERMUTATION_IMPORTANCE", MODEL_PREDICTION_EXP_T::MODEL_PERMUTATION_IMPORTANCE},
    {"MODEL_SHAP", MODEL_PREDICTION_EXP_T::MODEL_SHAP},
    {"MODEL_FAST_SHAP", MODEL_PREDICTION_EXP_T::MODEL_FAST_SHAP},
    {"MODEL_PARTIAL_DEPENDENCE", MODEL_PREDICTION_EXP_T::MODEL_PARTIAL_DEPENDENCE},
    {"PREDICT_PERMUTATION_IMPORTANCE", MODEL_PREDICTION_EXP_T::PREDICT_PERMUTATION_IMPORTANCE},
    {"PREDICT_SHAP", MODEL_PREDICTION_EXP_T::PREDICT_SHAP}};

std::map<MODEL_STATUS_T, std::string> MODEL_STATUS_MAP = {
    {MODEL_STATUS_T::CREATING, "CREATEING"},
    {MODEL_STATUS_T::READY, "READY"},
    {MODEL_STATUS_T::ERROR, "ERROR"}};

std::map<MODEL_FORMAT_T, std::string> MODEL_FORMATS_MAP = {
    {MODEL_FORMAT_T::VER_1, "HWMLv1.0"},
    {MODEL_FORMAT_T::VER_2, "HWMLv2.0"},
    {MODEL_FORMAT_T::ONNX, "ONNX"}};

std::map<MODEL_QUALITY_T, std::string> MODEL_QUALITIES_MAP = {
    {MODEL_QUALITY_T::LOW, "LOW"},
    {MODEL_QUALITY_T::HIGH, "HIGH"}};

const std::map<std::string, std::string> Utils::METRIC_MAP = {
    {"ACCURACY", "accuracy"},
    {"BALANCED_ACCURACY", "balanced_accuracy"},
    {"F1", "f1"},
    {"NEG_LOG_LOSS", "logloss"},
    {"PRECISION", "precision"},
    {"RECALL", "recall"},
    {"ROC_AUC", "auc"},
    {"NEG_MEAN_ABSOLUTE_ERROR", "mae"},
    {"NEG_MEAN_SQUARED_ERROR", "mse"},
    {"R2", "r2"},
    {"NEG_MAX_ABSOLUTE_ERROR", "max_absolute_error"},
    {"NEG_MEAN_ABS_SCALED_ERROR", "mean_absolute_scaled_error"},
    {"NEG_ROOT_MEAN_SQUARED_ERROR", "rmse"},
    {"NEG_ROOT_MEAN_SQUARED_PERCENT_ERROR", "root_mean_squared_percent_error"},
    {"NEG_SYM_MEAN_ABS_PERCENT_ERROR", "symmetric_mean_absolute_percent_error"}
};
// clang-format on

int Utils::resolve_optimization_metric(const std::string &optimization_metric, std::string &resolved_metric) {
  std::string key(optimization_metric);
  std::transform(key.begin(), key.end(), key.begin(), ::toupper);
  auto it = METRIC_MAP.find(key);
  if (it == METRIC_MAP.end()) {
    std::ostringstream err;
    err << "unsupported optimization_metric: " << optimization_metric;
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }
  resolved_metric = it->second;
  return 0;
}

int Utils::splitString(const std::string &str, char delimiter, std::vector<std::string> &result) {
  std::stringstream ss(str);
  std::string item;

  while (std::getline(ss, item, delimiter)) {
    // to erase the space chars.
    item.erase(0, item.find_first_not_of(" \t"));
    item.erase(item.find_last_not_of(" \t") + 1);
    result.push_back(item);
  }

  return 0;
}
std::string Utils::read_file(std::string &file_path) {
  if (check_valid_path(file_path.c_str(), file_path.length())) return "";

  // Sized read: a model file can be gigabytes, and reading it through an
  // ostringstream would keep two copies alive at once.
  std::ifstream file(file_path.c_str(), std::ios::binary | std::ios::ate);
  if (!file) return "";
  const std::streamsize size = file.tellg();
  if (size <= 0) return "";
  std::string content(static_cast<size_t>(size), '\0');
  file.seekg(0, std::ios::beg);
  if (!file.read(content.data(), size)) return "";
  return content;
}

int Utils::parse_json(Json_wrapper &options, OPTION_VALUE_T &option_value, std::string &key, size_t depth) {
  // SQL NULL / omitted options are an empty wrapper, not a JSON type to inspect.
  if (options.empty()) return 0;
  enum_json_type type = options.type();
  // Treat strings saved in opaque as plain json strings
  // @see val_json_func_field_subselect()
  if (type == enum_json_type::J_OPAQUE && options.field_type() == MYSQL_TYPE_VAR_STRING)
    type = enum_json_type::J_STRING;

  switch (type) {
    case enum_json_type::J_TIME:
    case enum_json_type::J_DATE:
    case enum_json_type::J_DATETIME:
    case enum_json_type::J_TIMESTAMP:
      assert(false);
      break;
    case enum_json_type::J_ARRAY: {
      const size_t array_len = options.length();
      for (uint32 i = 0; i < array_len; ++i) {
        auto opt = options[i];
        if (parse_json(opt, option_value, key, depth)) return true; /* purecov: inspected */
      }
      break;
    }
    case enum_json_type::J_BOOLEAN: {
      options.get_boolean() ? option_value[key].push_back("true") : option_value[key].push_back("false");
    } break;
    case enum_json_type::J_DECIMAL: {
      my_decimal value;
      String buffer;
      if (options.get_decimal_data(&value) || my_decimal2string(E_DEC_FATAL_ERROR, &value, &buffer)) return 1;
      option_value[key].emplace_back(buffer.ptr(), buffer.length());
      break;
    }
    case enum_json_type::J_DOUBLE: {
      char buffer[64];
      const size_t len = my_gcvt(options.get_double(), MY_GCVT_ARG_DOUBLE, sizeof(buffer) - 1, buffer, nullptr);
      option_value[key].emplace_back(buffer, len);
      break;
    }
    case enum_json_type::J_INT: {
      auto int_value = std::to_string(options.get_int());
      option_value[key].push_back(int_value);
      break;
    }
    case enum_json_type::J_NULL:
      option_value[key].push_back("null");
      break;
    case enum_json_type::J_OBJECT: {
      for (const auto &iter : Json_object_wrapper(options)) {
        const MYSQL_LEX_CSTRING &key_lex = iter.first;
        std::string option_key(key_lex.str, key_lex.length);
        if (option_key.length()) option_value[option_key];
        auto iter_value = iter.second;
        if (parse_json(iter_value, option_value, option_key, depth)) return true; /* purecov: inspected */
      }
      break;
    }
    case enum_json_type::J_OPAQUE: {
      assert(false);
      break;
    }
    case enum_json_type::J_STRING: {
      std::string data_str(options.get_data(), options.get_data_length());
      option_value[key].push_back(data_str);
      break;
    }
    case enum_json_type::J_UINT: {
      auto int_value = std::to_string(options.get_uint());
      option_value[key].push_back(int_value);
      break;
    }
    default:
      /* purecov: begin inspected */
      DBUG_PRINT("info", ("JSON wrapper: unexpected type %d", static_cast<int>(options.type())));
      assert(false);
      my_error(ER_INTERNAL_ERROR, MYF(0), "JSON wrapper: unexpected type");
      /* purecov: end inspected */
  }
  return 0;
}

void Utils::parse_common_options(Json_wrapper &options, std::vector<std::string> &include_cols,
                                 std::vector<std::string> &exclude_cols, std::vector<std::string> &model_list,
                                 std::vector<std::string> &exclude_model_list, std::string &optimization_metric,
                                 std::string &notes) {
  if (options.empty()) return;
  OPTION_VALUE_T opt_values;
  std::string keystr;
  parse_json(options, opt_values, keystr, 0);

  auto it = opt_values.find(ML_KEYWORDS::include_column_list);
  if (it != opt_values.end()) include_cols = it->second;

  it = opt_values.find(ML_KEYWORDS::exclude_column_list);
  if (it != opt_values.end()) exclude_cols = it->second;

  it = opt_values.find(ML_KEYWORDS::model_list);
  if (it != opt_values.end()) model_list = it->second;

  it = opt_values.find(ML_KEYWORDS::exclude_model_list);
  if (it != opt_values.end()) exclude_model_list = it->second;

  it = opt_values.find(ML_KEYWORDS::optimization_metric);
  if (it != opt_values.end() && !it->second.empty()) optimization_metric = it->second[0];

  it = opt_values.find(ML_KEYWORDS::notes);
  if (it != opt_values.end() && !it->second.empty()) notes = it->second[0];
}

void Utils::parse_semisupervised_options(Json_wrapper &experimental_obj, bool &semisupervised, int &min_labels,
                                         int &n_neighbors, std::string &ensemble_score) {
  semisupervised = false;
  min_labels = 20;
  n_neighbors = 5;
  ensemble_score = "f1";

  if (experimental_obj.empty() || experimental_obj.type() != enum_json_type::J_OBJECT) return;

  MYSQL_LEX_CSTRING key_semi = {STRING_WITH_LEN("semisupervised")};
  Json_wrapper semi_wrapper = experimental_obj.lookup(key_semi);
  if (semi_wrapper.empty() || semi_wrapper.type() != enum_json_type::J_OBJECT) return;

  semisupervised = true;

  MYSQL_LEX_CSTRING key_sub = {STRING_WITH_LEN("supervised_submodel_options")};
  Json_wrapper sub_wrapper = semi_wrapper.lookup(key_sub);
  if (!sub_wrapper.empty() && sub_wrapper.type() == enum_json_type::J_OBJECT) {
    MYSQL_LEX_CSTRING key_nn = {STRING_WITH_LEN("n_neighbors")};
    Json_wrapper nn_wrapper = sub_wrapper.lookup(key_nn);
    if (!nn_wrapper.empty() && nn_wrapper.type() == enum_json_type::J_INT) {
      n_neighbors = static_cast<int>(nn_wrapper.get_int());
      if (n_neighbors <= 0) n_neighbors = 5;
    }

    MYSQL_LEX_CSTRING key_ml = {STRING_WITH_LEN("min_labels")};
    Json_wrapper ml_wrapper = sub_wrapper.lookup(key_ml);
    if (!ml_wrapper.empty() && ml_wrapper.type() == enum_json_type::J_INT) {
      min_labels = static_cast<int>(ml_wrapper.get_int());
      if (min_labels <= 0) min_labels = 20;
    }
  }

  MYSQL_LEX_CSTRING key_es = {STRING_WITH_LEN("ensemble_score")};
  Json_wrapper es_wrapper = semi_wrapper.lookup(key_es);
  if (!es_wrapper.empty() && es_wrapper.type() == enum_json_type::J_STRING) {
    ensemble_score = std::string(es_wrapper.get_data(), es_wrapper.get_data_length());
    std::transform(ensemble_score.begin(), ensemble_score.end(), ensemble_score.begin(), ::tolower);
    if (ensemble_score != "accuracy" && ensemble_score != "precision" && ensemble_score != "recall" &&
        ensemble_score != "f1") {
      ensemble_score = "f1";
    }
  }
}

void Utils::parse_logad_options(Json_wrapper &options, std::string &additional_masking_regex, int &window_size,
                                int &window_stride, std::string &log_source_column, std::string &embedding_model,
                                std::string &keyword_model) {
  window_size = 10;
  window_stride = 3;
  embedding_model = "multilingual-e5-small";
  keyword_model = "tf-idf";
  if (options.empty()) return;

  MYSQL_LEX_CSTRING key_logad = {STRING_WITH_LEN(ML_KEYWORDS::logad_options)};
  Json_wrapper logad_wrapper = options.lookup(key_logad);
  if (logad_wrapper.empty() || logad_wrapper.type() != enum_json_type::J_OBJECT) return;

  OPTION_VALUE_T opt_values;
  std::string keystr;
  parse_json(logad_wrapper, opt_values, keystr, 0);

  auto it = opt_values.find(ML_KEYWORDS::additional_masking_regex);
  if (it != opt_values.end() && !it->second.empty()) additional_masking_regex = it->second[0];

  it = opt_values.find(ML_KEYWORDS::window_size);
  if (it != opt_values.end() && !it->second.empty()) window_size = Utils::to_int_or(it->second[0], window_size);

  it = opt_values.find(ML_KEYWORDS::window_stride);
  if (it != opt_values.end() && !it->second.empty()) window_stride = Utils::to_int_or(it->second[0], window_stride);

  it = opt_values.find(ML_KEYWORDS::log_source_column);
  if (it != opt_values.end() && !it->second.empty()) log_source_column = it->second[0];

  it = opt_values.find(ML_KEYWORDS::embedding_model);
  if (it != opt_values.end() && !it->second.empty()) embedding_model = it->second[0];

  it = opt_values.find(ML_KEYWORDS::keyword_model);
  if (it != opt_values.end() && !it->second.empty()) keyword_model = it->second[0];

  if (embedding_model.empty() && keyword_model.empty()) {
    my_error(ER_ML_FAIL, MYF(0), "embedding_model and keyword_model cannot both be NULL for log_anomaly_detection");
  }
}

int Utils::validate_table_size(TABLE *table) {
  if (!table) return HA_ERR_GENERIC;

  // Check column count (max 1017)
  if (table->s->fields > 1017) {
    std::ostringstream err;
    err << "Table has " << table->s->fields << " columns, exceeding the maximum of 1017";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }

  // Check row count (max 100 million) and table size (max 10 GB).
  // Refresh the statistics once and read both limits off the same snapshot.
  // stats.records is only an estimate for most engines -- InnoDB does not set
  // HA_STATS_RECORDS_IS_EXACT -- so gating on that flag would skip the row
  // check entirely for exactly the tables it is meant to protect.
  table->file->info(HA_STATUS_VARIABLE | HA_STATUS_NO_LOCK);
  ha_rows estimated_rows = table->file->stats.records;

  if (estimated_rows > 100000000) {
    std::ostringstream err;
    err << "Table has approximately " << estimated_rows << " rows, exceeding the maximum of 100 million";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }

  // Estimate table size (data_length + index_length). max_data_file_length is
  // the largest file the engine would allow, not a size in use, so it must not
  // be part of the sum.
  auto table_size_bytes = table->file->stats.data_file_length + table->file->stats.index_file_length;
  constexpr ha_rows MAX_TABLE_SIZE = 10ULL * 1024 * 1024 * 1024;  // 10 GB
  if (table_size_bytes > MAX_TABLE_SIZE) {
    std::ostringstream err;
    err << "Table size (" << (table_size_bytes / (1024 * 1024 * 1024)) << " GB) exceeds the maximum of 10 GB";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }
  return 0;
}

int Utils::validate_target_not_text(TABLE *table, const std::string &target_name) {
  if (target_name.empty()) return 0;
  for (uint i = 0; i < table->s->fields; i++) {
    Field *field = table->field[i];
    if (field->field_name == target_name) {
      // TEXT types: BLOB, MEDIUM_BLOB, LONG_BLOB, TINY_BLOB
      if (field->type() == MYSQL_TYPE_BLOB || field->type() == MYSQL_TYPE_MEDIUM_BLOB ||
          field->type() == MYSQL_TYPE_LONG_BLOB || field->type() == MYSQL_TYPE_TINY_BLOB) {
        std::ostringstream err;
        err << "MySQL HeatWave AutoML does not support a text target column: " << target_name;
        my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
        return HA_ERR_GENERIC;
      }
      return 0;
    }
  }
  return 0;
}

void Utils::apply_exclude_model_list(std::vector<std::string> &model_list,
                                     const std::vector<std::string> &exclude_model_list) {
  if (exclude_model_list.empty()) return;
  model_list.erase(std::remove_if(model_list.begin(), model_list.end(),
                                  [&](const std::string &m) {
                                    return std::find(exclude_model_list.begin(), exclude_model_list.end(), m) !=
                                           exclude_model_list.end();
                                  }),
                   model_list.end());
}

int Utils::check_table_available(std::string &sch_tb_name) {
  std::string schema_name, table_name;
  std::ostringstream err;

  auto pos = sch_tb_name.find('.');
  if (pos != std::string::npos) {
    schema_name = sch_tb_name.substr(0, pos);
    table_name = sch_tb_name.substr(pos + 1);
  } else
    return HA_ERR_GENERIC;

  auto share = ShannonBase::shannon_loaded_tables->get(schema_name.c_str(), table_name.c_str());
  if (!share) {
    err << sch_tb_name << " NOT loaded into rapid engine for ML";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }
  return 0;
}

// open table by name. return table ptr, otherwise return nullptr.
TABLE *Utils::open_table_by_name(const std::string &schema_name, const std::string &table_name, thr_lock_type lk_mode) {
  THD *thd = current_thd;
  /**
   * due to in function, `select xxxx`, when the statment executed, it enter lock table mode
   * but there's not even a opened table, so that, here we try to open a table, it failed before
   * exiting the lock table mode. such as executing `selecct ml_predict_row(xxx) int xx;`
   */
  const bool is_write = (lk_mode >= TL_WRITE_ALLOW_WRITE);
  const enum_mdl_type mdl_type = is_write ? MDL_SHARED_WRITE : MDL_SHARED_READ;

  const char *schema_str = strmake_root(thd->mem_root, schema_name.c_str(), schema_name.size());
  const char *table_str = strmake_root(thd->mem_root, table_name.c_str(), table_name.size());
  auto table_list = new (thd->mem_root) Table_ref(schema_str, table_str, lk_mode);
  table_list->set_lock({lk_mode, THR_DEFAULT});

  MDL_REQUEST_INIT(&table_list->mdl_request,
                   MDL_key::TABLE,    // namespace
                   schema_str,        // db
                   table_str,         // name
                   mdl_type,          // type
                   MDL_TRANSACTION);  // duration

  uint counter{0};
  uint flags = MYSQL_OPEN_GET_NEW_TABLE | MYSQL_OPEN_IGNORE_FLUSH;
  if (open_tables(thd, &table_list, &counter, flags)) return nullptr;

  // if (table_list.table && table_list.table->s) {
  //    table_list.table->alias = table_list.table->s->table_name.str;
  // }
  return table_list->table;
}

int Utils::close_table(TABLE *table [[maybe_unused]]) {
  assert(table);
  // The table will be closed by `close_thread_tables()` in the caller.
  // No manual cleanup is required here.
  // close_thread_table(current_thd, &table);
  return 0;
}

handler *Utils::get_primary_handler(TABLE *source_table_ptr) {
  // The defined secondary engine must be the name of a valid storage engine.
  if (!source_table_ptr) return nullptr;

  return source_table_ptr->file;
}

handler *Utils::get_secondary_handler(TABLE *source_table_ptr) {
  // The defined secondary engine must be the name of a valid storage engine.
  if (!source_table_ptr) return nullptr;

  THD *thd = current_thd;
  plugin_ref plugin = ha_resolve_by_name(thd, &source_table_ptr->s->secondary_engine, false);
  if ((plugin == nullptr) || !plugin_is_ready(source_table_ptr->s->secondary_engine, MYSQL_STORAGE_ENGINE_PLUGIN)) {
    push_warning_printf(thd, Sql_condition::SL_WARNING, ER_UNKNOWN_STORAGE_ENGINE,
                        ER_THD(thd, ER_UNKNOWN_STORAGE_ENGINE), source_table_ptr->s->secondary_engine.str);
    return nullptr;
  }

  // The engine must support being used as a secondary engine.
  handlerton *hton = plugin_data<handlerton *>(plugin);
  if (!(hton->flags & HTON_IS_SECONDARY_ENGINE)) {
    my_error(ER_ML_FAIL, MYF(0), "Unsupported secondary storage engine");
    return nullptr;
  }

  // Get handler to the secondary engine into which the table will be loaded.
  const bool is_partitioned = source_table_ptr->s->m_part_info != nullptr;
  return get_new_handler(source_table_ptr->s, is_partitioned, thd->mem_root, hton);
}

int Utils::get_txt2num_dict(Json_wrapper &model_meta, txt2numeric_map_t &txt2num_dict) {
  auto labels = model_meta.lookup({"class_labels", sizeof("class_labels") - 1});
  if (!labels.empty() && labels.type() == enum_json_type::J_ARRAY) {
    auto &classes = txt2num_dict[model_label_key];
    for (size_t i = 0; i < labels.length(); ++i) {
      auto label = labels[i];
      if (label.type() != enum_json_type::J_STRING) return HA_ERR_GENERIC;
      classes.emplace(label.get_data(), label.get_data_length());
    }
  }
  MYSQL_LEX_CSTRING lex_key;
  lex_key.str = ML_KEYWORDS::txt2num_dict;
  lex_key.length = strlen(lex_key.str);
  auto result = model_meta.lookup(lex_key);
  // build_up_model_metadata() only writes txt2num_dict when the training data
  // actually held text columns, so a model whose features are all numeric has
  // no such key. That is "nothing to map", not a failure: reporting an error
  // here made ML_PREDICT_ROW return a bare NULL with no diagnostic at all.
  if (result.empty() || result.type() != enum_json_type::J_OBJECT) return 0;

  OPTION_VALUE_T dict_opt;
  std::string strkey;
  if (Utils::parse_json(result, dict_opt, strkey, 0)) return HA_ERR_GENERIC;
  for (auto &it : dict_opt) {
    auto name = it.first;
    std::set<std::string> val_set;
    for (auto val_str : it.second) {
      val_set.insert(val_str);
    }
    txt2num_dict.insert({name, val_set});
  }
  return 0;
}

// return the # of rows read from table successfully. otherwise, 0.
// a new param, check_condition needed? std::function<void(double)> ? to check the data must satisfy the the condition.
int Utils::read_evaluation_data(TABLE *table, std::vector<double> &data, std::vector<std::string> &features,
                                std::string &target, std::vector<float> &labels, int &n_class,
                                std::string &model_handle, bool classification) {
  Json_wrapper meta;
  if (read_model_content(model_handle, meta)) {
    if (!current_thd->is_error()) my_error(ER_ML_FAIL, MYF(0), "Cannot read model metadata");
    return 0;
  }
  txt2numeric_map_t dictionary;
  return read_data(table, data, features, target, labels, n_class, dictionary, nullptr, nullptr, classification, &meta);
}

int Utils::read_data(TABLE *table, std::vector<double> &train_data, std::vector<std::string> &features_name,
                     std::string &label_name, std::vector<float> &label_data, int &n_class,
                     txt2numeric_map_t &txt2numeric_dict, const std::vector<std::string> *include_cols,
                     const std::vector<std::string> *exclude_cols, bool classification, Json_wrapper *model_meta) {
  THD *thd = current_thd;
  const auto fail = [thd](const char *message) {
    if (!thd->is_error()) my_error(ER_ML_FAIL, MYF(0), message);
    return 0;
  };
  if (!ShannonBase::shannon_loaded_tables->get(table->s->db.str, table->s->table_name.str))
    return fail("ML input table is not loaded into Rapid");

  auto find_field = [&](const std::string &name) -> Field * {
    for (uint i = 0; i < table->s->fields; ++i) {
      Field *field = table->field[i];
      if (!field->is_flag_set(NOT_SECONDARY_FLAG) && name == field->field_name) return field;
    }
    return nullptr;
  };
  Field *label = label_name.empty() ? nullptr : find_field(label_name);
  if ((!label_name.empty() || classification) && !label) return fail("ML target column is missing from Rapid");

  if (model_meta) {
    const auto names = model_meta->lookup({ML_KEYWORDS::column_names, strlen(ML_KEYWORDS::column_names)});
    if (names.empty() || names.type() != enum_json_type::J_ARRAY || get_txt2num_dict(*model_meta, txt2numeric_dict))
      return fail("Invalid model feature metadata");
    if (classification && !txt2numeric_dict.contains(model_label_key))
      return fail("Classification evaluation requires model class_labels metadata");
    features_name.clear();
    for (size_t i = 0; i < names.length(); ++i) {
      const auto name = names[i];
      if (name.type() != enum_json_type::J_STRING) return fail("Invalid model feature name");
      features_name.emplace_back(name.get_data(), name.get_data_length());
    }
  } else {
    for (uint i = 0; i < table->s->fields; ++i) {
      Field *field = table->field[i];
      if (field == label || field->is_flag_set(NOT_SECONDARY_FLAG)) continue;
      std::string name(field->field_name);
      if (include_cols && !include_cols->empty() &&
          std::find(include_cols->begin(), include_cols->end(), name) == include_cols->end())
        continue;
      if (exclude_cols && std::find(exclude_cols->begin(), exclude_cols->end(), name) != exclude_cols->end()) continue;
      features_name.push_back(std::move(name));
    }
  }
  if (features_name.empty()) return fail("ML input has no features");

  // Keep provisional codes during the scan and remap once the sorted model
  // vocabulary is known. No second scan of the training snapshot is needed.
  struct Vocabulary {
    std::unordered_map<std::string, size_t> codes;
    std::vector<std::string> values;
    size_t encode(const std::string &value) {
      auto [it, inserted] = codes.try_emplace(value, values.size());
      if (inserted) values.push_back(value);
      return it->second;
    }
  };
  const auto is_text = [](Field *field) {
    return field->type() == MYSQL_TYPE_VARCHAR || field->type() == MYSQL_TYPE_VAR_STRING ||
           field->type() == MYSQL_TYPE_STRING;
  };
  const auto is_numeric = [](Field *field) {
    switch (field->type()) {
      case MYSQL_TYPE_TINY:
      case MYSQL_TYPE_SHORT:
      case MYSQL_TYPE_INT24:
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_LONGLONG:
      case MYSQL_TYPE_FLOAT:
      case MYSQL_TYPE_DOUBLE:
      case MYSQL_TYPE_DECIMAL:
      case MYSQL_TYPE_NEWDECIMAL:
      case MYSQL_TYPE_DATE:
      case MYSQL_TYPE_NEWDATE:
      case MYSQL_TYPE_DATETIME:
      case MYSQL_TYPE_TIMESTAMP:
      case MYSQL_TYPE_TIME:
      case MYSQL_TYPE_YEAR:
        return true;
      default:
        return false;
    }
  };
  const auto as_text = [](Field *field) {
    if (field->is_null()) return std::string("null");
    String buffer;
    buffer.set_charset(field->charset());
    const String *value = field->val_str(&buffer);
    return value ? std::string(value->ptr(), value->length()) : std::string("null");
  };

  std::vector<Field *> features;
  features.reserve(features_name.size());
  for (const auto &name : features_name) {
    Field *field = find_field(name);
    if (!field || field == label) return fail("ML input is missing a model feature");
    if (!is_numeric(field) && !is_text(field)) return fail("Unsupported ML feature type");
    features.push_back(field);
  }
  if (label && !is_numeric(label) && !(classification && is_text(label))) return fail("Unsupported ML target type");

  Table_ref *table_ref = table->pos_in_table_list;
  if (!table_ref) return fail("ML input has no table reference");
  if (check_table_access(thd, SELECT_ACL, table_ref, false, 1, false)) return 0;
  const auto denied = [&](Field *field) {
    return check_column_grant_in_table_ref(thd, table_ref, field->field_name, strlen(field->field_name), SELECT_ACL);
  };
  for (Field *field : features)
    if (denied(field)) return 0;
  if (label && denied(label)) return 0;

  const dd::Table *table_def{nullptr};
  const dd::cache::Dictionary_client::Auto_releaser releaser(thd->dd_client());
  if (thd->dd_client()->acquire(table->s->db.str, table->s->table_name.str, &table_def) || !table_def)
    return fail("ML read_data: failed to acquire dd::Table");

  unique_ptr_destroy_only<handler> sec_handler(Utils::get_secondary_handler(table));
  if (!sec_handler) return fail("ML read_data: failed to get secondary handler");
  if (sec_handler->ha_open(table, table->s->normalized_path.str, O_RDONLY, HA_OPEN_IGNORE_IF_LOCKED, table_def))
    return fail("ML read_data: ha_open failed on secondary engine");
  if (sec_handler->ha_external_lock(thd, F_RDLCK)) {
    sec_handler->ha_close();
    return fail("ML input lock failed");
  }

  ShannonBase::Utils::ColumnMapGuard col_guard(table, ShannonBase::Utils::ColumnMapGuard::TYPE::READ);
  if (sec_handler->ha_rnd_init(true)) {
    sec_handler->ha_external_lock(thd, F_UNLCK);
    sec_handler->ha_close();
    return fail("ML scan initialization failed");
  }

  std::vector<Vocabulary> dictionaries(features.size());
  Vocabulary classes;
  // Label dictionaries for new classifiers are stored separately from feature
  // dictionaries by using a key which cannot name a SQL column.
  const auto fitted_classes = txt2numeric_dict.find(model_label_key);
  int n_read = 0;
  int rc = 0;
  const char *read_error = nullptr;
  while (!thd->killed && (rc = sec_handler->ha_rnd_next(table->record[0])) == 0) {
    if (n_read == std::numeric_limits<int>::max()) {
      read_error = "ML input row count exceeds runtime capacity";
      break;
    }
    if (label) {
      if (label->is_null()) {
        read_error = "ML target contains NULL";
        break;
      }
      if (classification) {
        const auto value = as_text(label);
        if (fitted_classes != txt2numeric_dict.end()) {
          const auto &values = fitted_classes->second;
          auto it = values.find(value);
          if (it == values.end()) {
            read_error = "ML target contains a class unknown to the model";
            break;
          }
          label_data.push_back(static_cast<float>(std::distance(values.begin(), it)));
        } else {
          label_data.push_back(static_cast<float>(classes.encode(value)));
        }
      } else {
        const double value = label->val_real();
        if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max()) {
          read_error = "ML target is outside the supported numeric range";
          break;
        }
        label_data.push_back(static_cast<float>(value));
      }
    }
    for (size_t f = 0; f < features.size(); ++f) {
      Field *field = features[f];
      if (is_text(field)) {
        const auto value = as_text(field);
        train_data.push_back(model_meta ? ML_encode_feature(features_name[f], value, txt2numeric_dict)
                                        : static_cast<double>(dictionaries[f].encode(value)));
      } else {
        train_data.push_back(field->is_null() ? 0.0 : field->val_real());
      }
    }
    ++n_read;
  }

  const int end_error = sec_handler->ha_rnd_end();
  const int unlock_error = sec_handler->ha_external_lock(thd, F_UNLCK);
  const int close_error = sec_handler->ha_close();
  if (thd->killed || read_error || rc != HA_ERR_END_OF_FILE || end_error || unlock_error || close_error) {
    train_data.clear();
    label_data.clear();
    if (thd->killed) thd->send_kill_message();
    return fail(read_error ? read_error : "ML input scan failed");
  }

  if (fitted_classes != txt2numeric_dict.end())
    n_class = fitted_classes->second.size();
  else
    n_class = classes.values.size();
  if (!model_meta) {
    const auto sorted_codes = [](const Vocabulary &vocab, std::set<std::string> &sorted) {
      sorted.insert(vocab.values.begin(), vocab.values.end());
      std::vector<size_t> codes(vocab.values.size());
      size_t i = 0;
      for (const auto &v : sorted) codes[vocab.codes.at(v)] = i++;
      return codes;
    };
    for (size_t f = 0; f < features.size(); ++f) {
      if (!is_text(features[f])) continue;
      auto codes = sorted_codes(dictionaries[f], txt2numeric_dict[features_name[f]]);
      for (size_t i = f; i < train_data.size(); i += features.size()) {
        train_data[i] = static_cast<double>(codes[static_cast<size_t>(train_data[i])]);
      }
    }
    if (classification) {
      auto codes = sorted_codes(classes, txt2numeric_dict[model_label_key]);
      for (float &value : label_data) value = static_cast<float>(codes[static_cast<size_t>(value)]);
    }
  }
  return n_read;
}

Json_object *Utils::build_up_model_metadata(
    std::string &task, std::string &target_column_name, std::string &tain_table_name,
    std::vector<std::string> &featurs_name, Json_object *model_explanation, std::string &notes, std::string &format,
    std::string &status, std::string &model_quality, double training_time, std::string &algorithm_name,
    double training_score, size_t n_rows, size_t n_columns, size_t n_selected_rows, size_t n_selected_columns,
    std::string &optimization_metric, std::vector<std::string> &selected_column_names, double contamination,
    Json_wrapper *train_options, std::string &training_params, Json_object *onnx_inputs_info,
    Json_object *onnx_outputs_info, Json_object *training_drift_metric, size_t chunks,
    txt2numeric_map_t &txt2num_dict) {
  auto now = std::chrono::system_clock::now();
  auto now_seconds = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();

  Json_object *model_obj = new (std::nothrow) Json_object();
  if (model_obj == nullptr) return nullptr;

  if (training_params.empty()) training_params = "{}";

  model_obj->add_clone(ML_KEYWORDS::options, train_options->clone_dom().get());

  model_obj->add_alias(ML_KEYWORDS::training_params, new (std::nothrow) Json_string(training_params));
  model_obj->add_alias(ML_KEYWORDS::onnx_inputs_info, onnx_inputs_info);
  model_obj->add_alias(ML_KEYWORDS::onnx_outputs_info, onnx_outputs_info);
  model_obj->add_alias(ML_KEYWORDS::training_drift_metric, training_drift_metric);

  model_obj->add_alias(ML_KEYWORDS::task, new (std::nothrow) Json_string(task));
  model_obj->add_alias(ML_KEYWORDS::build_timestamp, new (std::nothrow) Json_double(now_seconds));
  model_obj->add_alias(ML_KEYWORDS::target_column_name, new (std::nothrow) Json_string(target_column_name));
  model_obj->add_alias(ML_KEYWORDS::train_table_name, new (std::nothrow) Json_string(tain_table_name));

  Json_array *column_names_arr = new (std::nothrow) Json_array();
  for (auto &feature_name : featurs_name) column_names_arr->append_alias(new (std::nothrow) Json_string(feature_name));
  model_obj->add_alias(ML_KEYWORDS::column_names, column_names_arr);

  model_obj->add_alias(ML_KEYWORDS::model_explanation, model_explanation);

  model_obj->add_alias(ML_KEYWORDS::notes, new (std::nothrow) Json_string(notes));
  model_obj->add_alias(ML_KEYWORDS::format, new (std::nothrow) Json_string(format));
  model_obj->add_alias(ML_KEYWORDS::status, new (std::nothrow) Json_string(status));

  model_obj->add_alias(ML_KEYWORDS::model_quality, new (std::nothrow) Json_string(model_quality));
  model_obj->add_alias(ML_KEYWORDS::training_time, new (std::nothrow) Json_double(training_time));
  model_obj->add_alias(ML_KEYWORDS::algorithm_name, new (std::nothrow) Json_string(algorithm_name));
  model_obj->add_alias(ML_KEYWORDS::training_score, new (std::nothrow) Json_double(training_score));
  model_obj->add_alias(ML_KEYWORDS::n_rows, new (std::nothrow) Json_int(n_rows));
  model_obj->add_alias(ML_KEYWORDS::n_columns, new (std::nothrow) Json_int(n_columns));
  model_obj->add_alias(ML_KEYWORDS::n_selected_rows, new (std::nothrow) Json_int(n_selected_rows));
  model_obj->add_alias(ML_KEYWORDS::n_selected_columns, new (std::nothrow) Json_int(n_selected_columns));
  model_obj->add_alias(ML_KEYWORDS::optimization_metric, new (std::nothrow) Json_string(optimization_metric));

  Json_array *selected_column_names_arr = new (std::nothrow) Json_array();
  for (auto &sel_col_name : selected_column_names)
    selected_column_names_arr->append_alias(new (std::nothrow) Json_string(sel_col_name));
  model_obj->add_alias(ML_KEYWORDS::selected_column_names, selected_column_names_arr);

  model_obj->add_alias(ML_KEYWORDS::contamination, new (std::nothrow) Json_double(contamination));
  model_obj->add_alias(ML_KEYWORDS::chunks, new (std::nothrow) Json_double(chunks));

  if (!txt2num_dict.empty()) {
    Json_object *txt2num_dict_obj = new (std::nothrow) Json_object();
    for (const auto &iter : txt2num_dict) {
      Json_array *value_arr = new (std::nothrow) Json_array();
      for (const auto &val : iter.second) value_arr->append_alias(new (std::nothrow) Json_string(val));
      if (iter.first == model_label_key)
        model_obj->add_alias("class_labels", value_arr);
      else
        txt2num_dict_obj->add_alias(iter.first, value_arr);
    }
    model_obj->add_alias(ML_KEYWORDS::txt2num_dict, txt2num_dict_obj);
  }
  return model_obj;
}

BoosterHandle Utils::load_trained_model_from_string(std::string &model_content) {
  BoosterHandle handle{nullptr};
  int n_iteration;
  auto ret = LGBM_BoosterLoadModelFromString(model_content.c_str(), &n_iteration, &handle);
  return (ret == 0) ? handle : nullptr;
}

std::string current_model_owner() {
  const auto owner = current_thd->security_context()->priv_user();
  return std::string(owner.str, owner.length);
}

namespace {
thread_local Model_read_scope *active_model_scope = nullptr;
}

Model_read_scope::Model_read_scope(Model_key key, Prepared_model_ptr model)
    : m_key(std::move(key)), m_model(std::move(model)), m_previous(active_model_scope) {
  active_model_scope = this;
}

Model_read_scope::~Model_read_scope() {
  assert(active_model_scope == this);
  active_model_scope = m_previous;
}

Prepared_model_ptr Model_read_scope::find(const Model_key &key) {
  if (active_model_scope && active_model_scope->m_key == key) return active_model_scope->m_model;
  return nullptr;
}

Prepared_model_ptr Utils::register_prepared_model(const std::string &model_handle_name, std::string model_content,
                                                  std::shared_ptr<const Topic_model> topic_model) {
  auto model = std::make_shared<Prepared_model>();
  model->content_size = model_content.size();
  auto handle_name = model_handle_name;
  Json_wrapper metadata;
  if (read_model_content(handle_name, metadata)) return nullptr;
  model->metadata = metadata.clone_dom();
  if (!model->metadata) return nullptr;

  model->topic_model = std::move(topic_model);
  if (!model->topic_model && !model_content.empty()) {
    BoosterHandle handle{nullptr};
    int n_iteration{0};
    if (LGBM_BoosterLoadModelFromString(model_content.c_str(), &n_iteration, &handle) || !handle) {
      std::ostringstream err;
      err << model_handle_name << " can not load model from content string";
      my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
      return nullptr;
    }
    model->booster = std::shared_ptr<void>(handle, [](void *h) {
      if (h) LGBM_BoosterFree(h);
    });

    int num_class{1};
    if (LGBM_BoosterGetNumClasses(handle, &num_class) == 0 && num_class > 1) model->num_class = num_class;
  }

  // LightGBM keeps its own parsed copy, so the serialized bytes are dead weight
  // from here on. Releasing them now keeps a large model from being resident
  // twice for the whole lifetime of the handle.
  std::string().swap(model_content);

  {
    std::lock_guard<std::mutex> lock(models_mutex);
    if (!Loaded_models.emplace(Model_key{current_model_owner(), model_handle_name}, model).second) {
      const auto message = model_handle_name + " has been loaded";
      my_error(ER_ML_FAIL, MYF(0), message.c_str());
      return nullptr;
    }
  }
  Utils::invalidate_model_meta_cache();
  return model;
}

Prepared_model_ptr Utils::get_prepared_model(const std::string &model_handle_name) {
  const Model_key key{current_model_owner(), model_handle_name};
  if (auto scoped = Model_read_scope::find(key)) return scoped;
  std::lock_guard<std::mutex> lock(models_mutex);
  auto it = Loaded_models.find(key);
  if (it == Loaded_models.end() || !it->second) {
    std::ostringstream err;
    err << model_handle_name << " has not been loaded";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return nullptr;
  }
  return it->second;
}

int Utils::unregister_prepared_model(const std::string &model_handle_name) {
  int ret{HA_ERR_GENERIC};
  {
    std::lock_guard<std::mutex> lock(models_mutex);
    const Model_key key{current_model_owner(), model_handle_name};
    const auto scoped = Model_read_scope::find(key);
    const auto it = Loaded_models.find(key);
    if (it != Loaded_models.end() && (!scoped || scoped == it->second)) {
      Loaded_models.erase(it);
      ret = 0;
    }
  }
  Utils::invalidate_model_meta_cache();
  return ret;
}

int Utils::ML_predict_batch(const Prepared_model_ptr &model, const double *data, size_t nrow, size_t ncol, int type,
                            std::vector<double> &predictions) {
  assert(type == C_API_PREDICT_NORMAL || type == C_API_PREDICT_RAW_SCORE || type == C_API_PREDICT_LEAF_INDEX ||
         type == C_API_PREDICT_CONTRIB);
  if (!model || !model->handle() || data == nullptr || nrow == 0 || ncol == 0 ||
      nrow > static_cast<size_t>(std::numeric_limits<int32_t>::max()) ||
      ncol > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
    return HA_ERR_GENERIC;

  // Ask LightGBM for the exact output size instead of guessing num_class * nrow:
  // leaf index and feature contributions emit more than one value per row.
  int64_t out_len{0};
  if (LGBM_BoosterCalcNumPredict(model->handle(), static_cast<int>(nrow), type, 0, -1, &out_len) || out_len <= 0)
    return HA_ERR_GENERIC;

  predictions.resize(static_cast<size_t>(out_len), 0.0);
  int64_t written{0};
  // clang-format off
  auto ret = LGBM_BoosterPredictForMat(model->handle(),  /* model handler */
                                       data,              /* test data */
                                       C_API_DTYPE_FLOAT64, /* testing data type */
                                       static_cast<int>(nrow), /* # of testing data */
                                       static_cast<int>(ncol), /* # of features of testing data */
                                       1,                  /* row-based format */
                                       type,               /* What should be predicted */
                                       0,                  /* Start index of the iteration */
                                       -1,                 /* # of iteration for prediction, <= 0 no limit */
                                       "",                 /* params */
                                       &written,           /* Length of output result[out] */
                                       predictions.data()); /* Pointer to array with predictions[out] */
  // clang-format on
  if (ret || written <= 0 || static_cast<size_t>(written) > predictions.size()) return HA_ERR_GENERIC;
  predictions.resize(static_cast<size_t>(written));
  return 0;
}

double Utils::ML_encode_feature(const std::string &feature_name, const std::string &value,
                                const txt2numeric_map_t &txt2numeric_dict) {
  auto dict_it = txt2numeric_dict.find(feature_name);
  if (dict_it == txt2numeric_dict.end()) {
    // A NULL feature reaches us as the literal "null" (see parse_json), and
    // std::stod throws on it; read_data() feeds NULL numerics to training as 0.0.
    return Utils::to_double_or(value, 0.0);
  }

  // Text field: map to the index the model was trained with.
  const auto &txt2num = dict_it->second;
  if (txt2num.empty()) return 0.0;
  auto it = std::find(txt2num.begin(), txt2num.end(), value);
  return (it != txt2num.end()) ? static_cast<double>(std::distance(txt2num.begin(), it))
                               : static_cast<double>(txt2num.size());  // unknown value
}

double Utils::to_double_or(const std::string &str, double default_value) {
  if (str.empty()) return default_value;
  try {
    size_t pos = 0;
    double val = std::stod(str, &pos);
    // Reject trailing garbage ("1.5abc") the same way a wholly non-numeric
    // value is rejected, rather than silently keeping the leading number.
    while (pos < str.size() && std::isspace(static_cast<unsigned char>(str[pos]))) pos++;
    if (pos != str.size()) return default_value;
    // std::stod parses "nan" and "inf" happily, and a NaN slips through every
    // range check a caller makes on the result.
    return std::isfinite(val) ? val : default_value;
  } catch (const std::exception &) {
    return default_value;
  }
}

int Utils::to_int_or(const std::string &str, int default_value) {
  if (str.empty()) return default_value;
  try {
    size_t pos = 0;
    int val = std::stoi(str, &pos);
    while (pos < str.size() && std::isspace(static_cast<unsigned char>(str[pos]))) pos++;
    return (pos == str.size()) ? val : default_value;
  } catch (const std::exception &) {
    return default_value;
  }
}

double Utils::option_to_double_or(const OPTION_VALUE_T &options, const char *key, double default_value) {
  auto it = options.find(key);
  if (it == options.end() || it->second.empty()) return default_value;
  return Utils::to_double_or(it->second[0], default_value);
}

int Utils::option_to_int_or(const OPTION_VALUE_T &options, const char *key, int default_value) {
  auto it = options.find(key);
  if (it == options.end() || it->second.empty()) return default_value;
  return Utils::to_int_or(it->second[0], default_value);
}

int Utils::update_model_in_catalog(TABLE *table, const std::string &model_handle, size_t field_no,
                                   const std::string &field_value) {
  THD *thd = current_thd;
  Disable_binlog_guard binlog_guard(thd);

  if (trans_commit_stmt(thd) || trans_commit(thd)) return HA_ERR_GENERIC;

  table->reginfo.lock_type = TL_WRITE;
  MYSQL_LOCK *table_lock = mysql_lock_tables(thd, &table, 1, 0);
  if (!table_lock) return HA_ERR_GENERIC;
  auto unlock_table = [&] { mysql_unlock_tables(thd, table_lock); };

  if (table->file->inited == handler::NONE && table->file->ha_rnd_init(true)) {
    unlock_table();
    return HA_ERR_GENERIC;
  }

  MY_BITMAP read_bm, write_bm;
  uint32_t read_buf[bitmap_buffer_size(MAX_FIELDS) / sizeof(uint32_t) + 1]{};
  uint32_t write_buf[bitmap_buffer_size(MAX_FIELDS) / sizeof(uint32_t) + 1]{};
  bitmap_init(&read_bm, read_buf, table->s->fields);
  bitmap_init(&write_bm, write_buf, table->s->fields);
  bitmap_set_bit(&read_bm, static_cast<uint>(MODEL_CATALOG_FIELD_INDEX::MODEL_HANDLE));
  bitmap_set_bit(&read_bm, static_cast<uint>(field_no));
  bitmap_set_bit(&write_bm, static_cast<uint>(field_no));

  MY_BITMAP *saved_read = table->read_set;
  MY_BITMAP *saved_write = table->write_set;
  table->read_set = &read_bm;
  table->write_set = &write_bm;

  auto restore = [&] {
    table->read_set = saved_read;
    table->write_set = saved_write;
  };

  int ret = HA_ERR_KEY_NOT_FOUND;
  Json_wrapper json_wrapper_holder;
  while (table->file->ha_rnd_next(table->record[0]) != HA_ERR_END_OF_FILE) {
    String handle_name;
    Field *handle_field = table->field[static_cast<int>(MODEL_CATALOG_FIELD_INDEX::MODEL_HANDLE)];
    handle_field->val_str(&handle_name);
    if (strcmp(handle_name.c_ptr_safe(), model_handle.c_str()) != 0) continue;

    store_record(table, record[1]);

    switch (field_no) {
      case static_cast<size_t>(MODEL_CATALOG_FIELD_INDEX::MODEL_EXPLANATION): {
        Field_json *json_field = down_cast<Field_json *>(table->field[static_cast<int>(field_no)]);
        Json_dom_ptr dom = Json_dom::parse(
            field_value.c_str(), field_value.length(), [](const char *, size_t) { assert(false); },
            [] { assert(false); });
        if (!dom) {
          ret = HA_ERR_GENERIC;
          goto done;
        }

        json_wrapper_holder = Json_wrapper(std::move(dom));
        json_field->set_notnull();
        if (json_field->store_json(&json_wrapper_holder)) {
          ret = HA_ERR_GENERIC;
          goto done;
        }
        break;
      }
      default:
        ret = HA_ERR_GENERIC;
        goto done;
    }
    ret = table->file->ha_update_row(table->record[1], table->record[0]);
    if (ret == HA_ERR_RECORD_IS_THE_SAME) ret = 0;
    break;
  }
done:
  table->file->ha_rnd_end();
  unlock_table();
  restore();

  if (ret == 0) {
    if (trans_commit_stmt(thd) || trans_commit(thd)) return HA_ERR_GENERIC;
  } else {
    trans_rollback_stmt(thd);
    trans_rollback(thd);
  }
  return ret;
}

namespace {
// Cached MODEL_CATALOG.MODEL_METADATA rows, keyed by "user.handle". Metadata is
// far smaller than the model object, but a wide categorical dictionary can still
// reach megabytes, so the cache is byte-capped and refuses what does not fit.
constexpr size_t kModelMetaCacheMaxBytes = 8 * 1024 * 1024;
constexpr size_t kModelMetaCacheMaxEntries = 256;
// Plain SQL DML on the catalog tables is invisible in-process; expire entries so
// an out-of-band change cannot be served forever.
constexpr std::chrono::seconds kModelMetaCacheTtl{60};

struct Model_meta_cache_entry {
  Json_dom_ptr dom;
  size_t bytes{0};
  uint64_t last_used{0};
  std::chrono::steady_clock::time_point loaded_at;
};

std::mutex model_meta_cache_mutex;
std::unordered_map<std::string, Model_meta_cache_entry> model_meta_cache;
size_t model_meta_cache_bytes{0};
uint64_t model_meta_cache_clock{0};

// Caller holds model_meta_cache_mutex.
void erase_meta_cache_entry(std::unordered_map<std::string, Model_meta_cache_entry>::iterator it) {
  model_meta_cache_bytes -= it->second.bytes;
  model_meta_cache.erase(it);
}

void cache_model_meta(const std::string &key, Json_wrapper &meta) {
  String serialized;
  if (meta.to_string(&serialized, false, "model_metadata", [] { assert(false); })) return;
  const size_t bytes = serialized.length();
  // Bigger than the whole budget: caching it would cost more than the catalog
  // read it saves, so serve it straight from the table every time.
  if (bytes == 0 || bytes > kModelMetaCacheMaxBytes) return;

  Json_dom_ptr dom = meta.clone_dom();
  if (!dom) return;

  std::lock_guard<std::mutex> lock(model_meta_cache_mutex);
  auto existing = model_meta_cache.find(key);
  if (existing != model_meta_cache.end()) erase_meta_cache_entry(existing);

  while (!model_meta_cache.empty() && (model_meta_cache.size() >= kModelMetaCacheMaxEntries ||
                                       model_meta_cache_bytes + bytes > kModelMetaCacheMaxBytes)) {
    auto victim = std::min_element(model_meta_cache.begin(), model_meta_cache.end(), [](const auto &l, const auto &r) {
      return l.second.last_used < r.second.last_used;
    });
    erase_meta_cache_entry(victim);
  }

  model_meta_cache.emplace(
      key, Model_meta_cache_entry{std::move(dom), bytes, ++model_meta_cache_clock, std::chrono::steady_clock::now()});
  model_meta_cache_bytes += bytes;
}
}  // namespace

void Utils::invalidate_model_meta_cache() {
  std::lock_guard<std::mutex> lock(model_meta_cache_mutex);
  model_meta_cache.clear();
  model_meta_cache_bytes = 0;
}

int Utils::read_model_content(std::string &model_handle_name, Json_wrapper &options) {
  const std::string model_user_name = current_model_owner();
  if (auto scoped = Model_read_scope::find({model_user_name, model_handle_name}); scoped && scoped->metadata) {
    auto copy = scoped->metadata->clone();
    if (!copy) return HA_ERR_GENERIC;
    options = Json_wrapper(std::move(copy));
    return 0;
  }
  std::string meta_cache_key = model_user_name + "." + model_handle_name;

  // Fast path: a hit costs neither a table open nor an MDL ticket, which is what
  // makes the per-row ML_MODEL_PREDICT_ROW path affordable.
  {
    std::lock_guard<std::mutex> lock(model_meta_cache_mutex);
    auto it = model_meta_cache.find(meta_cache_key);
    if (it != model_meta_cache.end()) {
      if (std::chrono::steady_clock::now() - it->second.loaded_at <= kModelMetaCacheTtl) {
        Json_dom_ptr copy = it->second.dom ? it->second.dom->clone() : nullptr;
        if (copy) {
          it->second.last_used = ++model_meta_cache_clock;
          options = Json_wrapper(std::move(copy));
          return 0;
        }
      } else {
        erase_meta_cache_entry(it);
      }
    }
  }

  std::string model_schema_name = "ML_SCHEMA_" + model_user_name;
  TableGuard catalog_table(Utils::open_table_by_name(model_schema_name, "MODEL_CATALOG", TL_READ));
  auto *cat_table_ptr = catalog_table.get();
  if (!cat_table_ptr) return HA_ERR_GENERIC;
  Table_ref *ref = cat_table_ptr->pos_in_table_list;
  if (!ref || check_table_access(current_thd, SELECT_ACL, ref, false, 1, false)) return HA_ERR_GENERIC;
  for (uint i = 0; i < cat_table_ptr->s->fields; ++i) {
    const char *name = cat_table_ptr->field[i]->field_name;
    if (check_column_grant_in_table_ref(current_thd, ref, name, strlen(name), SELECT_ACL)) return HA_ERR_GENERIC;
  }
  cat_table_ptr->file->init_table_handle_for_HANDLER();

  // get the model content from model catalog table by model handle name. table
  my_bitmap_map *old_map = tmp_use_all_columns(cat_table_ptr, cat_table_ptr->read_set);
  if (cat_table_ptr->file->ha_external_lock(current_thd, F_RDLCK)) {
    if (old_map) tmp_restore_column_map(cat_table_ptr->read_set, old_map);
    return HA_ERR_GENERIC;
  }

  if (cat_table_ptr->file->inited == handler::NONE && cat_table_ptr->file->ha_rnd_init(true)) {
    if (old_map) tmp_restore_column_map(cat_table_ptr->read_set, old_map);
    cat_table_ptr->file->ha_external_lock(current_thd, F_UNLCK);
    return HA_ERR_GENERIC;
  }

  int scan_err = 0;
  bool row_found = false, meta_read = false;
  for (;;) {
    // Only END_OF_FILE ends the scan cleanly. Testing for it alone would spin
    // forever on any other error, so stop on those too (a deleted record is
    // simply skipped).
    int rc = cat_table_ptr->file->ha_rnd_next(cat_table_ptr->record[0]);
    if (rc == HA_ERR_END_OF_FILE) break;
    if (rc == HA_ERR_RECORD_DELETED) continue;
    if (rc != 0) {
      scan_err = rc;
      break;
    }
    // handle_name.
    String handle_name;
    auto field_ptr = *(cat_table_ptr->field + static_cast<int>(MODEL_CATALOG_FIELD_INDEX::MODEL_HANDLE));
    if (field_ptr->is_null()) continue;
    handle_name.set_charset(field_ptr->charset());
    String *handle = field_ptr->val_str(&handle_name);
    if (!handle) continue;

    if (likely(handle->length() != model_handle_name.size() ||
               memcmp(handle->ptr(), model_handle_name.c_str(), handle->length())))  // not this one.
      continue;
    else {
      row_found = true;
      // model object.[trainned model content]
      field_ptr = *(cat_table_ptr->field + static_cast<int>(MODEL_CATALOG_FIELD_INDEX::MODEL_METADATA));
      assert(field_ptr->type() == MYSQL_TYPE_JSON);
      Json_wrapper row_wrapper;
      if (!field_ptr->is_null() && !down_cast<Field_json *>(field_ptr)->val_json(&row_wrapper)) {
        // val_json() can reference the table's record buffer. Give the caller
        // an owning copy that outlives the statement's table cleanup.
        Json_dom_ptr meta_dom = row_wrapper.clone_dom();
        if (meta_dom) {
          options = Json_wrapper(std::move(meta_dom));
          meta_read = true;
        }
      }
      break;
    }
  }  // for

  if (old_map) tmp_restore_column_map(cat_table_ptr->read_set, old_map);
  cat_table_ptr->file->ha_rnd_end();
  cat_table_ptr->file->ha_external_lock(current_thd, F_UNLCK);

  if (scan_err) return HA_ERR_GENERIC;
  if (!meta_read) {
    // Returning 0 here would leave `options` untouched and let the caller carry
    // on as if the model existed. Only describe the failure when nothing else
    // has: an error already in flight (ER_NEED_REPREPARE, say) must survive.
    if (!current_thd->is_error()) {
      std::ostringstream err;
      err << model_handle_name
          << (row_found ? " has no metadata in the model catalog" : " does not exist in the model catalog");
      my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    }
    return HA_ERR_GENERIC;
  }

  cache_model_meta(meta_cache_key, options);
  return 0;
}

int Utils::read_model_object_content(std::string &model_handle_name, std::string &model_content) {
  model_content.clear();

  const std::string model_user_name = current_model_owner();
  std::string model_schema_name = "ML_SCHEMA_" + model_user_name;
  TableGuard catalog_table(Utils::open_table_by_name(model_schema_name, "MODEL_OBJECT_CATALOG", TL_READ));
  auto *cat_table_ptr = catalog_table.get();
  if (!cat_table_ptr) return HA_ERR_GENERIC;
  Table_ref *ref = cat_table_ptr->pos_in_table_list;
  if (!ref || check_table_access(current_thd, SELECT_ACL, ref, false, 1, false)) return HA_ERR_GENERIC;
  for (uint i = 0; i < cat_table_ptr->s->fields; ++i) {
    const char *name = cat_table_ptr->field[i]->field_name;
    if (check_column_grant_in_table_ref(current_thd, ref, name, strlen(name), SELECT_ACL)) return HA_ERR_GENERIC;
  }
  cat_table_ptr->file->init_table_handle_for_HANDLER();

  // get the model content from model catalog table by model handle name. table
  my_bitmap_map *old_map = tmp_use_all_columns(cat_table_ptr, cat_table_ptr->read_set);
  if (cat_table_ptr->file->ha_external_lock(current_thd, F_RDLCK)) {
    tmp_restore_column_map(cat_table_ptr->read_set, old_map);
    return HA_ERR_GENERIC;
  }

  if (cat_table_ptr->file->inited == handler::NONE && cat_table_ptr->file->ha_rnd_init(true)) {
    if (old_map) tmp_restore_column_map(cat_table_ptr->read_set, old_map);
    cat_table_ptr->file->ha_external_lock(current_thd, F_UNLCK);
    return HA_ERR_GENERIC;
  }

  struct Chunk {
    uint32_t chunk_id;
    size_t offset;
    size_t length;
  };
  std::vector<Chunk> chunks;
  // Chunks are written by ascending id and read back in primary-key order, so
  // the common case keeps one copy: append into model_content and remember where
  // each chunk landed. Only a genuinely out-of-order catalog costs a re-copy.
  bool in_order{true}, have_prev{false};
  uint32_t prev_chunk_id{0};

  int scan_err = 0;
  for (;;) {
    // Only END_OF_FILE ends the scan cleanly; any other error must break out
    // rather than spin (a deleted record is simply skipped).
    int rc = cat_table_ptr->file->ha_rnd_next(cat_table_ptr->record[0]);
    if (rc == HA_ERR_END_OF_FILE) break;
    if (rc == HA_ERR_RECORD_DELETED) continue;
    if (rc != 0) {
      scan_err = rc;
      break;
    }

    String handle_buf;
    Field *handle_field = cat_table_ptr->field[static_cast<int>(MODEL_OBJECT_CATALOG_FIELD_INDEX::MODEL_HANDLE)];
    if (handle_field->is_null()) continue;
    String *handle = handle_field->val_str(&handle_buf);

    if (handle && handle->length() == model_handle_name.size() &&
        memcmp(handle->ptr(), model_handle_name.c_str(), handle->length()) == 0) {
      Field *chunk_id_field = cat_table_ptr->field[static_cast<int>(MODEL_OBJECT_CATALOG_FIELD_INDEX::CHUNK_ID)];
      uint32_t chunk_id = static_cast<uint32_t>(chunk_id_field->val_int());

      Field *model_obj_field = cat_table_ptr->field[static_cast<int>(MODEL_OBJECT_CATALOG_FIELD_INDEX::MODEL_OBJECT)];
      if (model_obj_field->is_null()) continue;
      String model_obj_buf;
      String *model_obj = model_obj_field->val_str(&model_obj_buf);
      if (!model_obj) continue;

      if (have_prev && chunk_id < prev_chunk_id) in_order = false;
      have_prev = true;
      prev_chunk_id = chunk_id;

      // val_str() may alias the row buffer, which the next ha_rnd_next()
      // overwrites, but append() copies the bytes out immediately.
      chunks.push_back({chunk_id, model_content.size(), model_obj->length()});
      model_content.append(model_obj->ptr(), model_obj->length());
    }
  }
  if (old_map) tmp_restore_column_map(cat_table_ptr->read_set, old_map);

  if (!in_order) {
    std::sort(chunks.begin(), chunks.end(), [](const Chunk &a, const Chunk &b) { return a.chunk_id < b.chunk_id; });
    std::string ordered;
    ordered.reserve(model_content.size());
    for (const auto &c : chunks) ordered.append(model_content, c.offset, c.length);
    model_content.swap(ordered);
  }

  cat_table_ptr->file->ha_rnd_end();
  cat_table_ptr->file->ha_external_lock(current_thd, F_UNLCK);

  if (scan_err) return HA_ERR_GENERIC;
  if (chunks.empty()) {
    // No chunks means the handle has no model object at all; returning 0 would
    // hand the caller an empty model to load.
    if (!current_thd->is_error()) {
      std::ostringstream err;
      err << model_handle_name << " has no model object in the model catalog";
      my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    }
    return HA_ERR_GENERIC;
  }
  return 0;
}

// do ML train jobs.
int Utils::ML_train(std::string &task_mode, uint data_type, const void *training_data, uint n_data,
                    const char **features_name, uint n_feature, uint label_data_type, const void *label_data,
                    std::string &model_content) {
  THD *thd = current_thd;
  auto interrupted = [thd]() {
    if (!thd || !thd->killed) return false;
    thd->send_kill_message();
    return true;
  };
  // The agent's per-tool timer and KILL QUERY share the session flag. Poll at
  // native phase boundaries and between boosting iterations; a single LightGBM
  // kernel remains cooperative rather than being interrupted from another thread.
  if (interrupted()) return HA_ERR_QUERY_INTERRUPTED;
  // CMake selects compiled CUDA support. Recheck device visibility because the
  // binary may run on a different host; persist the effective training device.
  const char *training_device = "cpu";
#ifdef SHANNONBASE_LIGHTGBM_CUDA
  int cuda_devices = 0;
  if (cudaGetDeviceCount(&cuda_devices) == cudaSuccess && cuda_devices > 0 && cudaFree(nullptr) == cudaSuccess)
    training_device = "cuda";
#endif
  task_mode += std::string(" device_type=") + training_device;
  DatasetHandle train_dataset_handler{nullptr};
  BoosterHandle booster{nullptr};
  int finished{0};
  int64_t bufflen{1024}, out_len{0};
  std::unique_ptr<char[]> model_content_buff;
  //clang-format off
  auto ret = LGBM_DatasetCreateFromMat(training_data,      // feature data ptr
                                       data_type,          // type of sampe data
                                       n_data,             // # of sample data
                                       n_feature,          // # of features
                                       1,                  // 1 row-first, 0 column-first.
                                       task_mode.c_str(),  // params.
                                       nullptr,            // ref.
                                       &train_dataset_handler);
  // clang-format on
  if (ret) goto cleanup_dataset;
  if (interrupted()) {
    ret = HA_ERR_QUERY_INTERRUPTED;
    goto cleanup_dataset;
  }
  // to set label data
  if (label_data) {
    ret = LGBM_DatasetSetField(train_dataset_handler, "label", label_data, n_data, label_data_type);
    if (ret) goto cleanup_dataset;
  }

  ret = LGBM_DatasetSetFeatureNames(train_dataset_handler, features_name, n_feature);
  if (ret) goto cleanup_dataset;

  ret = LGBM_BoosterCreate(train_dataset_handler, task_mode.c_str(), &booster);
  if (ret) goto cleanup_dataset;

  ret = LGBM_BoosterAddValidData(booster, train_dataset_handler);
  if (ret) goto cleanup_booster;

  for (auto iter = 0; iter < 100; ++iter) {
    DBUG_EXECUTE_IF("ml_train_cancel_before_iteration", if (thd) thd->killed = THD::KILL_QUERY;);
    if (interrupted()) {
      ret = HA_ERR_QUERY_INTERRUPTED;
      goto cleanup_booster;
    }
    ret = LGBM_BoosterUpdateOneIter(booster, &finished);
    if (ret) goto cleanup_booster;
    if (finished) break;
  }

  if (interrupted()) {
    ret = HA_ERR_QUERY_INTERRUPTED;
    goto cleanup_booster;
  }

  /* to dump the model conent to a string in json fomrat. But on till now ver 4.6.0. it can
   * not recreate model from the dumped string. The lightgbm is still on unifying the model
   * format. Therefore, we will use `LGBM_BoosterSaveModelToString` to a string, then wrappe
   * it into a json format. When the unified model format is ready to remove the wrapper by
   * defining `LIGHTGBM_UNIFY_FORMAT`.
   */
  model_content_buff = std::make_unique<char[]>(bufflen + 1);
  memset(model_content_buff.get(), 0x0, bufflen + 1);
#ifdef LIGHTGBM_UNIFY_FORMAT
  ret =
      LGBM_BoosterDumpModel(booster, 0, -1, C_API_FEATURE_IMPORTANCE_GAIN, bufflen, &out_len, model_content_buff.get());
#else
  ret = LGBM_BoosterSaveModelToString(booster, 0, -1, C_API_FEATURE_IMPORTANCE_GAIN, bufflen, &out_len,
                                      model_content_buff.get());
#endif
  if (ret) goto cleanup_booster;
  if (out_len > bufflen) {
    model_content_buff.reset(new char[out_len + 1]);
    memset(model_content_buff.get(), 0x0, bufflen + 1);
    // clang-format off, If using LIGHTGBM_UNIFY_FORMAT, it means the model can be dumped with `ONNX-runtime` format.
#ifdef LIGHTGBM_UNIFY_FORMAT
    LGBM_BoosterDumpModel(booster,
                          0,                              // start iter idx
                          1,                              // end inter idx
                          C_API_FEATURE_IMPORTANCE_GAIN,  // feature_importance_type
                          out_len,                        // buff len
                          &out_len,                       // out len
                          model_content_buff.get());
#else
    LGBM_BoosterSaveModelToString(booster, 0, -1, C_API_FEATURE_IMPORTANCE_GAIN, out_len, &out_len,
                                  model_content_buff.get());
#endif
  }
  model_content.assign(model_content_buff.get(), out_len);

  {  // start to assemble the model object json file. If the model content is not JSON format, therefore, we assemble it
     // to JSON format with `SHANNON_LIGHTGBM_CONTENT`.
    Json_object *model_obj = new (std::nothrow) Json_object();
    if (model_obj == nullptr) return -1;
    model_obj->add_alias(ML_KEYWORDS::SHANNON_LIGHTGBM_CONTENT, new (std::nothrow) Json_string(model_content));
    Json_wrapper model_content_json(model_obj);
    String json_format_content;
    model_content_json.to_string(&json_format_content, false, "ML_train", [] { assert(false); });
    model_content.assign(json_format_content.c_ptr_safe(), json_format_content.length());
  }
  // clang-format on

cleanup_booster:
  LGBM_BoosterFree(booster);
cleanup_dataset:
  if (train_dataset_handler) LGBM_DatasetFree(train_dataset_handler);
  return ret;
}

double Utils::calculate_accuracy(size_t n_sample, const std::vector<double> &predictions,
                                 const std::vector<float> &label_data) {
  // calculate the accuracy.
  int TP = 0, TN = 0;
  for (size_t i = 0; i < n_sample; i++) {
    int predicted = (predictions[i] >= 0.5) ? 1 : 0;
    auto actual = (int)label_data[i];

    if (predicted == 1 && actual == 1) TP++;  // true positive
    if (predicted == 0 && actual == 0) TN++;  // true negtive
  }

  auto accuracy = (TP + TN) * 1.0 / n_sample;
  return accuracy;
}

double Utils::calculate_balanced_accuracy(size_t n_sample, const std::vector<double> &predictions,
                                          const std::vector<float> &label_data) {
  // calculate the balanced accuracy.
  int TP = 0, TN = 0, FP = 0, FN = 0;
  for (size_t i = 0; i < n_sample; i++) {
    int predicted = (predictions[i] >= 0.5) ? 1 : 0;
    auto actual = (int)label_data[i];

    if (predicted == 1 && actual == 1) TP++;  // true positive
    if (predicted == 1 && actual == 0) FP++;  // false positive
    if (predicted == 0 && actual == 0) TN++;  // true negtive
    if (predicted == 0 && actual == 1) FN++;  // false negtive
  }

  auto sensitivity = (TP + FN) > 0 ? (double)TP / (TP + FN) : 0;
  auto specificity = (TN + FP) > 0 ? (double)TN / (TN + FP) : 0;
  auto balanced_accuracy = (sensitivity + specificity) / 2.0;

  return balanced_accuracy;
}

int Utils::model_predict(int type, std::string &model_handle_name, size_t n_samples, size_t n_features,
                         std::vector<double> &testing_data, std::vector<double> &predictions) {
  auto model = Utils::get_prepared_model(model_handle_name);
  if (!model) return HA_ERR_GENERIC;

  std::vector<double> scores;
  if (Utils::ML_predict_batch(model, testing_data.data(), n_samples, n_features, type, scores) ||
      scores.size() != n_samples * static_cast<size_t>(model->num_class)) {
    if (!current_thd->is_error()) my_error(ER_ML_FAIL, MYF(0), "ML evaluation prediction failed");
    return HA_ERR_GENERIC;
  }

  // Every caller compares predictions[i] against the label of sample i, so
  // collapse the per-class scores of a multi-class model down to the predicted
  // class index. The scores are laid out row-major, [sample][class].
  if (model->num_class > 1) {
    const size_t stride = static_cast<size_t>(model->num_class);
    predictions.resize(n_samples);
    for (size_t i = 0; i < n_samples; ++i) {
      const size_t row = i * stride;
      size_t best = 0;
      for (size_t c = 1; c < stride; ++c) {
        if (scores[row + c] > scores[row + best]) best = c;
      }
      predictions[i] = static_cast<double>(best);
    }
  } else {
    predictions = std::move(scores);
  }

  return 0;
}

void Utils::build_input_row(const std::vector<std::string> &feature_names, const OPTION_VALUE_T &input_values,
                            std::vector<ml_record_type_t> &row, Json_object *echo_obj) {
  row.clear();
  row.reserve(feature_names.size());
  for (const auto &feature_name : feature_names) {
    std::string value{"0"};
    // An empty vector here (e.g. a JSON array feature with no elements) would
    // make operator[] read out of bounds, so require a value before taking one.
    auto val_it = input_values.find(feature_name);
    if (val_it != input_values.end() && !val_it->second.empty()) value = val_it->second[0];
    row.push_back({feature_name, value});
    if (echo_obj) echo_obj->add_alias(feature_name, new (std::nothrow) Json_string(value));
  }
}

int Utils::ML_predict_row(int type, std::string &model_handle_name, std::vector<ml_record_type_t> &input_data,
                          txt2numeric_map_t &txt2numeric_dict, std::vector<double> &predictions) {
  assert(type == C_API_PREDICT_NORMAL || type == C_API_PREDICT_RAW_SCORE || type == C_API_PREDICT_LEAF_INDEX ||
         type == C_API_PREDICT_CONTRIB);

  auto model = Utils::get_prepared_model(model_handle_name);
  if (!model) return HA_ERR_GENERIC;

  std::vector<double> sample_data;
  sample_data.reserve(input_data.size());
  for (auto &field : input_data)
    sample_data.push_back(Utils::ML_encode_feature(field.first, field.second, txt2numeric_dict));

  return Utils::ML_predict_batch(model, sample_data.data(), 1, sample_data.size(), type, predictions);
}

Json_object *Utils::compute_permutation_importance(std::string &model_content_json,
                                                   const std::vector<double> &train_data,
                                                   const std::vector<std::string> &feature_names, size_t n_samples,
                                                   size_t n_features, const std::vector<float> &label_data,
                                                   ML_TASK_TYPE_T task_type) {
  // Permutation importance is only meaningful for classification tasks.
  // For regression and forecasting, the binary accuracy metric is nonsensical.
  if (task_type != ML_TASK_TYPE_T::CLASSIFICATION) return nullptr;

  if (n_samples == 0 || n_features == 0) return nullptr;

  // Extract the raw LightGBM model string from the JSON wrapper
  std::string lgb_model_str;
  {
    Json_dom_ptr dom = Json_dom::parse(
        model_content_json.c_str(), model_content_json.length(), [](const char *, size_t) { assert(false); },
        [] { assert(false); });
    if (!dom || dom->json_type() != enum_json_type::J_OBJECT) return nullptr;
    Json_object *obj = down_cast<Json_object *>(dom.get());
    Json_dom *content_dom = obj->get(ML_KEYWORDS::SHANNON_LIGHTGBM_CONTENT);
    if (!content_dom || content_dom->json_type() != enum_json_type::J_STRING) return nullptr;
    lgb_model_str = down_cast<Json_string *>(content_dom)->value();
  }

  BoosterHandle booster = Utils::load_trained_model_from_string(lgb_model_str);
  if (!booster) return nullptr;

  // Determine number of classes (1 for binary/regression, >1 for multi-class)
  int num_classes = 1;
  int ret_nc = LGBM_BoosterGetNumClasses(booster, &num_classes);
  if (ret_nc == -1) num_classes = 1;  // fallback: treat as binary
  bool is_multiclass = (num_classes > 1);
  size_t preds_per_sample = is_multiclass ? static_cast<size_t>(num_classes) : 1;

  // Helper: predict and compute accuracy-based score
  auto predict_and_score = [&](const std::vector<double> &data) -> double {
    std::vector<double> preds(n_samples * preds_per_sample, 0.0);
    int64_t out_len;
    std::string params;
    int ret = LGBM_BoosterPredictForMat(booster, data.data(), C_API_DTYPE_FLOAT64, n_samples, n_features, 1,
                                        C_API_PREDICT_NORMAL, 0, -1, params.c_str(), &out_len, preds.data());
    if (ret) return -1.0;

    // Compute accuracy score
    int correct = 0;
    for (size_t i = 0; i < n_samples; i++) {
      int pred_class = 0;
      if (is_multiclass) {
        // Argmax over num_classes raw scores per sample
        double max_val = preds[i * num_classes];
        for (int c = 1; c < num_classes; c++) {
          if (preds[i * num_classes + c] > max_val) {
            max_val = preds[i * num_classes + c];
            pred_class = c;
          }
        }
      } else {
        // Binary classification threshold
        pred_class = (preds[i] >= 0.5) ? 1 : 0;
      }
      if (pred_class == static_cast<int>(label_data[i])) correct++;
    }
    return static_cast<double>(correct) / static_cast<double>(n_samples);
  };

  // Get baseline score
  double baseline = predict_and_score(train_data);
  if (baseline < 0) {
    LGBM_BoosterFree(booster);
    return nullptr;
  }

  Json_object *result = new (std::nothrow) Json_object();
  if (!result) {
    LGBM_BoosterFree(booster);
    return nullptr;
  }

  // For each feature, shuffle and compute importance
  std::vector<double> shuffled_data = train_data;
  for (size_t f = 0; f < n_features; f++) {
    // Shuffle feature column f: extract values, shuffle, put back
    std::vector<double> col_vals(n_samples);
    for (size_t s = 0; s < n_samples; s++) col_vals[s] = train_data[s * n_features + f];

    // Fisher-Yates shuffle
    for (size_t s = n_samples - 1; s > 0; s--) {
      size_t j = rand() % (s + 1);
      std::swap(col_vals[s], col_vals[j]);
    }

    // Put shuffled values back
    for (size_t s = 0; s < n_samples; s++) shuffled_data[s * n_features + f] = col_vals[s];

    double perm_score = predict_and_score(shuffled_data);

    // Restore original values
    for (size_t s = 0; s < n_samples; s++) shuffled_data[s * n_features + f] = train_data[s * n_features + f];

    double importance = std::max(0.0, baseline - perm_score);
    result->add_alias(feature_names[f].c_str(), new (std::nothrow) Json_double(importance));
  }

  // Wrap in permutation_importance key for HeatWave compatibility
  Json_object *wrapper = new (std::nothrow) Json_object();
  if (wrapper)
    wrapper->add_alias("permutation_importance", result);
  else
    wrapper = result;  // Fallback: use the inner object directly

  LGBM_BoosterFree(booster);
  return wrapper;
}

}  // namespace ML
}  // namespace ShannonBase
