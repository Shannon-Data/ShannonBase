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

   The fundmental code for imcs. The chunk is used to store the data which
   transfer from row-based format to column-based format.

   Copyright (c) 2023, 2024, Shannon Data AI and/or its affiliates.

   The fundmental code for imcs.
*/
#include "storage/rapid_engine/imcs/col0stats.h"

#include <limits.h>
#include <algorithm>
#include <cassert>
#include <iostream>
#include <random>
#include <thread>

#include "scope_guard.h"
#include "sql/field.h"                    //Field
#include "sql/field_common_properties.h"  // is_numeric_type

#include "storage/innobase/include/univ.i"

#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/imcs/worker.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Imcs {
void ColumnStatistics::EquiHeightHistogram::build(const std::vector<double> &values) {
  if (values.empty()) return;

  // 1. Sort
  std::vector<double> sorted_values = values;
  std::sort(sorted_values.begin(), sorted_values.end());

  // 2. Calculate bucket size
  size_t total_rows = sorted_values.size();
  if (m_bucket_count == 0) return;  // contract guard: avoid divide-by-zero.

  size_t rows_per_bucket = (total_rows + m_bucket_count - 1) / m_bucket_count;

  // 3. Allocate buckets
  m_buckets.clear();

  for (size_t i = 0; i < total_rows; i += rows_per_bucket) {
    Bucket bucket;

    size_t end = std::min(i + rows_per_bucket, total_rows);

    bucket.lower_bound = sorted_values[i];
    bucket.upper_bound = sorted_values[end - 1];
    bucket.count = end - i;

    // Calculate distinct value count
    std::unordered_set<double> distinct;
    for (size_t j = i; j < end; j++) {
      distinct.insert(sorted_values[j]);
    }

    bucket.distinct_count = distinct.size();

    m_buckets.push_back(bucket);
  }
}

double ColumnStatistics::EquiHeightHistogram::estimate_selectivity(double lower, double upper) const {
  if (m_buckets.empty()) return 0.5;
  // An inverted range matches nothing. Without this the partial-overlap branch
  // below computes a negative overlap and casts it to uint64 (undefined).
  if (lower > upper) return 0.0;

  // double, not uint64: truncating each bucket's share to an integer biases narrow ranges toward zero.
  double estimated_rows{0.0};
  uint64 total_rows{0};

  for (const auto &bucket : m_buckets) {
    total_rows += bucket.count;

    if (bucket.upper_bound < lower || bucket.lower_bound > upper) continue;  // No overlap

    if (bucket.lower_bound >= lower && bucket.upper_bound <= upper) {
      estimated_rows += static_cast<double>(bucket.count);  // Fully contained
      continue;
    }

    // Partial overlap: estimate proportionally
    double bucket_range = bucket.upper_bound - bucket.lower_bound;
    double overlap_range = std::min(bucket.upper_bound, upper) - std::max(bucket.lower_bound, lower);
    if (bucket_range > 0) {
      estimated_rows += static_cast<double>(bucket.count) * std::max(0.0, overlap_range / bucket_range);
    } else if (bucket.lower_bound >= lower && bucket.lower_bound <= upper) {
      estimated_rows += static_cast<double>(bucket.count);  // single-value bucket inside the range
    }
  }

  if (total_rows == 0) return 0.0;

  return estimated_rows / static_cast<double>(total_rows);
}

double ColumnStatistics::EquiHeightHistogram::estimate_equality_selectivity(double value) const {
  uint64 total = get_total_rows();
  if (total == 0) return 0.0;

  // Every bucket containing the value contributes -- returning at the first
  // match, as this used to, is badly wrong for exactly the columns equality
  // predicates are most often written against. Buckets are equi-height, so a
  // low-cardinality column spreads one value across many of them: 256 rows of
  // 4 distinct values over 64 buckets puts each value in ~16 buckets, and
  // stopping at the first reported a sixteenth of the real frequency (a
  // selectivity of 1/64 instead of 1/4).
  double matched_rows{0.0};
  for (const auto &bucket : m_buckets) {
    if (value < bucket.lower_bound || value > bucket.upper_bound || bucket.distinct_count == 0) continue;

    // Constant buckets match all rows; mixed buckets assume uniform distinct values.
    matched_rows += (bucket.lower_bound == bucket.upper_bound)
                        ? static_cast<double>(bucket.count)
                        : static_cast<double>(bucket.count) / bucket.distinct_count;
  }

  return matched_rows / static_cast<double>(total);
}

uint64 ColumnStatistics::EquiHeightHistogram::get_total_rows() const {
  uint64 total{0};
  for (const auto &bucket : m_buckets) {
    total += bucket.count;
  }

  return total;
}

void ColumnStatistics::Quantiles::compute(const std::vector<double> &sorted_values) {
  if (sorted_values.empty()) return;

  size_t n = sorted_values.size();

  for (size_t i = 0; i <= NUM_QUANTILES; i++) {
    double percentile = static_cast<double>(i) / NUM_QUANTILES;
    size_t idx = static_cast<size_t>(percentile * (n - 1));
    values[i] = sorted_values[idx];
  }
}

double ColumnStatistics::Quantiles::get_percentile(double p) const {
  if (p < 0.0) p = 0.0;
  if (p > 1.0) p = 1.0;

  size_t idx = static_cast<size_t>(p * NUM_QUANTILES);
  return values[idx];
}

