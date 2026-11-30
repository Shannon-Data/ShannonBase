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
#include "ml_regression.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numeric>
#include <random>
#include <set>
#include <string>

#include "include/my_inttypes.h"
#include "include/mysqld_error.h"
#include "include/thr_lock.h"  //TL_READ
#include "sql/current_thd.h"
#include "sql/derror.h"  //ER_TH
#include "sql/field.h"   //Field
#include "sql/handler.h"
#include "sql/mysqld.h"
#include "sql/sql_base.h"
#include "sql/sql_class.h"  //THD
#include "sql/table.h"

#include "ml_explanation.h"
#include "ml_info.h"
#include "ml_predict_adapter.h"
#include "ml_utils.h"
#include "storage/innobase/include/ut0dbg.h"
#include "storage/rapid_engine/include/rapid_config.h"

namespace ShannonBase {
namespace ML {
// clang-format off
std::map<std::string, ML_regression::SCORE_METRIC_T> ML_regression::score_metrics = {
  {"NEG_MEAN_ABSOLUTE_ERROR",    ML_regression::SCORE_METRIC_T::NEG_MEAN_ABSOLUTE_ERROR},
  {"NEG_MEAN_SQUARED_ERROR",     ML_regression::SCORE_METRIC_T::NEG_MEAN_SQUARED_ERROR},
  {"NEG_MEAN_SQUARED_LOG_ERROR", ML_regression::SCORE_METRIC_T::NEG_MEAN_SQUARED_LOG_ERROR},
  {"NEG_MEDIAN_ABSOLUTE_ERROR",  ML_regression::SCORE_METRIC_T::NEG_MEDIAN_ABSOLUTE_ERROR},
  {"R2",                         ML_regression::SCORE_METRIC_T::R2}
};
// clang-format on

namespace {
double calc_neg_mae(const std::vector<double> &pred, const std::vector<float> &actual) {
  assert(pred.size() == actual.size());
  double sum = 0.0;
  for (size_t i = 0; i < pred.size(); ++i) sum += std::abs(pred[i] - actual[i]);
  return -(sum / static_cast<double>(pred.size()));
}

double calc_neg_mse(const std::vector<double> &pred, const std::vector<float> &actual) {
  assert(pred.size() == actual.size());
  double sum = 0.0;
  for (size_t i = 0; i < pred.size(); ++i) {
    double diff = pred[i] - actual[i];
    sum += diff * diff;
  }
  return -(sum / static_cast<double>(pred.size()));
}

double calc_neg_msle(const std::vector<double> &pred, const std::vector<float> &actual) {
  assert(pred.size() == actual.size());
  double sum = 0.0;
  for (size_t i = 0; i < pred.size(); ++i) {
    // Guard against negative predictions (MSLE is only defined for non-negative values)
    double p = std::max(0.0, pred[i]);
    double a = std::max(0.0, static_cast<double>(actual[i]));
    double diff = std::log1p(p) - std::log1p(a);
    sum += diff * diff;
  }
  return -(sum / static_cast<double>(pred.size()));
}

double calc_neg_median_ae(const std::vector<double> &pred, const std::vector<float> &actual) {
  assert(pred.size() == actual.size());
  std::vector<double> abs_errors(pred.size());
  for (size_t i = 0; i < pred.size(); ++i) abs_errors[i] = std::abs(pred[i] - actual[i]);
  std::sort(abs_errors.begin(), abs_errors.end());
  size_t n = abs_errors.size();
  double median = (n % 2 == 0) ? 0.5 * (abs_errors[n / 2 - 1] + abs_errors[n / 2]) : abs_errors[n / 2];
  return -median;
}

double calc_r2(const std::vector<double> &pred, const std::vector<float> &actual) {
  assert(pred.size() == actual.size());
  size_t n = pred.size();
  double mean_actual = 0.0;
  for (auto v : actual) mean_actual += v;
  mean_actual /= static_cast<double>(n);

  double ss_tot = 0.0, ss_res = 0.0;
  for (size_t i = 0; i < n; ++i) {
    double diff_tot = actual[i] - mean_actual;
    double diff_res = actual[i] - pred[i];
    ss_tot += diff_tot * diff_tot;
    ss_res += diff_res * diff_res;
  }
  if (ss_tot == 0.0) return 1.0;  // Perfect constant prediction
  return 1.0 - (ss_res / ss_tot);
}

void split_sch_table(const std::string &sch_tb_name, std::string &schema_name, std::string &table_name) {
  auto dot = sch_tb_name.find('.');
  if (dot == std::string::npos) {
    schema_name = "";
    table_name = sch_tb_name;
    return;
  }
  schema_name = sch_tb_name.substr(0, dot);
  table_name = sch_tb_name.substr(dot + 1);
}
}  // anonymous namespace

struct JsonObjectDeleter {
  void operator()(Json_object *obj) const {
    if (obj) delete obj;
  }
};
using ScopedJsonObject = ScopedResource<Json_object, JsonObjectDeleter>;

int ML_regression::train(THD *thd, Json_wrapper &model_object, Json_wrapper &model_metadata) {
  assert(thd);
  const std::string user_name = current_model_owner();

  std::vector<std::string> include_cols, exclude_cols, model_list, exclude_model_list;
  std::string optimization_metric, notes;
  Utils::parse_common_options(m_options, include_cols, exclude_cols, model_list, exclude_model_list,
                              optimization_metric, notes);
  Utils::apply_exclude_model_list(model_list, exclude_model_list);

  auto share = ShannonBase::shannon_loaded_tables->get(m_sch_name.c_str(), m_table_name.c_str());
  if (!share) {
    std::ostringstream err;
    err << m_sch_name << "." << m_table_name << " NOT loaded into rapid engine";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }

  TableGuard source_table(Utils::open_table_by_name(m_sch_name, m_table_name, TL_READ));
  auto *source_table_ptr = source_table.get();
  if (!source_table_ptr) {
    std::ostringstream err;
    err << m_sch_name << "." << m_table_name << " open failed for ML";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }

  // Validate table size limits
  if (Utils::validate_table_size(source_table_ptr)) return HA_ERR_GENERIC;

  // Validate target not text
  if (Utils::validate_target_not_text(source_table_ptr, m_target_name)) return HA_ERR_GENERIC;

  std::vector<double> train_data;
  std::vector<float> label_data;
  std::vector<std::string> features_name, target_names;
  Utils::splitString(m_target_name, ',', target_names);
  if (target_names.size() != 1 || target_names[0].empty()) {
    my_error(ER_ML_FAIL, MYF(0), "ML training requires one target column");
    return HA_ERR_GENERIC;
  }
  int n_class{0};
  txt2numeric_map_t txt2num_dict;
  auto n_sample = Utils::read_data(source_table_ptr, train_data, features_name, target_names[0], label_data, n_class,
                                   txt2num_dict, &include_cols, &exclude_cols);
  if (!n_sample || current_thd->is_error()) {
    if (!current_thd->is_error()) my_error(ER_ML_FAIL, MYF(0), "ML training input is empty");
    return HA_ERR_GENERIC;
  }

  auto n_feature = features_name.size();
  std::ostringstream oss;
  std::string metric_str = "rmse";
  if (!optimization_metric.empty() && Utils::resolve_optimization_metric(optimization_metric, metric_str))
    return HA_ERR_GENERIC;
  oss << "task=train boosting_type=gbdt objective=regression metric=" << metric_str
      << " metric_freq=1 is_training_metric=true num_trees=100 learning_rate=0.1"
      << " num_leaves=63 tree_learner=serial feature_fraction=0.8 max_bin=255"
      << " bagging_freq=5 bagging_fraction=0.8 min_data_in_leaf=50"
      << " min_sum_hessian_in_leaf=5.0 is_enable_sparse=true use_two_round_loading=false";

  std::string model_content, mode_params(oss.str().c_str());

  std::vector<const char *> feature_names_cstr;
  for (const auto &name : features_name) feature_names_cstr.push_back(name.c_str());

  // clang-format off
  auto start = std::chrono::steady_clock::now();
  if (Utils::ML_train(mode_params,
                      C_API_DTYPE_FLOAT64, train_data.data(), n_sample,
                      feature_names_cstr.data(), n_feature,
                      C_API_DTYPE_FLOAT32, label_data.data(),
                      model_content))
    return HA_ERR_GENERIC;
  auto end = std::chrono::steady_clock::now();
  auto train_duration =
    std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count() / 1000.0f;
  // clang-format on

  oss.clear();
  oss.str("");
  oss << m_sch_name << "." << m_table_name;
  std::string sch_tb_name(oss.str()), opt_metrics;

  auto content_dom = Json_dom::parse(
      model_content.c_str(), model_content.length(), [](const char *, size_t) { assert(false); },
      [] { assert(false); });
  if (!content_dom.get()) return HA_ERR_GENERIC;
  model_object = Json_wrapper(std::move(content_dom));

  // Permutation importance not computed for regression (accuracy-based scoring is invalid);
  // return nullptr so metadata stores no explanation.
  Json_object *model_explanation = Utils::compute_permutation_importance(model_content, train_data, features_name,
                                                                         n_sample, n_feature, label_data, type());

  auto meta_json = Utils::build_up_model_metadata(
      TASK_NAMES_MAP[type()], m_target_name, sch_tb_name, features_name, model_explanation, notes,
      MODEL_FORMATS_MAP[MODEL_FORMAT_T::VER_2], MODEL_STATUS_MAP[MODEL_STATUS_T::READY],
      MODEL_QUALITIES_MAP[MODEL_QUALITY_T::HIGH], train_duration, TASK_NAMES_MAP[type()], 0, n_sample, n_feature + 1,
      n_sample, n_feature, opt_metrics, features_name, 0, &m_options, mode_params, nullptr, nullptr, nullptr, 1,
      txt2num_dict);

  model_metadata = Json_wrapper(meta_json);
  return 0;
}

int ML_regression::load(THD *, std::string &model_content) {
  assert(model_content.length() && m_handler_name.length());
  // Moved: a model can be gigabytes, and the caller does not need the bytes.
  return Utils::register_prepared_model(m_handler_name, std::move(model_content)) ? 0 : HA_ERR_GENERIC;
}

int ML_regression::load_from_file(THD *, std::string &model_file_full_path, std::string &model_handle_name) {
  if (!model_file_full_path.length() || !model_handle_name.length()) return HA_ERR_GENERIC;
  return Utils::register_prepared_model(model_handle_name, Utils::read_file(model_file_full_path)) ? 0 : HA_ERR_GENERIC;
}

int ML_regression::unload(THD *, std::string &model_handle_name) {
  return Utils::unregister_prepared_model(model_handle_name);
}

int ML_regression::import(THD *, Json_wrapper &, Json_wrapper &, std::string &) {
  assert(false);
  return 0;
}

double ML_regression::score(THD *, std::string &sch_tb_name, std::string &target_name, std::string &model_handle,
                            std::string &metric_str, Json_wrapper &option) {
  assert(!sch_tb_name.empty() && !target_name.empty() && !model_handle.empty() && !metric_str.empty());

  std::transform(metric_str.begin(), metric_str.end(), metric_str.begin(), ::toupper);
  std::vector<std::string> metrics;
  Utils::splitString(metric_str, ',', metrics);
  for (auto &metric : metrics) {
    if (score_metrics.find(metric) == score_metrics.end()) {
      std::ostringstream err;
      err << metric << " is invalid for regression scoring";
      my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
      return 0.0;
    }
  }

  OPTION_VALUE_T option_keys;
  std::string strkey;
  if (!option.empty() && Utils::parse_json(option, option_keys, strkey, 0)) return 0.0;

  // FIX: use correct split helper instead of manual pointer arithmetic
  std::string schema_name, table_name;
  split_sch_table(sch_tb_name, schema_name, table_name);

  auto source_table_ptr = Utils::open_table_by_name(schema_name, table_name, TL_READ);
  if (!source_table_ptr) {
    std::ostringstream err;
    err << sch_tb_name << " open failed for ML";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return 0.0;
  }

  TableGuard tg(source_table_ptr);
  std::vector<double> test_data;
  std::vector<float> label_data;
  std::vector<std::string> features_name;
  int n_class{0};
  auto n_sample =
      Utils::read_evaluation_data(tg.get(), test_data, features_name, target_name, label_data, n_class, model_handle);
  if (!n_sample) {
    if (!current_thd->is_error()) my_error(ER_ML_FAIL, MYF(0), "ML evaluation input is empty");
    return 0.0;
  }

  std::vector<double> predictions;
  if (Utils::model_predict(C_API_PREDICT_NORMAL, model_handle, n_sample, features_name.size(), test_data, predictions))
    return 0.0;

  double score_val = 0.0;
  switch ((int)ML_regression::score_metrics[metrics[0]]) {
    case (int)ML_regression::SCORE_METRIC_T::NEG_MEAN_ABSOLUTE_ERROR:
      score_val = calc_neg_mae(predictions, label_data);
      break;
    case (int)ML_regression::SCORE_METRIC_T::NEG_MEAN_SQUARED_ERROR:
      score_val = calc_neg_mse(predictions, label_data);
      break;
    case (int)ML_regression::SCORE_METRIC_T::NEG_MEAN_SQUARED_LOG_ERROR:
      score_val = calc_neg_msle(predictions, label_data);
      break;
    case (int)ML_regression::SCORE_METRIC_T::NEG_MEDIAN_ABSOLUTE_ERROR:
      score_val = calc_neg_median_ae(predictions, label_data);
      break;
    case (int)ML_regression::SCORE_METRIC_T::R2:
      score_val = calc_r2(predictions, label_data);
      break;
    default:
      break;
  }
  return score_val;
}

void ML_regression::calculate_permutation_importance(BoosterHandle booster, size_t n_sample, size_t n_features,
                                                     const std::vector<double> &train_data,
                                                     const std::vector<float> &label_data,
                                                     std::vector<double> &importance) {
  assert(importance.size() == n_features);

  // Baseline predictions
  std::vector<double> baseline_pred(n_sample);
  int64_t out_len = 0;
  if (LGBM_BoosterPredictForMat(booster, train_data.data(), C_API_DTYPE_FLOAT64, n_sample, n_features, 1 /*row_major*/,
                                C_API_PREDICT_NORMAL, 0, -1, "", &out_len, baseline_pred.data())) {
    LGBM_BoosterFeatureImportance(booster, C_API_FEATURE_IMPORTANCE_SPLIT, 0, importance.data());
    return;
  }

  // Compute baseline MSE
  auto compute_mse = [&](const std::vector<double> &pred) -> double {
    double sum = 0.0;
    for (size_t i = 0; i < static_cast<size_t>(n_sample); ++i) {
      double diff = pred[i] - static_cast<double>(label_data[i]);
      sum += diff * diff;
    }
    return sum / static_cast<double>(n_sample);
  };

  double baseline_mse = compute_mse(baseline_pred);

  std::vector<double> permuted_data = train_data;
  std::vector<double> permuted_pred(n_sample);
  std::mt19937 gen(std::random_device{}());

  for (size_t f = 0; f < n_features; ++f) {
    // Shuffle column f
    std::vector<double> col(n_sample);
    for (size_t i = 0; i < n_sample; ++i) col[i] = train_data[i * n_features + f];
    std::shuffle(col.begin(), col.end(), gen);
    for (size_t i = 0; i < n_sample; ++i) permuted_data[i * n_features + f] = col[i];

    if (LGBM_BoosterPredictForMat(booster, permuted_data.data(), C_API_DTYPE_FLOAT64, n_sample, n_features, 1,
                                  C_API_PREDICT_NORMAL, 0, -1, "", &out_len, permuted_pred.data())) {
      for (size_t i = 0; i < n_sample; ++i) permuted_data[i * n_features + f] = train_data[i * n_features + f];
      continue;
    }

    double permuted_mse = compute_mse(permuted_pred);
    importance[f] = std::max(0.0, permuted_mse - baseline_mse);
    for (size_t i = 0; i < n_sample; ++i) permuted_data[i * n_features + f] = train_data[i * n_features + f];
  }
}

void ML_regression::calculate_partial_dependence(BoosterHandle booster, size_t n_sample, size_t n_features,
                                                 const std::vector<double> &train_data,
                                                 const std::vector<std::string> &feature_names,
                                                 const std::vector<std::string> &columns_to_explain,
                                                 std::vector<double> &importance) {
  assert(importance.size() == n_features);

  for (const auto &col_name : columns_to_explain) {
    auto it = std::find(feature_names.begin(), feature_names.end(), col_name);
    if (it == feature_names.end()) continue;

    size_t feature_idx = static_cast<size_t>(std::distance(feature_names.begin(), it));

    // Collect up to 1000 unique values for the grid
    std::set<double> val_set;
    size_t sample_limit = std::min(n_sample, static_cast<size_t>(1000));
    for (size_t i = 0; i < sample_limit; ++i) val_set.insert(train_data[i * n_features + feature_idx]);

    std::vector<double> unique_values(val_set.begin(), val_set.end());
    // Cap grid at 20 equidistant quantiles
    if (unique_values.size() > 20) {
      std::vector<double> sampled;
      sampled.reserve(20);
      for (size_t i = 0; i < 20; ++i) {
        size_t idx = i * (unique_values.size() - 1) / 19;
        sampled.push_back(unique_values[idx]);
      }
      unique_values = std::move(sampled);
    }

    std::vector<double> pdp_values;
    pdp_values.reserve(unique_values.size());
    std::vector<double> modified_data = train_data;
    std::vector<double> pred(n_sample);
    int64_t out_len = 0;

    for (double val : unique_values) {
      for (size_t i = 0; i < n_sample; ++i) modified_data[i * n_features + feature_idx] = val;

      if (!LGBM_BoosterPredictForMat(booster, modified_data.data(), C_API_DTYPE_FLOAT64, n_sample, n_features, 1,
                                     C_API_PREDICT_NORMAL, 0, -1, "", &out_len, pred.data())) {
        double avg_pred = std::accumulate(pred.begin(), pred.end(), 0.0) / static_cast<double>(n_sample);
        pdp_values.push_back(avg_pred);
      }
    }

    if (!pdp_values.empty()) {
      auto [min_it, max_it] = std::minmax_element(pdp_values.begin(), pdp_values.end());
      importance[feature_idx] = *max_it - *min_it;
    }
  }
}

void ML_regression::calculate_prediction_shap(BoosterHandle booster, size_t n_sample, size_t n_features,
                                              const std::vector<double> &train_data,
                                              const std::vector<std::string> &feature_names,
                                              const std::vector<float> &label_data, Json_object *result_obj) {
  // Only compute SHAP for up to 10 sample rows to keep JSON size reasonable
  size_t max_samples = std::min(n_sample, static_cast<size_t>(10));
  // Regression: single output, so shap_per_sample = n_features + 1 (bias term)
  size_t shap_per_sample = n_features + 1;

  for (size_t i = 0; i < max_samples; ++i) {
    std::vector<double> sample_data(train_data.begin() + i * n_features, train_data.begin() + (i + 1) * n_features);
    std::vector<double> shap_values(shap_per_sample);
    int64_t out_len = 0;

    if (LGBM_BoosterPredictForMat(booster, sample_data.data(), C_API_DTYPE_FLOAT64, 1, n_features, 1 /*row_major*/,
                                  C_API_PREDICT_CONTRIB, 0, -1, "", &out_len, shap_values.data())) {
      continue;  // Skip samples where SHAP prediction fails
    }

    Json_object *sample_obj = new (std::nothrow) Json_object();
    if (!sample_obj) break;

    sample_obj->add_alias("actual", new (std::nothrow) Json_double(static_cast<double>(label_data[i])));

    Json_object *shap_obj = new (std::nothrow) Json_object();
    if (shap_obj) {
      for (size_t f = 0; f < n_features; ++f) {
        shap_obj->add_alias(feature_names[f], new (std::nothrow) Json_double(shap_values[f]));
      }
      // Include bias term
      shap_obj->add_alias("bias", new (std::nothrow) Json_double(shap_values[n_features]));
      sample_obj->add_alias("shap_values", shap_obj);
    }

    result_obj->add_alias("sample_" + std::to_string(i), sample_obj);
  }
}

int ML_regression::update_model_explanation_in_catalog(THD *thd, const std::string &model_handle,
                                                       const std::string &explanation_json) {
  if (!thd) thd = current_thd;

  const std::string user_name = current_model_owner();
  std::string sys_schema_name = "ML_SCHEMA_" + user_name;

  TABLE *cat_table_ptr = Utils::open_table_by_name(sys_schema_name, "MODEL_CATALOG", TL_WRITE);
  if (!cat_table_ptr) return HA_ERR_GENERIC;

  TableGuard table_guard(cat_table_ptr);
  return Utils::update_model_in_catalog(
      cat_table_ptr, model_handle, static_cast<size_t>(MODEL_CATALOG_FIELD_INDEX::MODEL_EXPLANATION), explanation_json);
}

int ML_regression::explain(THD *thd, std::string &sch_tb_name, std::string &target_column_name,
                           std::string &model_handle_name, Json_wrapper &exp_options) {
  assert(!sch_tb_name.empty() && !target_column_name.empty());
  assert(!model_handle_name.empty());

  OPTION_VALUE_T opt_values;
  std::string strkey;
  MODEL_PREDICTION_EXP_T model_explainer_type = MODEL_PREDICTION_EXP_T::MODEL_PERMUTATION_IMPORTANCE;
  bool run_pred_explainer = false;
  MODEL_PREDICTION_EXP_T pred_explainer_type = MODEL_PREDICTION_EXP_T::PREDICT_PERMUTATION_IMPORTANCE;
  std::vector<std::string> columns_to_explain;

  if (!exp_options.empty()) {
    if (Utils::parse_json(exp_options, opt_values, strkey, 0)) {
      my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN(regression): failed to parse options");
      return HA_ERR_GENERIC;
    }

    auto it = opt_values.find("model_explainer");
    if (it != opt_values.end() && !it->second.empty()) {
      std::string exp_type_str = it->second[0];
      std::transform(exp_type_str.begin(), exp_type_str.end(), exp_type_str.begin(), ::toupper);
      auto map_it = MODEL_EXPLAINERS_MAP.find("MODEL_" + exp_type_str);
      if (map_it != MODEL_EXPLAINERS_MAP.end()) model_explainer_type = map_it->second;
    }

    it = opt_values.find("prediction_explainer");
    if (it != opt_values.end() && !it->second.empty()) {
      run_pred_explainer = true;
      std::string exp_type_str = it->second[0];
      std::transform(exp_type_str.begin(), exp_type_str.end(), exp_type_str.begin(), ::toupper);
      auto map_it = MODEL_EXPLAINERS_MAP.find("PREDICT_" + exp_type_str);
      if (map_it != MODEL_EXPLAINERS_MAP.end()) pred_explainer_type = map_it->second;
    }

    it = opt_values.find("columns_to_explain");
    if (it != opt_values.end()) columns_to_explain = it->second;
  }

  // Shared handle: no second copy of a large model, and no deserialization per
  // explain call. The registry keeps it alive even if another session unloads.
  auto model = Utils::get_prepared_model(model_handle_name);
  if (!model) return HA_ERR_GENERIC;

  Json_wrapper model_meta;
  if (Utils::read_model_content(model_handle_name, model_meta)) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN(regression): failed to read model metadata");
    return HA_ERR_GENERIC;
  }

