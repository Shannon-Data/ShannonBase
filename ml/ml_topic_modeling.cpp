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

#include "ml_topic_modeling.h"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#include "include/my_base.h"
#include "include/mysqld_error.h"
#include "scope_guard.h"
#include "sql/auth/auth_common.h"
#include "sql/field.h"
#include "sql/sql_class.h"
#include "sql/table.h"

#include "ml_utils.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace ML {

struct Topic_model {
  std::string document_column;
  std::unordered_map<std::string, double> inverse_document_frequency;
};

namespace {
constexpr size_t max_document_bytes = 64 * 1024;
constexpr size_t max_corpus_bytes = 64 * 1024 * 1024;
constexpr size_t max_vocabulary = 50000;
constexpr size_t max_term_bytes = 128;
constexpr size_t max_model_bytes = 16 * 1024 * 1024;

int topic_error(THD *thd, const char *message) {
  if (!thd->is_error()) my_error(ER_ML_FAIL, MYF(0), message);
  return HA_ERR_GENERIC;
}

std::string json_string(Json_wrapper value) {
  if (value.empty() || value.type() != enum_json_type::J_STRING) return {};
  return {value.get_data(), value.get_data_length()};
}

// Count words and adjacent two-word phrases. Punctuation and stop words
// interrupt phrases. Separate Han ideographs so their bigrams remain usable.
std::unordered_map<std::string, size_t> count_terms(std::string_view document) {
  static const std::unordered_set<std::string_view> stop_words = {
      "a",     "an",   "and",  "are", "as",  "at",   "be",    "by",   "for",  "from", "has",  "he",
      "her",   "his",  "i",    "in",  "is",  "it",   "of",    "on",   "or",   "she",  "that", "the",
      "their", "they", "this", "to",  "was", "were", "which", "will", "with", "you"};
  std::unordered_map<std::string, size_t> terms;
  std::string word, previous;
  bool previous_ideograph = false;
  const auto flush_word = [&](bool ideograph = false) {
    if (word.empty()) return;
    if (word.size() > max_term_bytes || stop_words.contains(word)) {
      previous.clear();
    } else {
      ++terms[word];
      const std::string_view separator = previous_ideograph && ideograph ? "" : " ";
      if (!previous.empty() && previous.size() + separator.size() + word.size() <= max_term_bytes) {
        auto phrase = previous;
        phrase.append(separator).append(word);
        ++terms[std::move(phrase)];
      }
      previous = word;
      previous_ideograph = ideograph;
    }
    word.clear();
  };

  const auto size = static_cast<int32_t>(document.size());
  for (int32_t i = 0; i < size;) {
    UChar32 character;
    U8_NEXT(document.data(), i, size, character);
    if (character < 0 || !u_isalnum(character)) {
      flush_word();
      if (character < 0 || !u_isUWhiteSpace(character)) previous.clear();
      previous_ideograph = false;
      continue;
    }
    const bool ideograph = u_hasBinaryProperty(character, UCHAR_IDEOGRAPHIC);
    if (ideograph) flush_word();
    char utf8[U8_MAX_LENGTH];
    int32_t length = 0;
    U8_APPEND_UNSAFE(utf8, length, u_tolower(character));
    word.append(utf8, length);
    if (ideograph) flush_word(true);
  }
  flush_word();
  return terms;
}

std::shared_ptr<const Topic_model> parse_topic_model(std::string_view content) {
  if (content.empty() || content.size() > max_model_bytes) return nullptr;
  auto dom = Json_dom::parse(content.data(), content.size(), [](const char *, size_t) {}, [] {});
  if (!dom || dom->json_type() != enum_json_type::J_OBJECT) return nullptr;

  Json_wrapper object(std::move(dom));
  if (json_string(object.lookup({"format", 6})) != "shannon_topic_tfidf_v1") return nullptr;

  auto model = std::make_shared<Topic_model>();
  model->document_column = json_string(object.lookup({"document_column", 15}));
  auto terms = object.lookup({"weights", 7});
  if (model->document_column.empty() || model->document_column.size() > NAME_LEN || terms.empty() ||
      terms.type() != enum_json_type::J_OBJECT || !terms.length() || terms.length() > max_vocabulary)
    return nullptr;
  for (const auto &entry : Json_object_wrapper(terms)) {
    const auto &key = entry.first;
    const auto &value = entry.second;
    double weight;
    switch (value.type()) {
      case enum_json_type::J_DOUBLE:
        weight = value.get_double();
        break;
      case enum_json_type::J_UINT:
        weight = value.get_uint();
        break;
      case enum_json_type::J_INT:
        weight = value.get_int();
        break;
      default:
        return nullptr;
    }
    if (!key.length || key.length > max_term_bytes || !std::isfinite(weight) || weight < 1.0) return nullptr;
    model->inverse_document_frequency.emplace(std::string(key.str, key.length), weight);
  }
  return model;
}

int load_topic_model(THD *thd, const std::string &handle, std::string content) {
  auto model = parse_topic_model(content);
  if (!model || handle.empty()) return topic_error(thd, "Invalid topic model object");

  return Utils::register_prepared_model(handle, std::move(content), std::move(model)) ? 0 : HA_ERR_GENERIC;
}
}  // namespace