void ColumnStatistics::HyperLogLog::add(uint64 hash) {
  // 1. Extract register index (low REGISTER_BITS bits)
  size_t idx = hash & ((1 << REGISTER_BITS) - 1);

  // 2. Calculate leading zero count.
  //    REGISTER_BITS low bits were used for the register index, so the
  //    remaining value only has (64 - REGISTER_BITS) meaningful bits.
  //    __builtin_clzll counts from bit 63, so we subtract REGISTER_BITS
  //    to compensate for the guaranteed zero high bits.
  uint64 remaining = hash >> REGISTER_BITS;
  uint8_t leading_zeros = count_leading_zeros(remaining) + 1 - REGISTER_BITS;

  // 3. Update register (take maximum), lock-free. The common case on a large
  //    load is that the register already holds a bigger value, which costs one
  //    relaxed load and nothing else.
  uint8_t current = m_registers[idx].load(std::memory_order_relaxed);
  while (leading_zeros > current) {
    if (m_registers[idx].compare_exchange_weak(current, leading_zeros, std::memory_order_relaxed,
                                               std::memory_order_relaxed)) {
      break;
    }
    // compare_exchange_weak refreshed `current`; re-test the max condition.
  }
}

uint64 ColumnStatistics::HyperLogLog::estimate() const {
  double alpha = 0.7213 / (1.0 + 1.079 / NUM_REGISTERS);

  double sum{0.0};
  int zero_count{0};

  for (size_t i = 0; i < NUM_REGISTERS; i++) {
    const uint8_t reg = m_registers[i].load(std::memory_order_relaxed);
    sum += 1.0 / (1ULL << reg);
    if (reg == 0) {
      zero_count++;
    }
  }

  double estimate = alpha * NUM_REGISTERS * NUM_REGISTERS / sum;

  // Small range correction
  if (estimate <= 2.5 * NUM_REGISTERS && zero_count > 0) {
    estimate = NUM_REGISTERS * std::log(static_cast<double>(NUM_REGISTERS) / zero_count);
  }

  return static_cast<uint64>(estimate);
}

void ColumnStatistics::HyperLogLog::merge(const HyperLogLog &other) {
  if (this == &other) return;

  for (size_t i = 0; i < NUM_REGISTERS; i++) {
    const uint8_t incoming = other.m_registers[i].load(std::memory_order_relaxed);
    uint8_t current = m_registers[i].load(std::memory_order_relaxed);
    while (incoming > current) {
      if (m_registers[i].compare_exchange_weak(current, incoming, std::memory_order_relaxed,
                                               std::memory_order_relaxed)) {
        break;
      }
    }
  }
}

namespace {
/**
 * Cheap thread-local PRNG for reservoir sampling.
 *
 * std::mt19937_64 plus a std::uniform_int_distribution was, measured, the
 * single most expensive part of the per-value statistics path once the locks
 * were gone -- the distribution's rejection loop and the Mersenne twister state
 * update together cost more than every atomic in ColumnStatistics::update()
 * combined. Sampling does not need cryptographic or equidistribution quality,
 * so an xorshift64 is ample.
 */
inline uint64_t sampler_rand() {
  // Seeded per thread so concurrent loaders do not sample in lockstep.
  SHANNON_THREAD_LOCAL uint64_t state = [] {
    uint64_t seed = 0x9E3779B97F4A7C15ULL ^ std::hash<std::thread::id>{}(std::this_thread::get_id());
    return seed ? seed : 0x9E3779B97F4A7C15ULL;  // xorshift must never start at 0
  }();
  state ^= state << 13;
  state ^= state >> 7;
  state ^= state << 17;
  return state;
}

/** Uniform index in [0, bound) without a division or a rejection loop. */
inline uint64_t bounded_rand(uint64_t bound) {
  return static_cast<uint64_t>((static_cast<__uint128_t>(sampler_rand()) * bound) >> 64);
}
}  // namespace

void ColumnStatistics::ReservoirSampler::add(double value) {
  // Classic Algorithm R, but the decision is taken outside the lock. This runs
  // once per column value on the load/DML path, and after the first
  // m_sample_size values the keep probability is m_sample_size/seen -- so on a
  // large table virtually every call ends at the `idx >= m_sample_size` test
  // below, having done one atomic increment and one comparison. Only a value
  // that is actually going into the reservoir pays for the mutex.
  const uint64_t seen = m_seen_count.fetch_add(1, std::memory_order_relaxed) + 1;

  if (seen <= m_sample_size) {
    std::lock_guard<std::mutex> lk(m_mutex);
    // Re-check under the lock: concurrent writers may have filled the
    // reservoir between the increment above and acquiring the mutex.
    if (m_samples.size() < m_sample_size) {
      m_samples.push_back(value);
      return;
    }
    // Fall through to the replacement path with the lock already held.
    const uint64_t idx_full = bounded_rand(seen);
    if (idx_full < m_sample_size && idx_full < m_samples.size()) m_samples[idx_full] = value;
    return;
  }

  const uint64_t idx = bounded_rand(seen);
  if (idx >= m_sample_size) return;  // rejected -- no lock taken

  std::lock_guard<std::mutex> lk(m_mutex);
  if (idx < m_samples.size()) m_samples[idx] = value;
}

ColumnStatistics::ColumnStatistics(uint32_t col_id, const std::string &col_name, enum_field_types col_type)
    : m_column_id(col_id), m_column_name(col_name), m_column_type(col_type) {
  m_last_update = std::chrono::system_clock::now();

  // Initialize HyperLogLog
  m_hll = std::make_unique<HyperLogLog>();

  // Initialize sampler
  m_sampler = std::make_unique<ReservoirSampler>();

  // String type needs string statistics
  if (is_string_type()) {
    m_string_stats = std::make_unique<StringStats>();
  }
}

