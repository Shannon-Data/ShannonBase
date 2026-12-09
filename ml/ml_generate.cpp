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

   The fundamental code for GenAI.

   The ML_GENERATE routine uses the specified large language model (LLM) to
   generate text-based content as a response for the given natural-language
   query.

   Copyright (c) 2023-, Shannon Data AI and/or its affiliates.
*/
#include "ml_generate.h"

#include <chrono>
#include <map>
#include <mutex>
#include <semaphore>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/* my_rapidjson_size_t.h must precede the rapidjson headers: it fixes
   rapidjson::SizeType to size_t for the whole server, and including a
   rapidjson header without it first gives this translation unit a
   different SizeType from every other one. */
#include <my_rapidjson_size_t.h>  // IWYU pragma: keep

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include "include/my_inttypes.h"
#include "include/mysqld_error.h"
#include "include/thr_lock.h"  // TL_READ
#include "sql/current_thd.h"
#include "sql/derror.h"  // ER_TH
#include "sql/field.h"   // Field
#include "sql/handler.h"
#include "sql/mysqld.h"
#include "sql/sql_base.h"
#include "sql/sql_class.h"  // THD
#include "sql/table.h"

#include "ml_info.h"
#include "ml_utils.h"                         // ml utils
#include "storage/innobase/include/ut0dbg.h"  // for ut_a

#include "infra_component/llm_generate_ollama.h"
#include "infra_component/llm_generate_onnx.h"

extern char mysql_home[FN_REFLEN];
extern char mysql_llm_home[FN_REFLEN];

namespace ShannonBase {
namespace ML {

/*
 * Set of provider strings that do NOT require local model files.
 * Extend this set when adding new remote backends.
 **/
static const std::unordered_set<std::string> k_remote_providers = {"ollama",  "openai",   "dashscope",
                                                                   "qianfan", "deepseek", "anthropic"};

/*
 * Process-wide pool of loaded local generators. Constructing a TextGenerator is
 * a full ONNX session load plus tokenizer load, and ML_GENERATE used to pay it
 * on every call. A generator carries per-call state (KV cache, bound buffers),
 * so it is never shared concurrently: a call takes one out of the pool for its
 * duration (or builds a new one) and puts it back, reset, when done.
 *
 * Bounded per key so idle sessions cannot pin unbounded memory. Files replaced
 * on disk are not noticed until the server restarts or the entry is evicted.
 */
namespace {
constexpr size_t k_max_idle_per_model = 2;
constexpr size_t k_max_generator_sessions = 4;

class Local_generator_pool {
 public:
  using Gen = LLM_Generate::TextGenerator;

  class Lease {
   public:
    Lease(Local_generator_pool *pool, std::string key, std::unique_ptr<Gen> gen)
        : m_pool(pool), m_key(std::move(key)), m_gen(std::move(gen)) {}
    Lease(Lease &&) = default;
    ~Lease() {
      if (m_gen) m_pool->release(m_key, std::move(m_gen));
    }
    explicit operator bool() const { return m_gen != nullptr; }
    Gen *operator->() { return m_gen.get(); }
    Gen &operator*() { return *m_gen; }

   private:
    Local_generator_pool *m_pool;
    std::string m_key;
    std::unique_ptr<Gen> m_gen;
  };

  Lease acquire(const std::string &model_path, const std::string &token_path,
                const LLM_Generate::GenerationOptions &opts) {
    std::string key = model_path + "|" + token_path + "|" + opts.model_id;
    std::unique_ptr<Gen> gen;
    {
      std::lock_guard<std::mutex> guard(m_mutex);
      auto it = m_idle.find(key);
      if (it != m_idle.end()) {
        gen = std::move(it->second.back());
        it->second.pop_back();
        if (it->second.empty()) m_idle.erase(it);
      } else if (m_sessions >= k_max_generator_sessions) {
        if (m_idle.empty()) return Lease(this, std::move(key), nullptr);
        auto idle = m_idle.begin();
        idle->second.pop_back();
        if (idle->second.empty()) m_idle.erase(idle);
        --m_sessions;
      }
      if (!gen) ++m_sessions;
    }
    try {
      if (gen)
        gen->SetOptions(opts);
      else
        gen = std::make_unique<Gen>(model_path, token_path, opts);
    } catch (...) {
      std::lock_guard<std::mutex> guard(m_mutex);
      --m_sessions;
      throw;
    }
    return Lease(this, std::move(key), std::move(gen));
  }

