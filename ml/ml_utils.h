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
#ifndef __SHANNONBASE_ML_UTILS_H__
#define __SHANNONBASE_ML_UTILS_H__

#include <memory>
#include <set>
#include <string>

#include "extra/lightgbm/include/LightGBM/c_api.h"
#include "include/thr_lock.h"  //TL_READ

#include "ml_info.h"

class THD;
class TABLE;
class handler;
class Json_wrapper;
class Json_object;
using std::string;

namespace ShannonBase {
namespace ML {
class Utils {
 public:
  static int check_table_available(std::string &sch_tb_name);

  // open a table via schema name and table name.
  static TABLE *open_table_by_name(const std::string &schema_name, const std::string &table_name, thr_lock_type mode);

  // get the primary a openned table handler on success, otherwise nullptr.
  static handler *get_primary_handler(TABLE *source_table_ptr);

  // get the secondary handler of a openned table.
  static handler *get_secondary_handler(TABLE *source_table_ptr);

  /**
   * @brief No-op close for TABLE objects.
   *
   * In the current design, the lifecycle of TABLE objects is managed by
   * the SQL layer. Specifically, all opened tables will be automatically
   * closed by the caller through `close_thread_tables()`. Therefore, this
   * function does not need to manually close or free the TABLE instance.
   *
   * @param table The TABLE pointer to close (unused in this implementation).
   * @return Always returns 0.
   */
  static int close_table(TABLE *table);

  /** to training a mode by using specific data. success, returns hanlde of the trained model,
   *  otherwise, returns nullptr.
   *  @param[in] task_mode, task mode, such as classification, regression, etc.
   *  @param[in] data_type, the data type, such as INT32, FLOAT32, etc.
   *  @param[in] training data, the source data.
   *  @param[in] n_data, # of source data.
   *  @param[in] n_feature, # of features used to do training.
   *  @param[in] label_data_type, the type of labelled data.
   *  @param[in] label_data, the source of the labelled data.
   *  @param[in] model_content, the trained model in string format.
   *  @retval handler of trained mode on success. Otherwise, null failed
   */
  static int ML_train(std::string &task_mode, uint data_type, const void *training_data, uint n_data,
                      const char **features_name, uint n_feature, uint label_data_type, const void *label_data,
                      std::string &model_content);

  /**
   * to calcl the pobilities of a trained model with mutl-rows data.
   * @param[in] type, prediction type used.
   * @param[in] model_handle_name, the name of loaded model name.
   * @param[in] testing_data, the test data.
   * @param[in] features, feature names array.
   * @param[in] lable_col_name, label column name.
   * @param[out] predictions, the prediction values.
   * @retval 0 success, otherwise failed.
   */
  static int model_predict(int type, std::string &model_handle_name, size_t n_samples, size_t n_features,
                           std::vector<double> &testing_data, std::vector<double> &predictions);

  /**
   * to predict the result of a model with one user input data row, do normailization with
   * the dictionary before do prediction.
   * @param[in] type, which type of prediction used.
   * @param[in] model_handle_name, the name of loaded model name.
   * @param[in] input_data, the input data.
   * @param[in] txt2numeric_dict, the txt2numeric dict.
   * @param[out] result, the result of prediction.
   * @retval 0 success, otherwise failed.
   */
  static int ML_predict_row(int type, std::string &model_handle_name, std::vector<ml_record_type_t> &input_data,
                            txt2numeric_map_t &txt2numeric_dict, std::vector<double> &predictions);

  /**
   * Build the model input row of one ML_MODEL_PREDICT_ROW call and echo the
   * values into the result object. Shared by the four task implementations.
   * @param[in] feature_names, the model features, in model order.
   * @param[in] input_values, the user-supplied row.
   * @param[out] row, name/value pairs fed to ML_predict_row().
   * @param[out] echo_obj, receives the values back; may be nullptr.
   */
  static void build_input_row(const std::vector<std::string> &feature_names, const OPTION_VALUE_T &input_values,
                              std::vector<ml_record_type_t> &row, Json_object *echo_obj);

  /**
   * to build up a json format model metadata.
   * params defintion ref to: https://dev.mysql.com/doc/heatwave/en/mys-hwaml-ml-model-metadata.html
   * @retrun none-nullptr success, meta_data is the built meta inforation, otherwise failed.
   */
  static Json_object *build_up_model_metadata(
      std::string &task, std::string &target_column_name, std::string &tain_table_name,
      std::vector<std::string> &featurs_name, Json_object *model_explanation, std::string &notes, std::string &format,
      std::string &status, std::string &model_quality, double training_time, std::string &algorithm_name,
      double training_score, size_t n_rows, size_t n_columns, size_t n_selected_rows, size_t n_selected_columns,
      std::string &optimization_metric, std::vector<std::string> &selected_column_names, double contamination,
      Json_wrapper *train_options, std::string &training_params, Json_object *onnx_inputs_info,
      Json_object *onnx_outputs_info, Json_object *training_drift_metric, size_t chunks,
      txt2numeric_map_t &txt2num_dict);