void ColumnStatistics::update(double value) {
  // No seqlock: row_count/null_count/sum are monotonic accumulators, so a
  // reader that catches them mid-update sees an older-but-valid combination
  // rather than a torn one. snapshot_basic() documents the ordering that makes
  // null_count <= row_count hold. This is the per-value write path; a mutex
  // here cost every loaded cell an uncontended lock/unlock pair.
  m_basic_stats.row_count.fetch_add(1, std::memory_order_relaxed);
  m_basic_stats.sum.fetch_add(value, std::memory_order_relaxed);

  double old_min = m_basic_stats.min_value.load(std::memory_order_relaxed);
  while (value < old_min) {
    if (m_basic_stats.min_value.compare_exchange_weak(old_min, value, std::memory_order_relaxed,
                                                      std::memory_order_relaxed)) {
      break;
    }
  }

  double old_max = m_basic_stats.max_value.load(std::memory_order_relaxed);
  while (value > old_max) {
    if (m_basic_stats.max_value.compare_exchange_weak(old_max, value, std::memory_order_relaxed,
                                                      std::memory_order_relaxed)) {
      break;
    }
  }

  m_sampler->add(value);
  uint64 hash = std::hash<double>{}(value);
  m_hll->add(hash);
}

void ColumnStatistics::update(const std::string &value) {
  const uint64 hash = std::hash<std::string>{}(value);

  m_basic_stats.row_count.fetch_add(1, std::memory_order_relaxed);

  if (m_string_stats) {
    std::lock_guard<std::mutex> lk(m_string_mutex);

    if (value.empty()) {
      m_string_stats->empty_count++;
    }

    // A legitimate empty string must not be mistaken for "uninitialized".
    if (!m_string_stats->has_string_seen || value < m_string_stats->min_string) {
      m_string_stats->min_string = value;
    }

    if (!m_string_stats->has_string_seen || value > m_string_stats->max_string) {
      m_string_stats->max_string = value;
    }

    m_string_stats->has_string_seen = true;

    const size_t len = value.length();
    const uint64 nn_count = ++m_string_stats->string_non_null_count;
    // Average length over non-NULL strings only (SQL semantics).
    m_string_stats->avg_length += (static_cast<double>(len) - m_string_stats->avg_length) / nn_count;
    m_string_stats->max_length = std::max(m_string_stats->max_length, len);
    m_string_stats->min_length = std::min(m_string_stats->min_length, len);

    constexpr size_t kMaxSamples{1024};
    const uint64 seen = ++m_string_stats->sample_seen;
    if (m_string_stats->samples.size() < kMaxSamples) {
      m_string_stats->samples.push_back(value);
    } else {
      uint64 mixed = hash ^ (seen * 0x9e3779b97f4a7c15ULL);
      mixed ^= mixed >> 30;
      mixed *= 0xbf58476d1ce4e5b9ULL;
      mixed ^= mixed >> 27;
      const uint64 slot = mixed % seen;
      if (slot < kMaxSamples) m_string_stats->samples[slot] = value;
    }
  }

  m_hll->add(hash);
}

void ColumnStatistics::update_null() {
  // row_count first, then null_count (release): snapshot_basic() loads null_count
  // (acquire) and then row_count, so any NULL the reader counts has its row
  // already visible -- null_count <= row_count. (The previous order was the
  // reverse and only guaranteed it for the NULL whose row_count the reader had
  // seen, not for concurrent ones; the clamp below was carrying the invariant.)
  m_basic_stats.row_count.fetch_add(1, std::memory_order_relaxed);
  m_basic_stats.null_count.fetch_add(1, std::memory_order_release);
}

ColumnStatistics::BasicStatsSnapshot ColumnStatistics::snapshot_basic() const {
  // Lock-free and wait-free. The counters are monotonic, so the only hazard is
  // reading a pair that never existed at one instant; the read order below
  // rules out the one combination callers actually depend on:
  //
  //   update_null() writes row_count, then null_count (release).
  //   Here we read null_count (acquire), then row_count.
  //
  // Every NULL counted in null_count therefore already has its row_count
  // increment visible, so null_count <= row_count holds. The reverse skew --
  // row_count ahead of null_count -- is harmless: it makes null_fraction
  // momentarily conservative. The clamp stays as a backstop for deserialized
  // images.
  BasicStatsSnapshot s;
  s.null_count = m_basic_stats.null_count.load(std::memory_order_acquire);
  s.row_count = m_basic_stats.row_count.load(std::memory_order_relaxed);
  s.sum = m_basic_stats.sum.load(std::memory_order_relaxed);
  if (s.null_count > s.row_count) s.null_count = s.row_count;
  return s;
}

ColumnStatistics::PlanningSnapshot ColumnStatistics::snapshot_for_costing() const {
  std::shared_lock lock(m_stats_mutex);
  PlanningSnapshot result;
  result.counters = snapshot_basic();
  result.ndv = std::min(m_basic_stats.distinct_count.load(std::memory_order_acquire),
                        result.counters.row_count - result.counters.null_count);
  result.version = m_basic_stats.version.load(std::memory_order_acquire);
  result.minimum = m_basic_stats.min_value.load(std::memory_order_relaxed);
  result.maximum = m_basic_stats.max_value.load(std::memory_order_relaxed);
  if (m_histogram) result.histogram = std::make_shared<EquiHeightHistogram>(*m_histogram);
  return result;
}