  txt2numeric_map_t txt2numeric;
  if (Utils::get_txt2num_dict(model_meta, txt2numeric)) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN(regression): failed to read txt2num dict");
    return HA_ERR_GENERIC;
  }

  std::string schema_name, table_name;
  auto dot_pos = sch_tb_name.find('.');
  if (dot_pos == std::string::npos) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN(regression): invalid schema.table format");
    return HA_ERR_GENERIC;
  }
  schema_name = sch_tb_name.substr(0, dot_pos);
  table_name = sch_tb_name.substr(dot_pos + 1);

  TABLE *source_table_ptr = Utils::open_table_by_name(schema_name, table_name, TL_READ);
  if (!source_table_ptr) {
    std::ostringstream err;
    err << sch_tb_name << " open failed for ML_EXPLAIN(regression)";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }
  TableGuard table_guard(source_table_ptr);

  std::vector<double> train_data;
  std::vector<float> label_data;
  std::vector<std::string> features_name;
  int n_class{0};
  auto n_sample = Utils::read_data(source_table_ptr, train_data, features_name, target_column_name, label_data, n_class,
                                   txt2numeric, nullptr, nullptr, false, &model_meta);
  if (!n_sample) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN(regression): failed to read data from table");
    return HA_ERR_GENERIC;
  }

  size_t n_features = features_name.size();

  BoosterHandle booster = static_cast<BoosterHandle>(model->handle());
  if (!booster) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN(regression): failed to load booster");
    return HA_ERR_GENERIC;
  }

  std::vector<double> feature_importance(n_features, 0.0);
  std::string explanation_type_str;
  switch (model_explainer_type) {
    case MODEL_PREDICTION_EXP_T::MODEL_PERMUTATION_IMPORTANCE:
      explanation_type_str = "permutation_importance";
      calculate_permutation_importance(booster, n_sample, n_features, train_data, label_data, feature_importance);
      break;
    case MODEL_PREDICTION_EXP_T::MODEL_SHAP:
    case MODEL_PREDICTION_EXP_T::MODEL_FAST_SHAP: {
      explanation_type_str = (model_explainer_type == MODEL_PREDICTION_EXP_T::MODEL_SHAP) ? "shap" : "fast_shap";
      // Regression is always single-output: shap layout = (n_features + 1) per row
      size_t shap_out_size = n_features + 1;
      std::vector<double> shap_out(shap_out_size * n_sample);
      int64_t out_len = 0;

      if (LGBM_BoosterPredictForMat(booster, train_data.data(), C_API_DTYPE_FLOAT64, n_sample, n_features,
                                    1 /*row_major*/, C_API_PREDICT_CONTRIB, 0, -1, "", &out_len, shap_out.data())) {
        my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN(regression): SHAP prediction failed");
        return HA_ERR_GENERIC;
      }

      // Average |SHAP| across all samples per feature
      for (size_t f = 0; f < n_features; ++f) {
        double sum = 0.0;
        for (size_t s = 0; s < static_cast<size_t>(n_sample); ++s) sum += std::abs(shap_out[s * shap_out_size + f]);
        feature_importance[f] = sum / static_cast<double>(n_sample);
      }
    } break;
    case MODEL_PREDICTION_EXP_T::MODEL_PARTIAL_DEPENDENCE:
      explanation_type_str = "partial_dependence";
      if (columns_to_explain.empty()) {
        my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN(regression): partial_dependence requires columns_to_explain");
        return HA_ERR_GENERIC;
      }
      calculate_partial_dependence(booster, n_sample, n_features, train_data, features_name, columns_to_explain,
                                   feature_importance);
      break;
    default:
      explanation_type_str = "permutation_importance";
      if (LGBM_BoosterFeatureImportance(booster, C_API_FEATURE_IMPORTANCE_SPLIT, 0, feature_importance.data())) {
        my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN(regression): failed to calculate feature importance");
        return HA_ERR_GENERIC;
      }
      break;
  }

  ScopedJsonObject explanation_obj = ScopedJsonObject(new (std::nothrow) Json_object());
  if (!explanation_obj) return HA_ERR_GENERIC;

  // Normalize importance values to [0, 1] sum = 1
  Json_object *importance_obj = new (std::nothrow) Json_object();
  if (!importance_obj) return HA_ERR_GENERIC;

  double sum_importance = 0.0;
  for (size_t i = 0; i < n_features; ++i) sum_importance += std::abs(feature_importance[i]);
  for (size_t i = 0; i < n_features; ++i) {
    double norm_val = (sum_importance > 0.0) ? feature_importance[i] / sum_importance : 0.0;
    importance_obj->add_alias(features_name[i], new (std::nothrow) Json_double(norm_val));
  }
  explanation_obj->add_alias(explanation_type_str, importance_obj);

  if (run_pred_explainer) {
    switch (pred_explainer_type) {
      case MODEL_PREDICTION_EXP_T::PREDICT_SHAP: {
        ScopedJsonObject pred_explanation_obj = ScopedJsonObject(new (std::nothrow) Json_object());
        if (!pred_explanation_obj) return HA_ERR_GENERIC;
        calculate_prediction_shap(booster, n_sample, n_features, train_data, features_name, label_data,
                                  pred_explanation_obj.get());
        explanation_obj->add_alias("prediction_shap", pred_explanation_obj.release());
      } break;
      case MODEL_PREDICTION_EXP_T::PREDICT_PERMUTATION_IMPORTANCE: {
        std::vector<double> pred_importance(n_features, 0.0);
        calculate_permutation_importance(booster, n_sample, n_features, train_data, label_data, pred_importance);

        ScopedJsonObject pred_perm_obj = ScopedJsonObject(new (std::nothrow) Json_object());
        if (!pred_perm_obj) return HA_ERR_GENERIC;

        double sum = 0.0;
        for (auto v : pred_importance) sum += std::abs(v);
        for (size_t i = 0; i < n_features; ++i) {
          double norm_val = (sum > 0.0) ? pred_importance[i] / sum : 0.0;
          pred_perm_obj->add_alias(features_name[i], new (std::nothrow) Json_double(norm_val));
        }
        explanation_obj->add_alias("prediction_permutation_importance", pred_perm_obj.release());
      } break;
      default:
        my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN(regression): unsupported prediction_explainer type");
        return HA_ERR_GENERIC;
    }
  }

  Json_wrapper explanation_wrapper(explanation_obj.release());
  String explanation_str;
  if (explanation_wrapper.to_string(&explanation_str, true, "ML_EXPLAIN", [] { assert(false); })) return HA_ERR_GENERIC;
  if (update_model_explanation_in_catalog(thd, model_handle_name, explanation_str.c_ptr_safe())) return HA_ERR_GENERIC;
  return 0;
}