  /* get the model content via handle name, sucess return 0, otherise failed.
   * Served from the in-process metadata cache when possible; the catalog table
   * is only opened on a miss.
   * @param[in] model_handle_name,model user name.
   * @param[in] options, the model option we got. JSON format.
   * @retval 0 success.
   * @retval error code failed.
   */
  static int read_model_content(std::string &model_handle_name, Json_wrapper &options);

  /* Drop every cached MODEL_CATALOG.MODEL_METADATA row. Called by the paths that
   * write model catalogs (load/unload/import/train) so a cache hit can never be
   * served after the row changed.
   */
  static void invalidate_model_meta_cache();

  /* get the model object content via handle name, sucess return 0, otherise failed.
   * @param[in] model_user_name, model user name.
   * @param[in/out] model_content, the model content. JSON format.
   * @retval 0 success.
   * @retval error code failed.
   */
  static int read_model_object_content(std::string &model_handle_name, std::string &model_content);

  /**
   * to build a model from string, which is stored by saviing the model to file/string.
   * @param[in] model_content, the trained model content.
   * @return BoosterHandle success, otherwise nullptr.
   */
  static BoosterHandle load_trained_model_from_string(std::string &model_content);

  /**
   * Deserialize the model once and register it under model_handle_name, so the
   * prediction path never calls LGBM_BoosterLoadModelFromString again. The
   * serialized bytes are released before returning; only their size is kept.
   * @param[in] model_content, the serialized model, moved in and freed here.
   * @param[in] topic_model, an already parsed model for the topic prediction path.
   * @return the registered model, or nullptr on failure (an error is raised).
   */
  static Prepared_model_ptr register_prepared_model(const std::string &model_handle_name, std::string model_content,
                                                    std::shared_ptr<const Topic_model> topic_model = nullptr);

  /**
   * Fetch a registered model.
   * @retval nullptr when the handle is not loaded (an error is raised).
   */
  static Prepared_model_ptr get_prepared_model(const std::string &model_handle_name);

  /**
   * Drop a model from the registry. In-flight statements keep their handle alive
   * through their Prepared_model_ptr.
   * @retval 0 success, HA_ERR_GENERIC when the handle was not loaded.
   */
  static int unregister_prepared_model(const std::string &model_handle_name);

  /**
   * Predict many rows with one LightGBM call.
   * @param[in] model, the prepared model.
   * @param[in] data, nrow * ncol doubles, row-major.
   * @param[out] predictions, nrow * num_class values, row-major.
   * @retval 0 success, otherwise failed.
   */
  static int ML_predict_batch(const Prepared_model_ptr &model, const double *data, size_t nrow, size_t ncol, int type,
                              std::vector<double> &predictions);

  /**
   * Encode one feature value the way the model was trained: the txt2numeric
   * dictionary when the column is categorical, otherwise a plain number.
   */
  static double ML_encode_feature(const std::string &feature_name, const std::string &value,
                                  const txt2numeric_map_t &txt2numeric_dict);

  /**
   * parse an option value that must be a number. Option values come straight
   * from user JSON, so a non-numeric one must not escape as an exception.
   * @param[in] str, the raw option value.
   * @param[in] default_value, returned when str is empty or not a number.
   * @return the parsed value, or default_value.
   */
  static double to_double_or(const std::string &str, double default_value);
  static int to_int_or(const std::string &str, int default_value);

  /**
   * look an option up and parse it as a number, falling back to default_value
   * when the key is absent, its value list is empty, or the value is not numeric.
   */
  static double option_to_double_or(const OPTION_VALUE_T &options, const char *key, double default_value);
  static int option_to_int_or(const OPTION_VALUE_T &options, const char *key, int default_value);

  static int update_model_in_catalog(TABLE *table, const std::string &model_handle, size_t field_no,
                                     const std::string &field_value);
  /**
   * parse the model option into string formation, and get the value. rewrites from `wrapper_to_string` function.
   * @param[in] options, the model option in JSON format.
   * @param[out] option_value, the value of the option.
   * @param[in] key, the key of the option.
   * @param[in] depth, the depth of the option, start from 0.
   * @return 0 success, otherwise failed.f
   */
  static int parse_json(Json_wrapper &options, OPTION_VALUE_T &option_value, std::string &key, size_t depth);

  /**
   * to split a string by a del, and stores into a vector.
   * @param[in]
   *
   * */
  static int splitString(const std::string &str, char delimiter, std::vector<std::string> &output);

  static std::string read_file(std::string &file_path);

  static int get_txt2num_dict(Json_wrapper &model_meta, txt2numeric_map_t &txt2num_dict);

  static int read_data(TABLE *table, std::vector<double> &train_data, std::vector<std::string> &features_name,
                       std::string &label_name, std::vector<float> &label_data, int &n_class,
                       txt2numeric_map_t &txt2numeric_dict, const std::vector<std::string> *include_cols = nullptr,
                       const std::vector<std::string> *exclude_cols = nullptr, bool classification = false,
                       Json_wrapper *model_meta = nullptr);
  static int read_evaluation_data(TABLE *table, std::vector<double> &data, std::vector<std::string> &features,
                                  std::string &target, std::vector<float> &labels, int &n_class,
                                  std::string &model_handle, bool classification = false);