ColumnStatistics::PlanningSnapshot ColumnStatistics::planning_snapshot(RpdTable &table, bool background) const {
  // A partition wrapper does not own the per-partition write counters.
  if (dynamic_cast<PartTable *>(&table)) return snapshot_for_costing();

  const auto writes = m_basic_stats.row_count.load(std::memory_order_acquire);
  const auto rows = table.count_total_rows();
  if (rows == writes && writes == m_finalized_rows.load(std::memory_order_acquire)) return snapshot_for_costing();

  {
    std::shared_lock lock(m_stats_mutex);
    if (m_live_snapshot && m_live_writes == writes && m_live_snapshot->counters.row_count == rows)
      return *m_live_snapshot;
  }
  auto publish = [&](PlanningSnapshot result, StringStats *strings = nullptr) -> PlanningSnapshot {
    if (result.counters.row_count != rows || table.count_total_rows() != rows) return {};
    std::unique_lock lock(m_stats_mutex);
    std::unique_lock sample_lock(m_string_mutex, std::defer_lock);
    if (strings) sample_lock.lock();
    if (writes != m_basic_stats.row_count.load(std::memory_order_acquire)) return {};
    result.version = m_basic_stats.version.load(std::memory_order_acquire);
    m_live_snapshot = std::make_shared<PlanningSnapshot>(result);
    // Publish the surviving sample with its NDV. Future inserts must sample
    // against the surviving non-NULL population, including an empty one.
    if (strings) {
      m_string_stats->samples.swap(strings->samples);
      m_string_stats->sample_seen = strings->sample_seen;
    }
    m_live_writes = writes;
    return result;
  };
  // INSERT feeds the HLL and the sample incrementally. UPDATE also feeds
  // them, but neither sketch can subtract an old value or a deleted row.
  if (rows == writes) {
    if (!m_hll) return {};
    auto result = snapshot_for_costing();
    result.ndv = std::min<uint64_t>(m_hll->estimate(), writes - std::min(writes, result.counters.null_count));
    result.histogram.reset();
    const auto samples = m_sampler->snapshot_samples();
    if (samples.size() >= 100) {
      auto histogram = std::make_shared<EquiHeightHistogram>();
      histogram->build(samples);
      result.histogram = std::move(histogram);
    }

    return publish(std::move(result));
  }

  if (m_column_id >= table.meta().fields.size()) return {};
  const auto &field = table.meta().fields[m_column_id];
  if (!field.source_fld || (!is_string_type() && !is_numeric_type(m_column_type) && !is_temporal_type(m_column_type)))
    return {};

  // Never turn optimization into an unbounded table scan. Large dirty
  // columns are rebuilt by the deduplicated maintenance task. Until then,
  // an empty snapshot tells the estimator to use its unknown-statistics path.
  if (!background && table.meta().total_rows.load() > SHANNON_ROWS_IN_CHUNK) {
    if (auto *pool = BkgWorkerPool::try_instance()) pool->schedule_stats_update(&table);
    return {};
  }

  ColumnStatistics fresh(m_column_id, m_column_name, m_column_type);
  std::string scratch;
  std::vector<uchar> unpacked;
  for (const auto &imcu : table.get_imcus()) {
    if (!imcu || !imcu->try_acquire_reader()) return {};
    auto unpin = create_scope_guard([&] { imcu->release_reader(); });
    const auto count = imcu->get_row_count();
    for (size_t start = 0; start < count; start += SHANNON_BATCH_NUM) {
      std::shared_lock lock(imcu->mutation_mutex());
      const CU *cu = imcu->get_cu(m_column_id);
      if (!cu) return {};
      const size_t batch = std::min<size_t>(SHANNON_BATCH_NUM, count - start);
      const size_t width = cu->get_normalized_length();
      const bool packed = cu->is_bitpacked();
      if (packed) {
        unpacked.resize(batch * width);
        if (!cu->decode_packed_range(start, batch, unpacked.data(), width)) return {};
      }

      for (size_t i = 0; i < batch; ++i) {
        const size_t row = start + i;
        if (imcu->is_physically_deleted(row)) continue;

        if (imcu->is_null(m_column_id, row)) {
          fresh.update_null();
          continue;
        }

        const uchar *slot = packed ? unpacked.data() + i * width : cu->get_data_address(row);
        if (!slot) return {};
        if (is_string_type()) {
          const uchar *value{nullptr};
          size_t length{0};
          if (!cu->copy_varlen_cell(slot, scratch, &value, &length)) return {};
          fresh.update(std::string(reinterpret_cast<const char *>(value), length));
        } else {
          fresh.update(Utils::Util::get_field_numeric<double>(field.source_fld, slot, nullptr));
        }
      }
    }
  }

  fresh.finalize();
  return publish(fresh.snapshot_for_costing(), fresh.m_string_stats.get());
}

uint64_t ColumnStatistics::non_null_count() const {
  const BasicStatsSnapshot s = snapshot_basic();
  ut_a(s.null_count <= s.row_count);
  if (s.null_count > s.row_count) return 0;  // corrupted statistics — treat as unavailable

  return s.row_count - s.null_count;
}