int ML_regression::explain_row(THD * /*thd*/, Json_wrapper &exp_row, std::string &model_handle_name,
                               Json_wrapper &exp_options, Json_wrapper &result) {
  MODEL_PREDICTION_EXP_T pred_explainer = MODEL_PREDICTION_EXP_T::PREDICT_PERMUTATION_IMPORTANCE;
  if (!exp_options.empty()) {
    OPTION_VALUE_T opt_values;
    std::string strkey;
    if (!Utils::parse_json(exp_options, opt_values, strkey, 0)) {
      auto it = opt_values.find("prediction_explainer");
      if (it != opt_values.end() && !it->second.empty()) {
        std::string exp_str = it->second[0];
        std::transform(exp_str.begin(), exp_str.end(), exp_str.begin(), ::toupper);
        auto map_it = MODEL_EXPLAINERS_MAP.find("PREDICT_" + exp_str);
        if (map_it != MODEL_EXPLAINERS_MAP.end()) pred_explainer = map_it->second;
      }
    }
  }

  Json_wrapper model_meta;
  if (Utils::read_model_content(model_handle_name, model_meta)) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN_ROW(regression): failed to read model metadata");
    return HA_ERR_GENERIC;
  }

  OPTION_VALUE_T meta_info;
  std::string strkey;
  if (!model_meta.empty() && Utils::parse_json(model_meta, meta_info, strkey, 0)) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN_ROW(regression): failed to parse model metadata");
    return HA_ERR_GENERIC;
  }

  const auto &feature_names = meta_info[ML_KEYWORDS::column_names];
  std::string target_name = "value";
  {
    auto it = meta_info.find(ML_KEYWORDS::target_column_name);
    if (it != meta_info.end() && !it->second.empty()) target_name = it->second[0];
  }

  txt2numeric_map_t txt2numeric;
  if (Utils::get_txt2num_dict(model_meta, txt2numeric)) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN_ROW(regression): failed to read txt2num dict");
    return HA_ERR_GENERIC;
  }

  if (exp_row.empty()) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN_ROW(regression): empty input row");
    return HA_ERR_GENERIC;
  }
  OPTION_VALUE_T input_values;
  if (Utils::parse_json(exp_row, input_values, strkey, 0)) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN_ROW(regression): failed to parse input row");
    return HA_ERR_GENERIC;
  }

  if (!validate_explanation_features(feature_names, input_values)) return HA_ERR_GENERIC;

  // Shared handle: no copy of a large model and no deserialization per row.
  auto model = Utils::get_prepared_model(model_handle_name);
  if (!model) return HA_ERR_GENERIC;
  BoosterHandle booster = static_cast<BoosterHandle>(model->handle());
  if (!booster) {
    my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN_ROW(regression): failed to load booster");
    return HA_ERR_GENERIC;
  }

  size_t n_features = feature_names.size();
  std::vector<double> feature_vec;
  feature_vec.resize(n_features, 0.0);
  for (size_t i = 0; i < n_features; ++i) {
    const std::string &fname = feature_names[i];
    std::string val = "0";
    auto vit = input_values.find(fname);
    if (vit != input_values.end() && !vit->second.empty()) val = vit->second[0];
    try {
      feature_vec[i] = std::stod(val);
    } catch (...) {
      auto dict_it = txt2numeric.find(fname);
      if (dict_it != txt2numeric.end()) {
        auto val_it = dict_it->second.find(val);
        feature_vec[i] = (val_it != dict_it->second.end()) ? std::distance(dict_it->second.begin(), val_it) : 0.0;
      }
    }
  }

  double baseline_pred = 0.0;
  {
    int64_t out_len = 0;
    if (LGBM_BoosterPredictForMat(booster, feature_vec.data(), C_API_DTYPE_FLOAT64, 1, n_features, 1 /*row_major*/,
                                  C_API_PREDICT_NORMAL, 0, -1, "", &out_len, &baseline_pred)) {
      my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN_ROW(regression): baseline prediction failed");
      return HA_ERR_GENERIC;
    }
  }

  std::vector<double> attributions(n_features, 0.0);
  switch (pred_explainer) {
    case MODEL_PREDICTION_EXP_T::PREDICT_SHAP: {
      std::vector<double> shap_out(n_features + 1);
      int64_t out_len = 0;
      if (LGBM_BoosterPredictForMat(booster, feature_vec.data(), C_API_DTYPE_FLOAT64, 1, n_features, 1,
                                    C_API_PREDICT_CONTRIB, 0, -1, "", &out_len, shap_out.data())) {
        my_error(ER_ML_FAIL, MYF(0), "ML_EXPLAIN_ROW(regression): SHAP prediction failed");
        return HA_ERR_GENERIC;
      }
      // Copy per-feature SHAP values; index n_features is the bias term (skip).
      for (size_t f = 0; f < n_features; ++f) attributions[f] = shap_out[f];

    } break;
    case MODEL_PREDICTION_EXP_T::PREDICT_PERMUTATION_IMPORTANCE:
    default: {
      std::vector<double> perturbed_vec = feature_vec;
      int64_t out_len = 0;
      for (size_t f = 0; f < n_features; ++f) {
        double saved = perturbed_vec[f];
        perturbed_vec[f] = 0.0;
        double perturbed_pred = 0.0;
        if (!LGBM_BoosterPredictForMat(booster, perturbed_vec.data(), C_API_DTYPE_FLOAT64, 1, n_features, 1,
                                       C_API_PREDICT_NORMAL, 0, -1, "", &out_len, &perturbed_pred)) {
          attributions[f] = baseline_pred - perturbed_pred;
        }
        perturbed_vec[f] = saved;
      }
    } break;
  }

  const auto selected_features = explanation_feature_order(attributions);
  const size_t top_idx = selected_features.front();

  const std::string &top_feature = feature_names[top_idx];
  std::string top_value = "0";
  {
    auto it = input_values.find(top_feature);
    if (it != input_values.end() && !it->second.empty()) top_value = it->second[0];
  }
  std::string prediction_str = std::to_string(baseline_pred);
  std::string notes_str =
      top_feature + " (" + top_value + ") had the largest impact towards predicting " + prediction_str;

  ScopedJsonObject root_obj(new (std::nothrow) Json_object());
  if (!root_obj) return HA_ERR_GENERIC;

  for (const auto &fname : feature_names) {
    std::string val = "0";
    auto it = input_values.find(fname);
    if (it != input_values.end() && !it->second.empty()) val = it->second[0];
    try {
      double dval = std::stod(val);
      root_obj->add_alias(fname, new (std::nothrow) Json_double(dval));
    } catch (...) {
      root_obj->add_alias(fname, new (std::nothrow) Json_string(val));
    }
  }

  root_obj->add_alias("Notes", new (std::nothrow) Json_string(notes_str));
  root_obj->add_alias(ML_KEYWORDS::Prediction, new (std::nothrow) Json_double(baseline_pred));

  // ml_results sub-object
  ScopedJsonObject ml_results(new (std::nothrow) Json_object());
  if (!ml_results) return HA_ERR_GENERIC;

  ml_results->add_alias("notes", new (std::nothrow) Json_string(notes_str));

  ScopedJsonObject predictions_obj(new (std::nothrow) Json_object());
  if (!predictions_obj) return HA_ERR_GENERIC;
  predictions_obj->add_alias(target_name, new (std::nothrow) Json_double(baseline_pred));
  ml_results->add_alias(ML_KEYWORDS::predictions, predictions_obj.get());

  ScopedJsonObject attributions_obj(new (std::nothrow) Json_object());
  if (!attributions_obj) return HA_ERR_GENERIC;
  for (const size_t i : selected_features) {
    attributions_obj->add_alias(feature_names[i], new (std::nothrow) Json_double(attributions[i]));
    root_obj->add_alias(feature_names[i] + "_attribution", new (std::nothrow) Json_double(attributions[i]));
  }
  ml_results->add_alias("attributions", attributions_obj.get());

  root_obj->add_alias(ML_KEYWORDS::ml_results, ml_results.get());
  result = Json_wrapper(root_obj.release());
  ml_results.release();  // release ownership since it's now part of root_obj
  predictions_obj.release();
  attributions_obj.release();
  return 0;
}