  static double calculate_accuracy(size_t n_sample, const std::vector<double> &predictions,
                                   const std::vector<float> &label_data);

  static double calculate_balanced_accuracy(size_t n_sample, const std::vector<double> &predictions,
                                            const std::vector<float> &label_data);

  static inline bool is_system_schema(const char *schema_name) {
    return (strncmp(schema_name, "mysql", 5) == 0 || strncmp(schema_name, "information_schema", 18) == 0 ||
            strncmp(schema_name, "performance_schema", 18) == 0 || strncmp(schema_name, "sys", 3) == 0 ||
            strncmp(schema_name, "SYS_", 4) == 0);
  }

  static void parse_common_options(Json_wrapper &options, std::vector<std::string> &include_cols,
                                   std::vector<std::string> &exclude_cols, std::vector<std::string> &model_list,
                                   std::vector<std::string> &exclude_model_list, std::string &optimization_metric,
                                   std::string &notes);

  static void parse_semisupervised_options(Json_wrapper &experimental_obj, bool &semisupervised, int &min_labels,
                                           int &n_neighbors, std::string &ensemble_score);

  /**
   * Parse log_anomaly_detection options (logad_options).
   */
  static void parse_logad_options(Json_wrapper &options, std::string &additional_masking_regex, int &window_size,
                                  int &window_stride, std::string &log_source_column, std::string &embedding_model,
                                  std::string &keyword_model);

  /**
   * Validate that the training table does not exceed size limits:
   * 10 GB, 100M rows, 1017 columns.
   * @return 0 if valid, error code otherwise.
   */
  static int validate_table_size(TABLE *table);

  /**
   * Validate that the target column is not a text type.
   * @return 0 if valid, error code otherwise.
   */
  static int validate_target_not_text(TABLE *table, const std::string &target_name);

  /**
   * Filter model_list by removing models in exclude_model_list.
   */
  static void apply_exclude_model_list(std::vector<std::string> &model_list,
                                       const std::vector<std::string> &exclude_model_list);

  /**
   * Compute permutation importance for a trained LightGBM model.
   * Used for ML_EXPLAIN auto-run during ML_TRAIN.
   *
   * Currently only supports CLASSIFICATION (binary and multi-class).
   * For REGRESSION, FORECASTING, and other task types, returns nullptr.
   *
   * @param model_content_json  The JSON-wrapped model content from ML_train
   * @param train_data          Flat row-major training data (n_samples * n_features)
   * @param feature_names       Feature column names
   * @param n_samples           Number of training samples
   * @param n_features          Number of features
   * @param label_data          Training labels (for scoring)
   * @param task_type           ML task type (CLASSIFICATION / REGRESSION / etc.)
   * @return Json_object mapping feature_name -> importance score, or nullptr on failure
   */
  static Json_object *compute_permutation_importance(std::string &model_content_json,
                                                     const std::vector<double> &train_data,
                                                     const std::vector<std::string> &feature_names, size_t n_samples,
                                                     size_t n_features, const std::vector<float> &label_data,
                                                     ML_TASK_TYPE_T task_type);

  static const std::map<std::string, std::string> METRIC_MAP;

  /**
   * Resolve a user-supplied optimization_metric name (case-insensitive) to the
   * underlying training metric name via METRIC_MAP. On an unknown metric this
   * raises ER_ML_FAIL and returns a non-zero error code instead of throwing.
   * @param[in]  optimization_metric  the raw name from the ML_TRAIN options
   * @param[out] resolved_metric      the mapped metric name on success
   * @return 0 on success, HA_ERR_GENERIC on an unknown metric.
   */
  static int resolve_optimization_metric(const std::string &optimization_metric, std::string &resolved_metric);

 private:
  Utils() = delete;
  virtual ~Utils() = delete;
  // disable copy ctor, operator=, etc.
};

class TableGuard {
 public:
  explicit TableGuard(TABLE *table = nullptr) : m_table(table) {}

  ~TableGuard() {
    if (m_table != nullptr) {
      Utils::close_table(m_table);
    }
  }

  TableGuard(const TableGuard &) = delete;
  TableGuard &operator=(const TableGuard &) = delete;

  TableGuard(TableGuard &&other) noexcept : m_table(other.m_table) { other.m_table = nullptr; }

  TableGuard &operator=(TableGuard &&other) noexcept {
    if (this != &other) {
      if (m_table != nullptr) {
        Utils::close_table(m_table);
      }
      m_table = other.m_table;
      other.m_table = nullptr;
    }
    return *this;
  }

  TABLE *get() const { return m_table; }

  TABLE *release() {
    TABLE *temp = m_table;
    m_table = nullptr;
    return temp;
  }

  void reset(TABLE *new_table = nullptr) {
    if (m_table != nullptr) {
      Utils::close_table(m_table);
    }
    m_table = new_table;
  }

  explicit operator bool() const { return m_table != nullptr; }

 private:
  TABLE *m_table;
};
}  // namespace ML
}  // namespace ShannonBase
#endif  // __SHANNONBASE_ML_REGRESSION_H__