bool ColumnStatistics::try_avg(double *result) const {
  ut_a(result != nullptr);
  const BasicStatsSnapshot s = snapshot_basic();
  const uint64_t count = (s.null_count <= s.row_count) ? (s.row_count - s.null_count) : 0;
  if (count == 0) return false;

  *result = s.sum / static_cast<double>(count);
  return true;
}

double ColumnStatistics::avg_or(double fallback) const {
  double result{0.0};
  return try_avg(&result) ? result : fallback;
}

void ColumnStatistics::finalize() {
  const BasicStatsSnapshot s = snapshot_basic();
  const uint64 row_count = s.row_count;
  const uint64 null_count = s.null_count;
  const double sum = s.sum;

  ut_a(null_count <= row_count);
  const uint64 nn_count = (null_count <= row_count) ? (row_count - null_count) : 0;

  if (nn_count > 0) {
    // SQL AVG semantics: SUM(non-null values) / COUNT(non-null values).
    m_basic_stats.avg = sum / static_cast<double>(nn_count);
  } else {
    // No non-NULL rows (or corrupted counters): the average is unavailable.
    m_basic_stats.avg = 0.0;
  }

  if (row_count > 0) {
    m_basic_stats.null_fraction = static_cast<double>(null_count) / static_cast<double>(row_count);
  }

  // Estimate unique value count from HyperLogLog
  const uint64 ndv = m_hll->estimate();
  m_basic_stats.distinct_count = ndv;

  if (row_count > 0) {
    m_basic_stats.cardinality = static_cast<double>(ndv) / static_cast<double>(row_count);
  }

  // Copy samples once, then do the heavy build work without holding
  // m_stats_mutex (histogram/quantile construction can be slow).
  const std::vector<double> samples = m_sampler->snapshot_samples();
  compute_variance(samples);

  if (samples.size() >= 100) {
    auto histogram = std::make_unique<EquiHeightHistogram>(64);
    histogram->build(samples);

    std::vector<double> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    auto quantiles = std::make_unique<Quantiles>();
    quantiles->compute(sorted);

    std::unique_lock<std::shared_mutex> lk(m_stats_mutex);
    m_histogram = std::move(histogram);
    m_quantiles = std::move(quantiles);
  } else {
    // Too few samples to build anything -- which means the ones from the last
    // finalize() must go. Keeping them published a histogram of a distribution
    // this column no longer has, and estimate_range_selectivity() prefers the
    // histogram over every other estimate it could make.
    std::unique_lock<std::shared_mutex> lk(m_stats_mutex);
    m_histogram.reset();
    m_quantiles.reset();
  }

  m_last_update = std::chrono::system_clock::now();
  m_finalized_rows.store(row_count, std::memory_order_release);
  m_basic_stats.version.store(m_version.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_release);
}

double ColumnStatistics::estimate_range_selectivity(double lower, double upper) const {
  if (lower > upper) return 0.0;

  std::shared_lock<std::shared_mutex> lk(m_stats_mutex);
  if (m_histogram) return m_histogram->estimate_selectivity(lower, upper);

  // No numeric histogram is available for string columns. Return a default
  // unknown selectivity instead of using invalid numeric min/max values.
  if (is_string_type()) return 0.5;

  return uniform_range_selectivity(lower, upper, m_basic_stats.min_value.load(std::memory_order_relaxed),
                                   m_basic_stats.max_value.load(std::memory_order_relaxed),
                                   m_basic_stats.distinct_count.load(std::memory_order_relaxed));
}

double ColumnStatistics::uniform_range_selectivity(double lower, double upper, double minimum, double maximum,
                                                   uint64_t ndv) {
  lower = std::max(lower, minimum);
  upper = std::min(upper, maximum);
  if (lower > upper) return 0.0;
  if (minimum == maximum) return 1.0;
  // An inclusive endpoint has the same estimated frequency as equality.
  if (lower == upper) return ndv ? 1.0 / ndv : 0.0;
  return (upper - lower) / (maximum - minimum);
}

double ColumnStatistics::estimate_equality_selectivity(double value) const {
  std::shared_lock<std::shared_mutex> lk(m_stats_mutex);
  if (m_histogram) return m_histogram->estimate_equality_selectivity(value);

  // Fallback: assume uniform distribution
  if (m_basic_stats.distinct_count > 0) return 1.0 / m_basic_stats.distinct_count;

  return 0.1;  // Default 10%
}

double ColumnStatistics::estimate_null_selectivity() const {
  // null_fraction is a plain double set in finalize(); no atomic needed.
  return m_basic_stats.null_fraction;
}

bool ColumnStatistics::estimate_like_literal_selectivity(RpdTable &table, std::string_view literal,
                                                         bool case_insensitive, bool contains,
                                                         double *selectivity) const {
  // A LIKE predicate can be the first statistics request after propagation.
  // Use the normal bounded refresh and fall back while a large rebuild is pending.
  if (table.count_total_rows() != m_basic_stats.row_count.load(std::memory_order_acquire) &&
      !planning_snapshot(table).counters.row_count)
    return false;
  return estimate_like_literal_selectivity(literal, case_insensitive, contains, selectivity);
}

bool ColumnStatistics::estimate_like_prefix_selectivity(std::string_view prefix, bool case_insensitive,
                                                        double *selectivity) const {
  return estimate_like_literal_selectivity(prefix, case_insensitive, false, selectivity);
}