int ML_regression::explain_table(THD *) { return 0; }

int ML_regression::predict_row(THD *, Json_wrapper &input_data, std::string &model_handle_name, Json_wrapper &option,
                               Json_wrapper &result) {
  assert(result.empty());
  std::ostringstream err;
  std::string keystr;
  OPTION_VALUE_T meta_feature_names, input_values, options;

  if (!option.empty() && Utils::parse_json(option, options, keystr, 0)) return HA_ERR_GENERIC;

  Json_wrapper model_meta;
  if (Utils::read_model_content(model_handle_name, model_meta)) return HA_ERR_GENERIC;

  if ((!input_data.empty() && Utils::parse_json(input_data, input_values, keystr, 0)) ||
      (!model_meta.empty() && Utils::parse_json(model_meta, meta_feature_names, keystr, 0))) {
    my_error(ER_ML_FAIL, MYF(0), "invalid input data or model meta info");
    return HA_ERR_GENERIC;
  }

  auto feature_names = meta_feature_names[ML_KEYWORDS::column_names];
  if (feature_names.size() != input_values.size()) {
    my_error(ER_ML_FAIL, MYF(0), "input data column count does not match the model feature count");
    return HA_ERR_GENERIC;
  }

  for (auto &feature_name : feature_names) {
    if (input_values.find(feature_name) == input_values.end()) {
      err << "input data missing model feature column: " << feature_name;
      my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
      return HA_ERR_GENERIC;
    }
  }

  txt2numeric_map_t txt2numeric;
  if (Utils::get_txt2num_dict(model_meta, txt2numeric)) return HA_ERR_GENERIC;

  Json_object *root_obj = new (std::nothrow) Json_object();
  if (!root_obj) return HA_ERR_GENERIC;

  std::vector<ml_record_type_t> sample_data;
  Utils::build_input_row(feature_names, input_values, sample_data, root_obj);

  std::vector<double> predictions;
  auto ret = Utils::ML_predict_row(C_API_PREDICT_NORMAL, model_handle_name, sample_data, txt2numeric, predictions);
  if (ret || predictions.empty()) {
    my_error(ER_ML_FAIL, MYF(0), "ML_predict_row failed");
    delete root_obj;
    return HA_ERR_GENERIC;
  }

  double predicted_value = predictions[0];
  root_obj->add_alias(ML_KEYWORDS::Prediction, new (std::nothrow) Json_double(predicted_value));

  // Build ml_results sub-object
  std::string target_name = "value";
  if (meta_feature_names.find(ML_KEYWORDS::target_column_name) != meta_feature_names.end() &&
      !meta_feature_names[ML_KEYWORDS::target_column_name].empty()) {
    target_name = meta_feature_names[ML_KEYWORDS::target_column_name][0];
  }

  Json_object *predictions_obj = new (std::nothrow) Json_object();
  if (!predictions_obj) {
    delete root_obj;
    return HA_ERR_GENERIC;
  }
  predictions_obj->add_alias(target_name, new (std::nothrow) Json_double(predicted_value));

  Json_object *ml_results_obj = new (std::nothrow) Json_object();
  if (!ml_results_obj) {
    delete predictions_obj;
    delete root_obj;
    return HA_ERR_GENERIC;
  }
  ml_results_obj->add_alias(ML_KEYWORDS::predictions, predictions_obj);

  root_obj->add_alias(ML_KEYWORDS::ml_results, ml_results_obj);
  result = Json_wrapper(root_obj);
  return 0;
}