 private:
  void release(const std::string &key, std::unique_ptr<Gen> gen) {
    gen->Reset();
    std::lock_guard<std::mutex> guard(m_mutex);
    if (gen->Initialized()) {
      try {
        auto &slot = m_idle[key];
        if (slot.size() < k_max_idle_per_model) {
          slot.push_back(std::move(gen));
          return;
        }
      } catch (const std::bad_alloc &) {
        auto it = m_idle.find(key);
        if (it != m_idle.end() && it->second.empty()) m_idle.erase(it);
      }
    }
    gen.reset();
    --m_sessions;
  }

  std::mutex m_mutex;
  size_t m_sessions{0};
  std::unordered_map<std::string, std::vector<std::unique_ptr<Gen>>> m_idle;
};

// Intentionally leaked, like the embedding model cache: avoids static
// destruction order problems with ORT at shutdown.
Local_generator_pool &local_pool() {
  static Local_generator_pool *pool = new Local_generator_pool();
  return *pool;
}
}  // namespace

std::string ML_generate_table::Generate(std::string &, Json_wrapper &) {
  std::string result;
  return result;
}

std::string ML_generate_row::Generate(std::string &text, Json_wrapper &option) {
  std::string result;
  ShannonBase::ML::OPTION_VALUE_T opt_values;
  std::string keystr;

  if (ShannonBase::ML::Utils::parse_json(option, opt_values, keystr, 0)) {
    my_error(ER_ML_FAIL, MYF(0), "can not parse the option");
    return result;
  }

  std::string model_name("Llama-3.2-3B-Instruct");  // default
  keystr = "model_id";
  if (opt_values.find(keystr) != opt_values.end()) model_name = opt_values[keystr].size() ? opt_values[keystr][0] : "";

  std::string home_path(mysql_llm_home);
  if (!home_path.length()) home_path.append(mysql_home);

  std::string provider_str;
  keystr = "provider";
  if (opt_values.find(keystr) != opt_values.end() && !opt_values[keystr].empty()) {
    provider_str = opt_values[keystr][0];
    std::transform(provider_str.begin(), provider_str.end(), provider_str.begin(), ::tolower);
  }
  const bool is_remote_backend = k_remote_providers.count(provider_str) > 0;

  // local model path validation (skip for remote backends)
  std::string model_path(home_path);
  model_path.append("llm-models/").append(model_name).append("/onnx/");
  if (!is_remote_backend && !std::filesystem::exists(model_path)) {
    std::string err("can not find the model: ");
    err.append(model_name);
    my_error(ER_ML_FAIL, MYF(0), err.c_str());
    return result;
  }

  std::string token_path(home_path);
  token_path.append("llm-models/").append(model_name).append("/");
  if (!is_remote_backend && !std::filesystem::exists(token_path)) {
    std::string err("can not find the token path: ");
    err.append(model_name);
    my_error(ER_ML_FAIL, MYF(0), err.c_str());
    return result;
  }

  std::string task_str("generation");
  keystr = "task";
  if (opt_values.find(keystr) != opt_values.end() && !opt_values[keystr].empty()) {
    task_str = opt_values[keystr][0];
    std::transform(task_str.begin(), task_str.end(), task_str.begin(), ::tolower);
  }

  if (task_str == "pii_detect" || task_str == "pii_mask")
    return pii_task(text, opt_values, task_str, model_path, token_path);
  return text_generation_task(text, opt_values, task_str, model_path, token_path);
}

std::string ML_generate_row::text_generation_task(const std::string &text,
                                                  const ShannonBase::ML::OPTION_VALUE_T &opt_values,
                                                  const std::string &task_str, const std::string &model_path,
                                                  const std::string &token_path) {
  auto get_opt = [&](const std::string &key) -> std::string {
    auto it = opt_values.find(key);
    return (it != opt_values.end() && !it->second.empty()) ? it->second[0] : "";
  };

  LLM_Generate::GenerationOptions gen_options;

  if (std::string lang = get_opt("language"); !lang.empty()) {
    std::transform(lang.begin(), lang.end(), lang.begin(), ::tolower);
    gen_options.setLanguage(lang);
  }

  gen_options.model_id = get_opt("model_id");
  gen_options.setModelDefaults(gen_options.model_id);
  gen_options.optimizeForModelSize();
  gen_options.task = task_str;

  if (std::string ctx = get_opt("context"); !ctx.empty()) gen_options.context = ctx;
  if (std::string v = get_opt("temperature"); !v.empty()) gen_options.temperature = std::atof(v.c_str());
  if (std::string v = get_opt("max_tokens"); !v.empty()) gen_options.max_tokens = std::atoi(v.c_str());
  if (std::string v = get_opt("top_k"); !v.empty()) gen_options.top_k = std::atoi(v.c_str());
  if (std::string v = get_opt("top_p"); !v.empty()) gen_options.top_p = std::atof(v.c_str());
  if (std::string v = get_opt("repeat_penalty"); !v.empty()) gen_options.repeat_penalty = std::atof(v.c_str());
  if (std::string v = get_opt("presence_penalty"); !v.empty()) gen_options.presence_penalty = std::atof(v.c_str());
  if (std::string v = get_opt("frequency_penalty"); !v.empty()) gen_options.frequency_penalty = std::atof(v.c_str());

  if (auto it = opt_values.find("stop_sequences"); it != opt_values.end()) gen_options.stop_sequences = it->second;

  if (std::string v = get_opt("speculative_decoding"); !v.empty()) {
    std::transform(v.begin(), v.end(), v.begin(), ::tolower);
    gen_options.speculative_decoding = (v == "true");
  }

  if (std::string prov = get_opt("provider"); !prov.empty()) {
    std::transform(prov.begin(), prov.end(), prov.begin(), ::tolower);
    if (prov == "ollama")
      gen_options.provider = LLM_Generate::MLProvider::OLLAMA;
    else if (prov == "openai")
      gen_options.provider = LLM_Generate::MLProvider::OPENAI_COMPAT;
    else if (prov == "dashscope")
      gen_options.provider = LLM_Generate::MLProvider::DASHSCOPE;
    else if (prov == "qianfan")
      gen_options.provider = LLM_Generate::MLProvider::QIANFAN;
    else if (prov == "deepseek")
      gen_options.provider = LLM_Generate::MLProvider::DEEPSEEK;
    else if (prov == "anthropic")
      gen_options.provider = LLM_Generate::MLProvider::ANTHROPIC;
    // "onnx" or unknown → stays ONNX_LOCAL (default)
  }

  if (std::string v = get_opt("endpoint"); !v.empty()) gen_options.endpoint = v;
  if (std::string v = get_opt("api_key"); !v.empty()) gen_options.api_key = v;
  if (std::string v = get_opt("workspace_id"); !v.empty()) gen_options.workspace_id = v;
  if (std::string v = get_opt("region"); !v.empty()) gen_options.region = v;
  if (std::string v = get_opt("timeout_ms"); !v.empty()) {
    gen_options.http_timeout_ms = static_cast<uint32_t>(std::atoi(v.c_str()));
    gen_options.http_timeout_explicit = true;
  }

  // DeepSeek thinking mode
  if (std::string v = get_opt("deepseek_thinking"); !v.empty()) {
    std::transform(v.begin(), v.end(), v.begin(), ::tolower);
    gen_options.deepseek_thinking = (v == "true" || v == "1");
  }
  if (std::string v = get_opt("reasoning_effort"); !v.empty())
    gen_options.reasoning_effort = v;  // "low"|"medium"|"high"

  // Optional system prompt override (used by Anthropic top-level
  //    'system' field and OpenAI-compatible system message)
  if (std::string v = get_opt("system_prompt"); !v.empty()) gen_options.system_prompt = v;

  /*
    Caller-composed additions to the provider request. See
    GenerationOptions::extra_body: this is how the agent sends a tool
    catalogue without this layer having to model tools.
  */
  if (std::string v = get_opt("extra_body"); !v.empty()) gen_options.extra_body = v;

  if (!gen_options.validate()) {
    my_error(ER_ML_FAIL, MYF(0), "invalid generation options");
    return {};
  }

  // Anthropic-specific default endpoint fallback
  // (DashScope/Qianfan/DeepSeek defaults are resolved inside
  //  OllamaGenerator's resolve_endpoint(); Anthropic is handled here too
  //  for symmetry, but resolve_endpoint() should also cover it.)
  if (gen_options.provider == LLM_Generate::MLProvider::ANTHROPIC &&
      (gen_options.endpoint.empty() || gen_options.endpoint == "http://localhost:11434")) {
    gen_options.endpoint = "https://api.anthropic.com/v1";
  }

  /*
    verbose=1 wraps the answer in a JSON envelope instead of returning the
    bare text:

      {"text":"...","finish_reason":"stop","prompt_tokens":123,
       "completion_tokens":45}

    Opt-in, because ML_GENERATE returns LONGTEXT and every existing caller
    -- nl_sql, ml_generate_table, and whatever users have written -- treats
    that as the answer itself. Changing the return shape unconditionally
    would break all of them for the benefit of one caller.

    The one caller that asks for it is the agent loop, which needs
    finish_reason to tell a finished answer from one cut off at the token
    ceiling. Without it the loop has to infer completion from the absence
    of a tool call, which cannot distinguish the two.
  */
  /*
    verbose=1    envelope with the text, finish_reason and token counts
    verbose=raw  the same, plus the provider's response body verbatim

    Two levels rather than two options: the raw body is only useful to a
    caller that sent something through extra_body, and it costs a second
    copy of the whole answer in the caller's memory, so it should not ride
    along by default.
  */
  const std::string verbose_opt = get_opt("verbose");
  const bool want_raw = (verbose_opt == "raw");
  const bool verbose = want_raw || verbose_opt == "1" || verbose_opt == "true";
  gen_options.want_raw_response = want_raw;

  auto envelope = [&](const LLM_Generate::TextGenerator::Result &r) -> std::string {
    if (!verbose) return r.output;
    rapidjson::StringBuffer buf;
    rapidjson::Writer<rapidjson::StringBuffer> w(buf);
    w.StartObject();
    w.Key("text");
    w.String(r.output.c_str(), static_cast<rapidjson::SizeType>(r.output.size()));
    w.Key("finish_reason");
    w.String(r.finish_reason.c_str(), static_cast<rapidjson::SizeType>(r.finish_reason.size()));
    w.Key("prompt_tokens");
    w.Int64(r.prompt_tokens);
    w.Key("completion_tokens");
    w.Int64(r.completion_tokens);
    // -1 when the provider did not measure a stage; local inference always does.
    w.Key("ttft_ms");
    w.Double(r.ttft_ms);
    w.Key("prefill_ms");
    w.Double(r.prefill_ms);
    w.Key("decode_ms");
    w.Double(r.decode_ms);
    if (want_raw) {
      w.Key("raw");
      w.String(r.raw_response.c_str(), static_cast<rapidjson::SizeType>(r.raw_response.size()));
    }
    w.EndObject();
    return std::string(buf.GetString(), buf.GetSize());
  };

  const bool is_remote = (gen_options.provider != LLM_Generate::MLProvider::ONNX_LOCAL);
  if (is_remote) {
    auto gen = std::make_unique<LLM_Generate::OllamaGenerator>(gen_options);
    if (!gen->Initialized()) {
      // Init-time failure (bad model_id / unresolved endpoint)
      my_error(ER_ML_FAIL, MYF(0), gen->LastError().c_str());
      return {};
    }

    auto result = gen->Generate(text, gen_options.max_tokens);

    // Runtime failure: empty output + non-empty LastError means
    // HttpPost or ParseResponse hit an error (auth failure, rate limit, malformed response, etc.)
    if (result.output.empty() && !gen->LastError().empty()) {
      my_error(ER_ML_FAIL, MYF(0), gen->LastError().c_str());
      return {};
    }

    return envelope(result);
  }

  // Default: local ONNX inference
  auto tg = local_pool().acquire(model_path, token_path, gen_options);
  if (!tg) {
    my_error(ER_ML_FAIL, MYF(0), "Local generator session limit reached");
    return {};
  }
  if (!tg->Initialized()) {
    my_error(ER_ML_FAIL, MYF(0),
             tg->LastError().empty() ? "local model failed to initialize" : tg->LastError().c_str());
    return {};
  }
  auto result = tg->Generate(text, gen_options.max_tokens);
  if (result.finish_reason == "error") {
    my_error(ER_ML_FAIL, MYF(0), tg->LastError().c_str());
    return {};
  }
  return envelope(result);
}

std::string ML_generate_row::pii_task(const std::string &text, const ShannonBase::ML::OPTION_VALUE_T &opt_values,
                                      const std::string &task_str, const std::string &model_path,
                                      const std::string &token_path) {
  std::string result;

  PIIDetector::Options det_opts;
  det_opts.model_id = "multilang-pii-ner-ONNX";  // default
  auto mid_it = opt_values.find("model_id");
  if (mid_it != opt_values.end() && !mid_it->second.empty()) det_opts.model_id = mid_it->second[0];

  auto fmt_it = opt_values.find("output_format");
  if (fmt_it != opt_values.end() && !fmt_it->second.empty()) det_opts.output_format = fmt_it->second[0];

  auto lbl_it = opt_values.find("label_names");
  if (lbl_it != opt_values.end() && !lbl_it->second.empty()) det_opts.label_names = lbl_it->second;

  auto conf_it = opt_values.find("min_confidence");
  if (conf_it != opt_values.end() && !conf_it->second.empty())
    det_opts.min_confidence = static_cast<float>(std::atof(conf_it->second[0].c_str()));

  static const std::vector<std::string> pii_keys = {"PERSON",     "ORGANIZATION",  "LOCATION",    "MISC",
                                                    "EMAIL",      "PHONE_NUMBER",  "CREDIT_CARD", "SSN",
                                                    "IP_ADDRESS", "DATE_OF_BIRTH", "DATETIME",    "STREET_ADDRESS"};
  for (const auto &tname : pii_keys) {
    auto it = opt_values.find("confidence_" + tname);
    if (it != opt_values.end() && !it->second.empty())
      det_opts.type_min_confidence[tname] = static_cast<float>(std::atof(it->second[0].c_str()));
  }

  static std::counting_semaphore<2> pii_sessions(2);
  if (!pii_sessions.try_acquire()) {
    my_error(ER_ML_FAIL, MYF(0), "PII model session limit reached");
    return {};
  }
  struct ReleasePiiSession {
    ~ReleasePiiSession() { pii_sessions.release(); }
  } release_session;
  auto detector = std::make_unique<PIIDetector>(model_path, token_path, det_opts);
  if (!detector->Initialized()) {
    std::string err("PII model failed to initialize: ");
    err.append(det_opts.model_id);
    my_error(ER_ML_FAIL, MYF(0), err.c_str());
    return result;
  }

  if (task_str == "pii_detect") {
    result = detector->Detect(text);
  } else {
    PIIDetector::MaskingOptions mask_opts = parse_masking_options(opt_values);
    result = detector->Mask(text, mask_opts);
  }

  return result;
}

PIIDetector::MaskingOptions ML_generate_row::parse_masking_options(const ShannonBase::ML::OPTION_VALUE_T &opt_values) {
  PIIDetector::MaskingOptions opts;

  auto policy_it = opt_values.find("policy");
  if (policy_it == opt_values.end() || policy_it->second.empty()) {
    opts.policy = PIIDetector::MaskingPolicy::REPLACE_WITH_TYPE;
    return opts;
  }

  std::string policy_str = policy_it->second[0];
  std::transform(policy_str.begin(), policy_str.end(), policy_str.begin(), ::tolower);

  if (policy_str == "replace_with_type")
    opts.policy = PIIDetector::MaskingPolicy::REPLACE_WITH_TYPE;
  else if (policy_str == "replace_with_mask")
    opts.policy = PIIDetector::MaskingPolicy::REPLACE_WITH_MASK;
  else if (policy_str == "hash")
    opts.policy = PIIDetector::MaskingPolicy::HASH;
  else if (policy_str == "preserve_format")
    opts.policy = PIIDetector::MaskingPolicy::PRESERVE_FORMAT;
  else if (policy_str == "custom") {
    opts.policy = PIIDetector::MaskingPolicy::CUSTOM;
    static const std::string prefix = "rules.";
    for (const auto &kv : opt_values) {
      if (kv.first.rfind(prefix, 0) == 0 && !kv.second.empty())
        opts.custom_rules[kv.first.substr(prefix.size())] = kv.second[0];
    }
  } else {
    // Unknown policy — fall back to replace_with_type
    opts.policy = PIIDetector::MaskingPolicy::REPLACE_WITH_TYPE;
  }
  return opts;
}
}  // namespace ML
}  // namespace ShannonBase