bool ColumnStatistics::estimate_like_literal_selectivity(std::string_view literal, bool case_insensitive, bool contains,
                                                         double *selectivity) const {
  if (!selectivity || literal.empty() || !m_string_stats) return false;

  std::lock_guard<std::mutex> lk(m_string_mutex);
  const auto &samples = m_string_stats->samples;
  if (samples.empty()) return false;

  auto ascii_lower = [](unsigned char c) -> unsigned char {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c - 'A' + 'a') : c;
  };
  const auto equal = [&](unsigned char a, unsigned char b) {
    return case_insensitive ? ascii_lower(a) == ascii_lower(b) : a == b;
  };
  const auto matches = [&](std::string_view value) {
    if (value.size() < literal.size()) return false;
    if (!contains) return std::equal(literal.begin(), literal.end(), value.begin(), equal);
    return std::search(value.begin(), value.end(), literal.begin(), literal.end(), equal) != value.end();
  };

  size_t matched{0};
  for (const auto &sample : samples) {
    if (matches(sample)) ++matched;
  }
  // Laplace smoothing keeps rare/empty buckets from collapsing to zero.
  const double total = static_cast<double>(samples.size());
  *selectivity = (static_cast<double>(matched) + 0.5) / (total + 1.0);
  return true;
}
// ---------------------------------------------------------------------------
// Binary layout (all multi-byte values are native-endian):
//
//  [MAGIC: uint32]              0xC015'7A71
//  [FORMAT_VERSION: uint16]     1
//  [col_id: uint32]
//  [name_len: size_t][name: char × name_len]
//  [col_type: enum_field_types]
//  --- BasicStats ---
//  [row_count: uint64]
//  [null_count: uint64]
//  [sum: double]
//  [min_value: double]
//  [max_value: double]
//  [avg: double]
//  [null_fraction: double]
//  [variance: double]
//  [stddev: double]
//  [distinct_count: uint64]
//  [cardinality: double]
//  --- StringStats (has_string_stats: bool) ---
//  [min_len:size_t][min_str: char × min_len]
//  [max_len:size_t][max_str: char × max_len]
//  [avg_length: double]
//  [min_length: size_t]
//  [max_length: size_t]
//  [empty_count: uint64]
//  --- HyperLogLog (has_hll: bool) ---
//  [registers: uint8_t × NUM_REGISTERS]
//  --- EquiHeightHistogram (has_histogram: bool) ---
//  [bucket_count: size_t]
//  for each bucket:
//    [lower_bound: double][upper_bound: double]
//    [count: uint64][distinct_count: uint64]
//  --- Quantiles (has_quantiles: bool) ---
//  [values: double × (NUM_QUANTILES + 1)]
// ---------------------------------------------------------------------------

static constexpr uint32_t kColStatsMagic{0xC0157A71u};
static constexpr uint16_t kColStatsVersion{1u};

// Upper bounds for sizes read from a stream.  deserialize() used to resize
// buffers straight from the file, so a corrupt or truncated image could request
// an arbitrary allocation; StorageIndex::deserialize() caps these the same way.
static constexpr size_t kMaxStatsString = 1u << 20;  // 1 MiB
static constexpr size_t kMaxHistogramBuckets = 1u << 16;

static bool write_string(std::ostream &out, const std::string &s) {
  const size_t len = s.size();
  out.write(reinterpret_cast<const char *>(&len), sizeof(len));
  if (len > 0) out.write(s.data(), static_cast<std::streamsize>(len));
  return out.good();
}

static bool read_string(std::istream &in, std::string &s) {
  size_t len{0};
  in.read(reinterpret_cast<char *>(&len), sizeof(len));
  if (!in.good()) return false;

  if (len > kMaxStatsString) return false;

  if (len > 0) {
    s.resize(len);
    in.read(&s[0], static_cast<std::streamsize>(len));
  } else {
    s.clear();
  }

  return in.good();
}

using Utils::read_pod;
using Utils::write_pod;