int ML_topic_modeling::train(THD *thd, Json_wrapper &model_object, Json_wrapper &model_metadata) {
  if (!m_target_name.empty()) return topic_error(thd, "Topic modeling requires a NULL target column");
  if (m_options.empty() || m_options.type() != enum_json_type::J_OBJECT)
    return topic_error(thd, "Topic modeling requires document_column");

  for (const char *key :
       {"model_list", "optimization_metric", "exclude_model_list", "exclude_column_list", "include_column_list"}) {
    if (m_options.lookup({key, strlen(key)}).type() != enum_json_type::J_ERROR)
      return topic_error(thd, "Unsupported topic modeling training option");
  }
  const auto document_column = json_string(m_options.lookup({"document_column", 15}));
  if (document_column.empty()) return topic_error(thd, "Topic modeling requires a text document_column");

  TableGuard source(Utils::open_table_by_name(m_sch_name, m_table_name, TL_READ));
  if (!source) return topic_error(thd, "Cannot open the topic modeling training table");

  TABLE *table = source.get();
  Field *document = nullptr;
  for (uint i = 0; i < table->s->fields; ++i) {
    Field *field = table->field[i];
    if (my_strcasecmp(system_charset_info, field->field_name, document_column.c_str()) == 0) {
      document = field;
      break;
    }
  }

  if (!document || document->result_type() != STRING_RESULT || document->charset() == &my_charset_bin ||
      (document->real_type() != MYSQL_TYPE_VARCHAR && document->real_type() != MYSQL_TYPE_STRING &&
       document->real_type() != MYSQL_TYPE_VAR_STRING && document->type() != MYSQL_TYPE_BLOB))
    return topic_error(thd, "Topic modeling document_column must be CHAR, VARCHAR, or TEXT");

  Table_ref *ref = table->pos_in_table_list;
  if (!ref || check_table_access(thd, SELECT_ACL, ref, false, 1, false) ||
      check_column_grant_in_table_ref(thd, ref, document->field_name, strlen(document->field_name), SELECT_ACL))
    return topic_error(thd, "Cannot read the topic modeling document column");

  auto *file = table->file;
  file->init_table_handle_for_HANDLER();
  if (file->ha_external_lock(thd, F_RDLCK)) return topic_error(thd, "Cannot lock the topic modeling training table");

  auto unlock = create_scope_guard([&] { file->ha_external_lock(thd, F_UNLCK); });
  ShannonBase::Utils::ColumnMapGuard bitmap(table, ShannonBase::Utils::ColumnMapGuard::TYPE::READ);

  if (file->ha_rnd_init(true)) return topic_error(thd, "Cannot scan the topic modeling training table");

  auto end_scan = create_scope_guard([&] { file->ha_rnd_end(); });

  std::unordered_map<std::string, size_t> document_frequency;
  size_t documents = 0, corpus_bytes = 0;
  String raw, utf8;
  for (;;) {
    if (thd->killed) {
      thd->send_kill_message();
      return HA_ERR_QUERY_INTERRUPTED;
    }
    const int rc = file->ha_rnd_next(table->record[0]);
    if (rc == HA_ERR_END_OF_FILE) break;
    if (rc == HA_ERR_RECORD_DELETED) continue;
    if (rc) return topic_error(thd, "Topic modeling training table scan failed");
    if (document->is_null()) continue;

    const String *value = document->val_str(&raw);
    if (!value) return topic_error(thd, "Cannot read a topic modeling training document");
    if (value->length() > max_document_bytes) return topic_error(thd, "Topic document exceeds 64 KiB");

    uint conversion_errors = 0;
    if (utf8.copy(value->ptr(), value->length(), value->charset(), &my_charset_utf8mb4_bin, &conversion_errors) ||
        conversion_errors)
      return topic_error(thd, "Cannot convert a topic document to UTF-8");

    if (utf8.length() > max_document_bytes) return topic_error(thd, "Topic document exceeds 64 KiB in UTF-8");

    corpus_bytes += utf8.length();
    if (corpus_bytes > max_corpus_bytes) return topic_error(thd, "Topic training corpus exceeds 64 MiB");

    auto terms = count_terms({utf8.ptr(), utf8.length()});
    if (terms.empty()) continue;

    ++documents;
    for (const auto &entry : terms) {
      ++document_frequency[entry.first];
      if (document_frequency.size() > max_vocabulary)
        return topic_error(thd, "Topic training vocabulary exceeds 50000 terms");
    }
  }
  if (!documents) return topic_error(thd, "Topic training requires at least one document with usable terms");

  auto weights = create_dom_ptr<Json_object>();
  if (!weights) return HA_ERR_GENERIC;
  for (const auto &[term, frequency] : document_frequency) {
    const double weight = 1.0 + std::log((1.0 + documents) / (1.0 + frequency));
    if (weights->add_alias(term, create_dom_ptr<Json_double>(weight))) return HA_ERR_GENERIC;
  }

  auto object = create_dom_ptr<Json_object>();
  auto metadata = create_dom_ptr<Json_object>();
  auto columns = create_dom_ptr<Json_array>();
  if (!object || !metadata || !columns) return HA_ERR_GENERIC;

  const std::string canonical_column(document->field_name);
  if (object->add_alias("format", create_dom_ptr<Json_string>("shannon_topic_tfidf_v1")) ||
      object->add_alias("document_column", create_dom_ptr<Json_string>(canonical_column)) ||
      object->add_alias("weights", std::move(weights)) ||
      columns->append_alias(create_dom_ptr<Json_string>(canonical_column)) ||
      metadata->add_alias("task", create_dom_ptr<Json_string>("TOPIC_MODELING")) ||
      metadata->add_alias("status", create_dom_ptr<Json_string>("READY")) ||
      metadata->add_alias("algorithm_name", create_dom_ptr<Json_string>("TF-IDF")) ||
      metadata->add_alias("train_table_name", create_dom_ptr<Json_string>(m_sch_name + "." + m_table_name)) ||
      metadata->add_alias("document_column", create_dom_ptr<Json_string>(canonical_column)) ||
      metadata->add_alias("column_names", std::move(columns)) ||
      metadata->add_alias("n_rows", create_dom_ptr<Json_uint>(documents)))
    return HA_ERR_GENERIC;

  model_object = Json_wrapper(std::move(object));
  model_metadata = Json_wrapper(std::move(metadata));
  return 0;
}