namespace {
// Rows per LightGBM call in ML_MODEL_PREDICT_TABLE(); bounds the row buffer.
constexpr size_t kPredictBatchRows = 4096;
}  // namespace

// The one task implemented here, for the native ML_MODEL_PREDICT_TABLE(). It
// only writes rows: the output table must already exist with its `Prediction`
// and `ml_results` columns. See ML_algorithm::predict_table.
int ML_regression::predict_table(THD *, std::string &sch_tb_name, std::string &model_handle_name,
                                 std::string &out_sch_tb_name, Json_wrapper &options) {
  std::ostringstream err;
  std::string keystr;
  OPTION_VALUE_T parsed_options;

  if (!options.empty() && Utils::parse_json(options, parsed_options, keystr, 0)) {
    my_error(ER_ML_FAIL, MYF(0), "Failed to parse options JSON");
    return HA_ERR_GENERIC;
  }

  auto model = Utils::get_prepared_model(model_handle_name);
  if (!model) return HA_ERR_GENERIC;

  std::string in_schema_name, in_table_name;
  split_sch_table(sch_tb_name, in_schema_name, in_table_name);

  auto input_table_ptr = Utils::open_table_by_name(in_schema_name, in_table_name, TL_READ);
  if (!input_table_ptr) {
    err << "Failed to open input table: " << sch_tb_name;
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }
  TableGuard in_tg(input_table_ptr);

  std::string out_schema_name, out_table_name;
  split_sch_table(out_sch_tb_name, out_schema_name, out_table_name);

  auto output_table_ptr = Utils::open_table_by_name(out_schema_name, out_table_name, TL_WRITE);
  if (!output_table_ptr) {
    err << "Failed to open output table: " << out_sch_tb_name;
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }
  TableGuard out_tg(output_table_ptr);

  // Read model metadata
  Json_wrapper model_meta;
  if (Utils::read_model_content(model_handle_name, model_meta)) {
    err << "Failed to read model metadata for: " << model_handle_name;
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }

  OPTION_VALUE_T meta_info;
  if (!model_meta.empty() && Utils::parse_json(model_meta, meta_info, keystr, 0)) {
    err << "Failed to parse model metadata";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }

  auto feature_names = meta_info[ML_KEYWORDS::column_names];
  if (feature_names.empty()) {
    my_error(ER_ML_FAIL, MYF(0), "Model metadata missing feature column names");
    return HA_ERR_GENERIC;
  }

  txt2numeric_map_t txt2numeric;
  if (Utils::get_txt2num_dict(model_meta, txt2numeric)) {
    my_error(ER_ML_FAIL, MYF(0), "Failed to get txt2num dict from model");
    return HA_ERR_GENERIC;
  }

  // Bind every model feature to an input column once.
  PredictAdapter<Field **, std::vector<double>> adapter;
  if (!adapter.extract(in_tg.get(), feature_names, txt2numeric)) {
    err << "Input table is missing a required model feature column";
    my_error(ER_ML_FAIL, MYF(0), err.str().c_str());
    return HA_ERR_GENERIC;
  }

  // Locate output-table columns by name. Column names are matched
  // case-insensitively because `Prediction` keeps its declared spelling.
  int prediction_field_idx = -1;
  int ml_results_field_idx = -1;
  for (uint i = 0; i < out_tg.get()->s->fields; i++) {
    const char *fn = out_tg.get()->field[i]->field_name;
    if (my_strcasecmp(system_charset_info, fn, "Prediction") == 0) prediction_field_idx = (int)i;
    if (strcmp(fn, "ml_results") == 0) ml_results_field_idx = (int)i;
  }
  if (prediction_field_idx == -1 || ml_results_field_idx == -1) {
    my_error(ER_ML_FAIL, MYF(0), "Output table missing required 'Prediction' or 'ml_results' column");
    return HA_ERR_GENERIC;
  }

  // Build a map: input field name → input field index, for field-by-field copy
  std::unordered_map<std::string, uint> in_field_map;
  for (uint i = 0; i < in_tg.get()->s->fields; i++) in_field_map[in_tg.get()->field[i]->field_name] = i;

  // Resolve the output columns that mirror an input column once, up front.
  struct Mapped_column {
    uint out_idx;
    uint in_idx;
  };
  std::vector<Mapped_column> mapped_columns;
  for (uint oi = 0; oi < out_tg.get()->s->fields; oi++) {
    const char *out_fn = out_tg.get()->field[oi]->field_name;
    if (my_strcasecmp(system_charset_info, out_fn, "Prediction") == 0 || strcmp(out_fn, "ml_results") == 0) continue;
    auto it = in_field_map.find(out_fn);
    if (it == in_field_map.end()) continue;
    mapped_columns.push_back({oi, it->second});
  }

  if (in_tg.get()->file->ha_rnd_init(true)) {
    my_error(ER_ML_FAIL, MYF(0), "Failed to initialize table scan");
    return HA_ERR_GENERIC;
  }

  std::string target_name = "value";
  if (meta_info.find(ML_KEYWORDS::target_column_name) != meta_info.end() &&
      !meta_info[ML_KEYWORDS::target_column_name].empty())
    target_name = meta_info[ML_KEYWORDS::target_column_name][0];

  const size_t n_features = adapter.width();
  const size_t batch_rows = kPredictBatchRows;
  const size_t n_mapped = mapped_columns.size();
  const size_t stride = (model->num_class > 1) ? static_cast<size_t>(model->num_class) : 1;

  // One buffered row keeps only the text needed to rebuild the output row.
  struct Buffered_value {
    bool is_null{true};
    std::string text;
    const CHARSET_INFO *charset{nullptr};
  };

  std::vector<double> batch_features;        // batch_rows * n_features, row-major
  std::vector<Buffered_value> batch_values;  // batch_rows * n_mapped
  size_t buffered = 0;

  int error_rows = 0;

  auto flush_batch = [&]() {
    if (buffered == 0) return;

    std::vector<double> preds;
    if (Utils::ML_predict_batch(model, batch_features.data(), buffered, n_features, C_API_PREDICT_NORMAL, preds) ||
        preds.size() < buffered * stride) {
      // Same as the per-row path: count the rows and keep the scan going.
      error_rows += static_cast<int>(buffered);
      buffered = 0;
      batch_features.clear();
      batch_values.clear();
      return;
    }

    for (size_t r = 0; r < buffered; r++) {
      double predicted_value = PredictAdapter<Field **, std::vector<double>>::assemble(preds, r, stride);

      memset(out_tg.get()->record[0], 0, out_tg.get()->s->reclength);

      const Buffered_value *values = batch_values.data() + r * n_mapped;
      for (size_t c = 0; c < n_mapped; c++) {
        Field *dst = out_tg.get()->field[mapped_columns[c].out_idx];
        if (values[c].is_null) {
          dst->set_null();
        } else {
          dst->set_notnull();
          dst->store(values[c].text.data(), values[c].text.size(), values[c].charset);
        }
      }

      // Write prediction column
      {
        std::string pred_str = std::to_string(predicted_value);
        Field *pred_field = out_tg.get()->field[prediction_field_idx];
        pred_field->set_notnull();
        pred_field->store(pred_str.c_str(), pred_str.length(), &my_charset_utf8mb4_0900_ai_ci);
      }

      // Write ml_results JSON column
      {
        Json_object *ml_results_obj = new (std::nothrow) Json_object();
        if (ml_results_obj) {
          Json_object *preds_obj = new (std::nothrow) Json_object();
          if (preds_obj) {
            preds_obj->add_alias(target_name, new (std::nothrow) Json_double(predicted_value));
            ml_results_obj->add_alias(ML_KEYWORDS::predictions, preds_obj);
          }
          Json_wrapper wrapper(ml_results_obj);
          String json_str;
          wrapper.to_string(&json_str, false, "predict_table", [] { assert(false); });
          Field *ml_field = out_tg.get()->field[ml_results_field_idx];
          ml_field->set_notnull();
          ml_field->store(json_str.ptr(), json_str.length(), &my_charset_utf8mb4_0900_ai_ci);
        }
      }

      if (out_tg.get()->file->ha_write_row(out_tg.get()->record[0])) error_rows++;
    }

    buffered = 0;
    batch_features.clear();
    batch_values.clear();
  };

  int read_result;
  while ((read_result = in_tg.get()->file->ha_rnd_next(in_tg.get()->record[0])) == 0) {
    // Append the current row to the batch: numeric columns are read directly.
    adapter.encode(in_tg.get()->field, batch_features);

    batch_values.resize((buffered + 1) * n_mapped);
    Buffered_value *values = batch_values.data() + buffered * n_mapped;
    for (size_t c = 0; c < n_mapped; c++) {
      Field *src = in_tg.get()->field[mapped_columns[c].in_idx];
      values[c].is_null = src->is_null();
      values[c].text.clear();
      values[c].charset = nullptr;
      if (!values[c].is_null) {
        String tmp;
        src->val_str(&tmp);
        values[c].text.assign(tmp.ptr(), tmp.length());
        values[c].charset = tmp.charset();
      }
    }

    if (++buffered == batch_rows) flush_batch();
  }
  flush_batch();

  in_tg.get()->file->ha_rnd_end();

  if (read_result != HA_ERR_END_OF_FILE) {
    my_error(ER_ML_FAIL, MYF(0), "Error reading input table rows");
    return HA_ERR_GENERIC;
  }

  return (error_rows > 0) ? HA_ERR_GENERIC : 0;
}
ML_TASK_TYPE_T ML_regression::type() { return ML_TASK_TYPE_T::REGRESSION; }
}  // namespace ML
}  // namespace ShannonBase