bool ColumnStatistics::serialize(std::ostream &out) const {
  // Header
  if (!write_pod(out, kColStatsMagic)) return false;

  if (!write_pod(out, kColStatsVersion)) return false;

  // Column identity
  if (!write_pod(out, m_column_id)) return false;

  if (!write_string(out, m_column_name)) return false;

  if (!write_pod(out, m_column_type)) return false;

  // BasicStats: row/null/sum come from one snapshot_basic() call (ordered loads, no lock).
  const BasicStatsSnapshot basic = snapshot_basic();
  const uint64 row_count = basic.row_count;
  const uint64 null_count = basic.null_count;
  const double sum = basic.sum;
  const double min_v = m_basic_stats.min_value.load(std::memory_order_acquire);
  const double max_v = m_basic_stats.max_value.load(std::memory_order_acquire);

  if (!write_pod(out, row_count)) return false;

  if (!write_pod(out, null_count)) return false;

  if (!write_pod(out, sum)) return false;

  if (!write_pod(out, min_v)) return false;

  if (!write_pod(out, max_v)) return false;

  const double avg = m_basic_stats.avg.load(std::memory_order_acquire);
  const double null_fraction = m_basic_stats.null_fraction.load(std::memory_order_acquire);
  const double variance = m_basic_stats.variance.load(std::memory_order_acquire);
  const double stddev = m_basic_stats.stddev.load(std::memory_order_acquire);
  const uint64 distinct_cnt = m_basic_stats.distinct_count.load(std::memory_order_acquire);
  const double cardinality = m_basic_stats.cardinality.load(std::memory_order_acquire);

  if (!write_pod(out, avg)) return false;

  if (!write_pod(out, null_fraction)) return false;

  if (!write_pod(out, variance)) return false;

  if (!write_pod(out, stddev)) return false;

  if (!write_pod(out, distinct_cnt)) return false;

  if (!write_pod(out, cardinality)) return false;

  // StringStats
  const bool has_str = (m_string_stats != nullptr);
  if (!write_pod(out, has_str)) return false;

  if (has_str) {
    std::lock_guard<std::mutex> lk(m_string_mutex);
    if (!write_string(out, m_string_stats->min_string)) return false;

    if (!write_string(out, m_string_stats->max_string)) return false;

    if (!write_pod(out, m_string_stats->avg_length)) return false;

    if (!write_pod(out, m_string_stats->min_length)) return false;

    if (!write_pod(out, m_string_stats->max_length)) return false;

    if (!write_pod(out, m_string_stats->empty_count)) return false;
  }

  // HyperLogLog – always present after construction
  const bool has_hll = (m_hll != nullptr);
  if (!write_pod(out, has_hll)) return false;

  if (has_hll) {
    // Registers are atomics now, so read each one and write a plain byte image
    // -- the on-disk format is unchanged. A concurrent add() may land between
    // two register reads; that is benign for HLL, whose registers are
    // independent maxima, and the snapshot only loses a not-yet-applied
    // increment rather than becoming inconsistent.
    std::vector<uint8_t> image(m_hll->m_registers.size());
    for (size_t i = 0; i < image.size(); ++i) image[i] = m_hll->m_registers[i].load(std::memory_order_relaxed);
    out.write(reinterpret_cast<const char *>(image.data()), static_cast<std::streamsize>(image.size()));
    if (!out.good()) return false;
  }

  // EquiHeightHistogram (protected by m_stats_mutex against finalize())
  {
    std::shared_lock<std::shared_mutex> lk(m_stats_mutex);
    const bool has_hist = (m_histogram != nullptr);
    if (!write_pod(out, has_hist)) return false;

    if (has_hist) {
      const auto &buckets = m_histogram->m_buckets;
      const size_t nbuckets = buckets.size();
      if (!write_pod(out, nbuckets)) return false;

      for (const auto &b : buckets) {
        if (!write_pod(out, b.lower_bound)) return false;

        if (!write_pod(out, b.upper_bound)) return false;

        if (!write_pod(out, b.count)) return false;

        if (!write_pod(out, b.distinct_count)) return false;
      }
    }

    // Quantiles
    const bool has_quant = (m_quantiles != nullptr);
    if (!write_pod(out, has_quant)) return false;

    if (has_quant) {
      // values[] is double[NUM_QUANTILES + 1]
      out.write(reinterpret_cast<const char *>(m_quantiles->values),
                static_cast<std::streamsize>(sizeof(m_quantiles->values)));
      if (!out.good()) return false;
    }
  }

  return out.good();
}

bool ColumnStatistics::deserialize(std::istream &in) {
  // Verify magic and format version before touching any state.
  uint32_t magic{0};
  uint16_t version{0};
  if (!read_pod(in, magic) || magic != kColStatsMagic) return false;

  if (!read_pod(in, version) || version != kColStatsVersion) return false;

  // Column identity
  if (!read_pod(in, m_column_id)) return false;

  if (!read_string(in, m_column_name)) return false;

  if (!read_pod(in, m_column_type)) return false;

  // BasicStats
  uint64 row_count{0}, null_count{0}, distinct_count{0};
  double sum{0}, min_v{0}, max_v{0};
  double avg{0}, null_fraction{0}, variance{0}, stddev{0}, cardinality{0};

  if (!read_pod(in, row_count)) return false;

  if (!read_pod(in, null_count)) return false;

  if (!read_pod(in, sum)) return false;

  if (!read_pod(in, min_v)) return false;

  if (!read_pod(in, max_v)) return false;

  if (!read_pod(in, avg)) return false;

  if (!read_pod(in, null_fraction)) return false;

  if (!read_pod(in, variance)) return false;

  if (!read_pod(in, stddev)) return false;

  if (!read_pod(in, distinct_count)) return false;

  if (!read_pod(in, cardinality)) return false;

  m_basic_stats.row_count.store(row_count, std::memory_order_release);
  m_basic_stats.null_count.store(null_count, std::memory_order_release);
  m_basic_stats.sum.store(sum, std::memory_order_release);
  m_basic_stats.min_value.store(min_v, std::memory_order_release);
  m_basic_stats.max_value.store(max_v, std::memory_order_release);
  m_basic_stats.avg.store(avg, std::memory_order_release);
  m_basic_stats.null_fraction.store(null_fraction, std::memory_order_release);
  m_basic_stats.variance.store(variance, std::memory_order_release);
  m_basic_stats.stddev.store(stddev, std::memory_order_release);
  m_basic_stats.distinct_count.store(distinct_count, std::memory_order_release);
  m_basic_stats.cardinality.store(cardinality, std::memory_order_release);

  // StringStats
  bool has_str{false};
  if (!read_pod(in, has_str)) return false;

  if (has_str) {
    m_string_stats = std::make_unique<StringStats>();
    std::lock_guard<std::mutex> lk(m_string_mutex);
    if (!read_string(in, m_string_stats->min_string)) return false;

    if (!read_string(in, m_string_stats->max_string)) return false;

    if (!read_pod(in, m_string_stats->avg_length)) return false;

    if (!read_pod(in, m_string_stats->min_length)) return false;

    if (!read_pod(in, m_string_stats->max_length)) return false;

    if (!read_pod(in, m_string_stats->empty_count)) return false;

    // These two runtime fields are derivable from the persisted basic counts
    // and therefore do not require a format bump.  Leaving them at their
    // constructor defaults would make the first post-recovery string update
    // overwrite restored min/max and restart the average denominator at 1.
    const uint64 non_null = (row_count >= null_count) ? (row_count - null_count) : 0;
    m_string_stats->string_non_null_count = non_null;
    m_string_stats->has_string_seen = (non_null != 0);
  } else {
    m_string_stats.reset();
  }

  // HyperLogLog
  bool has_hll{false};
  if (!read_pod(in, has_hll)) return false;

  if (has_hll) {
    m_hll = std::make_unique<HyperLogLog>();
    std::vector<uint8_t> image(m_hll->m_registers.size());
    in.read(reinterpret_cast<char *>(image.data()), static_cast<std::streamsize>(image.size()));
    if (!in.good()) return false;

    for (size_t i = 0; i < image.size(); ++i) m_hll->m_registers[i].store(image[i], std::memory_order_relaxed);
  } else {
    m_hll.reset();
  }

  // EquiHeightHistogram
  bool has_hist{false};
  if (!read_pod(in, has_hist)) return false;

  if (has_hist) {
    size_t nbuckets{0};
    if (!read_pod(in, nbuckets)) return false;

    if (nbuckets > kMaxHistogramBuckets) return false;

    m_histogram = std::make_unique<EquiHeightHistogram>(nbuckets);
    m_histogram->m_buckets.resize(nbuckets);
    for (auto &b : m_histogram->m_buckets) {
      if (!read_pod(in, b.lower_bound)) return false;

      if (!read_pod(in, b.upper_bound)) return false;

      if (!read_pod(in, b.count)) return false;

      if (!read_pod(in, b.distinct_count)) return false;
    }
  } else {
    m_histogram.reset();
  }

  // Quantiles
  bool has_quant{false};
  if (!read_pod(in, has_quant)) return false;

  if (has_quant) {
    m_quantiles = std::make_unique<Quantiles>();
    in.read(reinterpret_cast<char *>(m_quantiles->values), static_cast<std::streamsize>(sizeof(m_quantiles->values)));
    if (!in.good()) return false;
  } else {
    m_quantiles.reset();
  }

  m_last_update = std::chrono::system_clock::now();
  m_finalized_rows.store(row_count, std::memory_order_release);
  return in.good();
}