int ML_topic_modeling::load(THD *thd, std::string &model_content) {
  return load_topic_model(thd, m_handler_name, std::move(model_content));
}

int ML_topic_modeling::load_from_file(THD *thd, std::string &model_file_full_path, std::string &model_handle_name) {
  return load_topic_model(thd, model_handle_name, Utils::read_file(model_file_full_path));
}

int ML_topic_modeling::unload(THD *, std::string &model_handle_name) {
  return Utils::unregister_prepared_model(model_handle_name);
}

int ML_topic_modeling::import(THD *thd, Json_wrapper &, Json_wrapper &, std::string &) {
  return topic_error(thd, "Native topic model import is not supported");
}

double ML_topic_modeling::score(THD *thd, std::string &, std::string &, std::string &, std::string &, Json_wrapper &) {
  topic_error(thd, "ML_SCORE is not supported for topic modeling");
  return 0.0;
}

int ML_topic_modeling::explain(THD *, std::string &, std::string &, std::string &, Json_wrapper &) {
  my_error(ER_ML_FAIL, MYF(0), "This explanation routine is not supported for topic modeling");
  return HA_ERR_GENERIC;
}
int ML_topic_modeling::explain_row(THD *, Json_wrapper &, std::string &, Json_wrapper &, Json_wrapper &) {
  my_error(ER_ML_FAIL, MYF(0), "This explanation routine is not supported for topic modeling");
  return HA_ERR_GENERIC;
}
int ML_topic_modeling::explain_table(THD *) {
  my_error(ER_ML_FAIL, MYF(0), "This explanation routine is not supported for topic modeling");
  return HA_ERR_GENERIC;
}
int ML_topic_modeling::predict_row(THD *thd, Json_wrapper &input, std::string &handle, Json_wrapper &options,
                                   Json_wrapper &result) {
  auto prepared = Utils::get_prepared_model(handle);
  if (!prepared || !prepared->topic_model) return topic_error(thd, "Topic model is not loaded");
  const auto &model = *prepared->topic_model;
  if (input.empty() || input.type() != enum_json_type::J_OBJECT)
    return topic_error(thd, "Topic prediction requires a JSON object");

  size_t topk = 10;
  if (!options.empty() && options.type() != enum_json_type::J_NULL) {
    if (options.type() != enum_json_type::J_OBJECT)
      return topic_error(thd, "Topic prediction options must be an object");

    const auto count = options.lookup({"topk", 4});
    if (count.type() != enum_json_type::J_ERROR) {
      if (count.type() == enum_json_type::J_UINT && count.get_uint() > 0)
        topk = std::min<uint64_t>(count.get_uint(), max_vocabulary);
      else if (count.type() == enum_json_type::J_INT && count.get_int() > 0)
        topk = std::min<int64_t>(count.get_int(), max_vocabulary);
      else
        return topic_error(thd, "Topic prediction topk must be a positive integer");
    }
  }

  auto text = input.lookup({model.document_column.data(), model.document_column.size()});
  if (text.empty() || (text.type() != enum_json_type::J_STRING && text.type() != enum_json_type::J_NULL))
    return topic_error(thd, "Topic prediction requires a text document column");

  if (text.type() == enum_json_type::J_STRING && text.get_data_length() > max_document_bytes)
    return topic_error(thd, "Topic document exceeds 64 KiB");

  std::vector<std::pair<double, std::string_view>> ranked;
  if (text.type() == enum_json_type::J_STRING) {
    for (const auto &[term, count] : count_terms({text.get_data(), text.get_data_length()})) {
      const auto weight = model.inverse_document_frequency.find(term);
      if (weight != model.inverse_document_frequency.end())
        ranked.emplace_back((1.0 + std::log(static_cast<double>(count))) * weight->second, weight->first);
    }
  }
  const size_t limit = std::min(topk, ranked.size());
  std::partial_sort(ranked.begin(), ranked.begin() + limit, ranked.end(), [](const auto &lhs, const auto &rhs) {
    if (lhs.first != rhs.first) return lhs.first > rhs.first;
    return lhs.second < rhs.second;
  });

  auto tags = create_dom_ptr<Json_array>();
  if (!tags) return HA_ERR_GENERIC;

  for (size_t i = 0; i < limit; ++i) {
    if (tags->append_alias(create_dom_ptr<Json_string>(ranked[i].second))) return HA_ERR_GENERIC;
  }

  auto predictions = create_dom_ptr<Json_object>();
  auto ml_results = create_dom_ptr<Json_object>();
  auto output = create_dom_ptr<Json_object>();
  if (!predictions || !ml_results || !output) return HA_ERR_GENERIC;
  if (predictions->add_alias("tags", std::move(tags)) || ml_results->add_alias("predictions", std::move(predictions)) ||
      output->add_alias("ml_results", std::move(ml_results)))
    return HA_ERR_GENERIC;

  result = Json_wrapper(std::move(output));
  return 0;
}
// sys.ML_PREDICT_TABLE uses the shared SQL path and calls predict_row().
int ML_topic_modeling::predict_table(THD *, std::string &, std::string &, std::string &, Json_wrapper &) {
  my_error(ER_ML_FAIL, MYF(0), "Use sys.ML_PREDICT_TABLE for topic modeling");
  return HA_ERR_GENERIC;
}
}  // namespace ML
}  // namespace ShannonBase