void ColumnStatistics::dump(std::ostream &out) const {
  const uint64 row_count = m_basic_stats.row_count.load(std::memory_order_acquire);
  const uint64 null_count = m_basic_stats.null_count.load(std::memory_order_acquire);
  const double min_v = m_basic_stats.min_value.load(std::memory_order_acquire);
  const double max_v = m_basic_stats.max_value.load(std::memory_order_acquire);

  out << "Column Statistics for '" << m_column_name << "' (ID: " << m_column_id << "):\n";
  out << "  Type: " << static_cast<int>(m_column_type) << "\n";
  out << "  Row Count: " << row_count << "\n";
  out << "  NULL Count: " << null_count << " (" << (m_basic_stats.null_fraction * 100.0) << "%)\n";
  out << "  Distinct Count: " << m_basic_stats.distinct_count << " (Cardinality: " << m_basic_stats.cardinality
      << ")\n";
  out << "  Min: " << min_v << "\n";
  out << "  Max: " << max_v << "\n";
  out << "  Avg: " << m_basic_stats.avg << "\n";
  out << "  StdDev: " << m_basic_stats.stddev << "\n";

  if (m_string_stats) {
    std::lock_guard<std::mutex> lk(m_string_mutex);
    out << "  String Stats:\n";
    out << "    Min String: " << m_string_stats->min_string << "\n";
    out << "    Max String: " << m_string_stats->max_string << "\n";
    out << "    Avg Length: " << m_string_stats->avg_length << "\n";
    out << "    Empty Count: " << m_string_stats->empty_count << "\n";
  }

  {
    std::shared_lock<std::shared_mutex> lk(m_stats_mutex);
    if (m_histogram) {
      out << "  Histogram: " << m_histogram->get_bucket_count() << " buckets\n";
    }
  }
}

void ColumnStatistics::compute_variance(const std::vector<double> &samples) {
  if (samples.size() < 2) {
    // Same reasoning as the histogram below: a variance left over from an
    // earlier, larger sample describes data that is no longer there.
    m_basic_stats.variance = 0.0;
    m_basic_stats.stddev = 0.0;
    return;
  }

  double mean = m_basic_stats.avg;
  double sum_sq_diff{0.0};

  for (double value : samples) {
    double diff = value - mean;
    sum_sq_diff += diff * diff;
  }

  m_basic_stats.variance = sum_sq_diff / (samples.size() - 1);
  m_basic_stats.stddev = std::sqrt(m_basic_stats.variance);
}

bool ColumnStatistics::is_string_type() const {
  return m_column_type == MYSQL_TYPE_VARCHAR || m_column_type == MYSQL_TYPE_STRING ||
         m_column_type == MYSQL_TYPE_VAR_STRING || m_column_type == MYSQL_TYPE_BLOB ||
         m_column_type == MYSQL_TYPE_TINY_BLOB || m_column_type == MYSQL_TYPE_MEDIUM_BLOB ||
         m_column_type == MYSQL_TYPE_LONG_BLOB;
}
}  // namespace Imcs
}  // namespace ShannonBase
