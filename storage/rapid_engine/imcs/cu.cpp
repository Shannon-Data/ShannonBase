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

   Copyright (c) 2023 - 2026, Shannon Data AI and/or its affiliates.

   The fundmental code for imcs.
*/
#include "storage/rapid_engine/imcs/cu.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/populate/log_binlog_parser.h"
#include "storage/rapid_engine/populate/log_commons.h"

#include <limits.h>
#include <array>
#include <atomic>  // std::atomic_ref, used by publish_slot()
#include <cstring>
#include <random>
#include <sstream>

#include "sql/field.h"
#include "sql/field_common_properties.h"

#include "storage/rapid_engine/imcs/imcu.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/trx/transaction.h"
#include "storage/rapid_engine/utils/crc.h"
#include "storage/rapid_engine/utils/utils.h"

/*
   1. Compression (compress / decompress)
      m_data is pool-allocated for `capacity × normalized_length` bytes (the
      worst-case / uncompressed size).  Compressed data is always ≤ the
      original, so writing it back into the same buffer is safe.

      Algorithm selection:
        • LZ4  – tried first (lowest latency, good ratio for sorted/numeric data).
        • ZSTD – used instead when CU has SORTED encoding or ZSTD compression_level,
                 or when LZ4 fails to achieve the 10 % savings threshold.
        • If neither meets the threshold the CU is left uncompressed.

      Concurrent reads that arrive while the CU is compressed transparently
      decompress the whole block (write-through into m_data) before returning
      the requested value.  The operation is idempotent and protected by
      m_data_mutex.

   2. Serialization (serialize / deserialize)
      • Full binary snapshot with a CRC-32C trailer.
      • Endianness: host (little-endian on all supported x86/ARM targets).
      • Decoded dictionary strings retain their IDs and are re-encoded on load.
      • Generic version chains are flattened newest-first and restored in
        reverse order. Native committed checkpoints omit those version chains.
      • CRC-32C covers every byte written before the checksum itself.
        deserialize() verifies this before modifying any in-memory state.
*/
namespace ShannonBase {
namespace Imcs {
namespace {
/**
 * Zero-initialised scratch for one slot image, on the stack for the widths
 * that matter.  update() is on the change-propagation apply path and runs once
 * per updated cell, so a std::vector here would add a malloc/free pair per row
 * -- and a CU slot is 4 to 16 bytes for every numeric, temporal, dictionary
 * and varlen-reference column.
 */
class SlotStage {
 public:
  explicit SlotStage(size_t len) {
    if (len > sizeof(m_inline)) {
      m_heap.assign(len, 0);
      m_ptr = m_heap.data();
    } else {
      std::memset(m_inline, 0, len);
      m_ptr = m_inline;
    }
  }

  uchar *data() { return m_ptr; }

 private:
  uchar m_inline[64];
  std::vector<uchar> m_heap;
  uchar *m_ptr{nullptr};
};

/** Whether a column's cells are numbers the zone map / tier-2 statistics can read as double. */
template <typename FieldDesc>
bool stats_value_is_numeric(const FieldDesc &fd) {
  return is_numeric_type(fd.type) || is_temporal_type(fd.type) ||
         (fd.src_field && (fd.real_type() == MYSQL_TYPE_ENUM || fd.real_type() == MYSQL_TYPE_SET));
}

// ---- Fixed-width integer slots, the only shape BITPACK re-encodes ----
// A slot is the little-endian field image get_field_numeric() decodes, so the
// conversions below are byte-order fixes, not arithmetic. Signedness does not
// matter: the packed code is value - bias, and both sign-extending reads of the
// same image wrap to the same code, so a round trip reproduces the exact bits.

bool bitpackable_type(enum_field_types type) {
  switch (type) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG:
      return true;
    default:
      return false;
  }
}

bool bitpackable_slot_width(size_t width) { return width == 1 || width == 2 || width == 3 || width == 4 || width == 8; }

uint64_t slot_bits(const uchar *slot, size_t width) {
  uint64_t bits{0};
  for (size_t i = 0; i < width; ++i) bits |= static_cast<uint64_t>(slot[i]) << (8 * i);
  return bits;
}

void bits_to_slot(uint64_t bits, uchar *slot, size_t width) {
  for (size_t i = 0; i < width; ++i) slot[i] = static_cast<uchar>(bits >> (8 * i));
}

int64_t slot_value(const uchar *slot, size_t width) {
  const unsigned shift = static_cast<unsigned>(64 - width * 8);
  return static_cast<int64_t>(slot_bits(slot, width) << shift) >> shift;
}
}  // namespace

//  CRC-accumulating ostream wrapper used during serialize()
// We cannot use a real stream transformer easily in vanilla C++, so we buffer
// a running CRC alongside each write via a thin helper.
struct CrcStream {
  std::ostream &out;
  uint32_t crc{0};
  size_t bytes_written{0};

  explicit CrcStream(std::ostream &s) : out(s) {}

  void write(const void *data, size_t n) {
    if (n == 0) return;

    out.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(n));
    crc = Utils::crc32c_compute(data, n, crc);
    bytes_written += n;
  }

  template <typename T>
  void write_pod(const T &v) {
    write(&v, sizeof(T));
  }
};

// Dual-purpose stream reader that also accumulates a CRC.
struct CrcIStream {
  std::istream &in;
  uint32_t crc{0};

  explicit CrcIStream(std::istream &s) : in(s) {}

  bool read(void *buf, size_t n) {
    if (!in.read(reinterpret_cast<char *>(buf), static_cast<std::streamsize>(n))) return false;

    crc = Utils::crc32c_compute(buf, n, crc);
    return true;
  }

  template <typename T>
  bool read_pod(T &v) {
    return read(&v, sizeof(T));
  }
};

CU::CU(Imcu *owner, const FieldMetadata &field_meta, uint32 col_idx, size_t capacity,
       std::shared_ptr<ShannonBase::Utils::MemoryPool> mem_pool)
    : m_memory_pool(mem_pool) {
  m_header.owner_imcu = owner;
  m_header.column_id = col_idx;
  m_header.field_desc = {.src_field = field_meta.source_fld,
                         .type = field_meta.type,
                         .storage_type = field_meta.source_fld ? field_meta.source_fld->real_type() : field_meta.type,
                         .nullable = field_meta.nullable,
                         .pack_length = field_meta.pack_length,
                         .normalized_length = field_meta.normalized_length,
                         .charset = field_meta.charset,
                         .encoding = field_meta.encoding,
                         .compression_level = field_meta.compression_level,
                         .dictionary = field_meta.dictionary};

  // Created before the allocation that can fail: every reader dereferences
  // m_version_manager unconditionally, so a CU whose constructor bailed out must
  // still have one. A CU with m_data == nullptr is "failed"; its accessors
  // return nullptr / not-found instead of touching the buffer.
  m_version_manager = std::make_unique<ColumnVersionManager>();

  auto total_capacity = capacity * m_header.field_desc.normalized_length;
  if (total_capacity < 64 * 1024) total_capacity = 64 * 1024;  // see the ref: MemoryPool::allocate_auto
  uchar *raw_ptr = static_cast<uchar *>(m_memory_pool->allocate_auto(total_capacity));
  if (!raw_ptr) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "CU memory allocation failed");
    return;
  }

  // Pool blocks can contain slot images from a previous CU. An unwritten
  // varlen slot must not retire such a stale reference in the new pool.
  std::memset(raw_ptr, 0, total_capacity);
  m_data = std::unique_ptr<uchar[], PoolDeleter>(raw_ptr, PoolDeleter(m_memory_pool, total_capacity));
  m_data_capacity.store(total_capacity, std::memory_order_relaxed);

  if (needs_varlen_pool()) {
    m_varlen_pool = std::make_unique<VarlenDataPool>(/*initial_size=*/256 * 1024, m_memory_pool);
  }
}

void CU::ColumnVersionManager::untrack_version_locked(Column_Version *version) {
  if (version == nullptr || version->scn != 0) return;

  auto it = m_active_versions.find(version->txn_id);
  if (it == m_active_versions.end()) return;

  auto &refs = it->second;
  // Swap-with-last using the index the node recorded when it was tracked.
  // This used to be a remove_if over the whole vector, called once per rolled
  // back row, which made rolling back a transaction that touched n rows of one
  // column O(n^2).
  //
  // Order is not preserved, and does not need to be: the only consumer is
  // CU::rollback_transaction(), which snapshots active_rows() up front and then
  // pops one head per entry. Entries for the same row are interchangeable
  // (each pop takes whatever head is current), and entries for different rows
  // are independent, so only the multiset matters.
  const size_t idx = version->active_idx;
  if (idx >= refs.size() || refs[idx].version != version) return;

  refs[idx] = refs.back();
  if (refs[idx].version != nullptr) refs[idx].version->active_idx = idx;
  refs.pop_back();
  if (refs.empty()) m_active_versions.erase(it);
}

void CU::ColumnVersionManager::create_version(row_id_t local_row_id, Transaction::ID txn_id, uint64_t scn,
                                              const uchar *old_value, size_t len, const uchar *old_slot,
                                              size_t slot_len, VarlenDataPool *retained_pool, bool owns_varlen_ref) {
  VersionedRowsLock guard(this);

  auto new_version = std::make_unique<Column_Version>();
  new_version->txn_id = txn_id;
  new_version->scn = scn;
  new_version->timestamp = std::chrono::system_clock::now();
  new_version->value_length = len;
  new_version->retained_pool = retained_pool;
  new_version->owns_varlen_ref = owns_varlen_ref;

  if (len != UNIV_SQL_NULL && old_value != nullptr && len > 0) {
    new_version->old_value = std::make_unique<uchar[]>(len);
    std::memcpy(new_version->old_value.get(), old_value, len);
  }

  if (old_slot != nullptr && slot_len > 0) {
    new_version->old_slot.assign(old_slot, old_slot + slot_len);
  }

  Column_Version *version_ptr = new_version.get();
  auto it = m_versions.find(local_row_id);
  if (it != m_versions.end()) {
    new_version->prev = std::move(it->second);
    it->second = std::move(new_version);
  } else {
    m_versions[local_row_id] = std::move(new_version);
  }

  if (scn == 0) {
    auto &refs = m_active_versions[txn_id];
    version_ptr->active_idx = refs.size();
    refs.push_back({local_row_id, version_ptr});
  }
}

bool CU::ColumnVersionManager::pop_head(row_id_t local_row_id, std::unique_ptr<Column_Version> &out,
                                        Transaction::ID expected_txn_id) {
  VersionedRowsLock guard(this);
  auto it = m_versions.find(local_row_id);
  if (it == m_versions.end() || !it->second) return false;

  if (expected_txn_id != Transaction::MAX_ID && it->second->txn_id != expected_txn_id) return false;

  out = std::move(it->second);
  untrack_version_locked(out.get());
  it->second = std::move(out->prev);
  if (!it->second) m_versions.erase(it);
  return true;
}

void CU::ColumnVersionManager::commit_transaction(Transaction::ID txn_id, uint64_t commit_scn) {
  std::unique_lock lock(m_mutex);
  auto it = m_active_versions.find(txn_id);
  if (it == m_active_versions.end()) return;

  for (const ActiveVersionRef &ref : it->second) {
    if (ref.version == nullptr) continue;
    // A pointer is tracked only while the node is ACTIVE.  A per-operation
    // rollback removes it before destruction, so every remaining pointer is
    // stable under this mutex.
    ref.version->scn = commit_scn;
  }

  m_active_versions.erase(it);
}

std::vector<row_id_t> CU::ColumnVersionManager::active_rows(Transaction::ID txn_id) const {
  std::shared_lock lock(m_mutex);
  std::vector<row_id_t> rows;
  auto it = m_active_versions.find(txn_id);
  if (it == m_active_versions.end()) return rows;

  rows.reserve(it->second.size());
  for (const ActiveVersionRef &ref : it->second) rows.push_back(ref.row_id);
  return rows;
}

bool CU::ColumnVersionManager::get_before_image_for_snapshot(row_id_t local_row_id, Transaction::ID reader_txn_id,
                                                             uint64_t reader_scn, Transaction *reader_trx,
                                                             const char *table_name, BeforeImage &out) const {
  out = BeforeImage{};

  // No column in this CU has an update history -- nothing to reconstruct.
  // Checked before the shared lock because scans call this once per row per
  // projected column, and on a loaded read-only table it always misses.
  if (!has_any_version()) return false;

  std::shared_lock lock(m_mutex);
  auto it = m_versions.find(local_row_id);
  if (it == m_versions.end() || !it->second) return false;

  const bool sql_reader = reader_trx != nullptr;
  const bool use_primary_read_view = sql_reader && table_name != nullptr && reader_trx->has_snapshot();

  for (const Column_Version *version = it->second.get(); version != nullptr; version = version->prev.get()) {
    bool creator_visible{false};

    // InnoDB does not allocate a real trx id for a read-only transaction. Never
    // let the reserved id 0 turn system/load versions into fake "own writes".
    if (reader_txn_id != 0 && version->txn_id == reader_txn_id) {
      creator_visible = true;  // read-your-writes
    } else if (sql_reader) {
      // The primary InnoDB ReadView remains authoritative even while Rapid's
      // asynchronous outcome callback has not yet changed scn==0 (ACTIVE) to
      // the physical commit SCN. If InnoDB already committed before this
      // ReadView was opened, changes_visible() returns true and the current
      // value is correct; if the writer is still active, it returns false and
      // this before-image is applied.
      creator_visible =
          (version->txn_id == 0
               ? (Populate::configured_change_propagation_mode.load() != Populate::CopyInfoMode::COMMITTED_BINLOG ||
                  version->scn <= reader_scn)
               : (use_primary_read_view && reader_trx->changes_visible(version->txn_id, table_name)));
    } else if (version->scn == 0) {
      creator_visible = false;  // non-SQL caller cannot infer an ACTIVE outcome
    } else {
      // Rapid-internal/recovery time-travel callers intentionally use the
      // physical publication SCN; this is not SQL transaction visibility.
      creator_visible = version->scn <= reader_scn;
    }

    if (creator_visible) break;

    // This update is invisible, so reconstruct the state immediately before it
    // and continue. If an older update is also invisible, its before-image will
    // replace this one on the next iteration.
    out.found = true;
    out.is_null = version->value_length == UNIV_SQL_NULL;
    out.logical_length = out.is_null ? 0 : version->value_length;
    out.slot = version->old_slot;
    out.logical_value.clear();
    if (!out.is_null && version->old_value != nullptr && version->value_length > 0) {
      out.logical_value.assign(version->old_value.get(), version->old_value.get() + version->value_length);
    }
  }

  return out.found;
}

bool CU::ColumnVersionManager::has_version_in_range(row_id_t start_row, size_t count) const {
  if (count == 0 || !has_any_version()) return false;

  std::shared_lock lock(m_mutex);
  for (size_t i = 0; i < count; ++i) {
    if (m_versions.find(static_cast<row_id_t>(start_row + i)) != m_versions.end()) return true;
  }

  return false;
}

bool CU::ColumnVersionManager::get_value_at_scn(row_id_t local_row_id, uint64_t target_scn, uchar *buffer, size_t &len,
                                                Transaction::ID reader_txn_id) const {
  BeforeImage image;
  if (!get_before_image_for_snapshot(local_row_id, reader_txn_id, target_scn, nullptr, nullptr, image)) return false;

  if (image.is_null) {
    len = UNIV_SQL_NULL;
    return true;
  }

  len = image.logical_length;
  if (buffer != nullptr && !image.logical_value.empty())
    std::memcpy(buffer, image.logical_value.data(), image.logical_value.size());
  return true;
}

size_t CU::ColumnVersionManager::purge(uint64_t min_active_scn, size_t limit, uint64_t source_trx_limit) {
  size_t purged{0};
  VersionedRowsLock guard(this);

  for (auto it = m_versions.begin(); it != m_versions.end() && purged < limit;) {
    auto &head_ptr = it->second;
    std::unique_ptr<Column_Version> *current_owner = &head_ptr;
    Column_Version *current = current_owner->get();

    while (current != nullptr) {
      // ACTIVE versions must never be purged. Committed versions become
      // reclaimable only when every writer/snapshot retention fence is newer.
      if (purged < limit && current->reclaimable(min_active_scn, source_trx_limit)) {
        auto obsolete = std::move(*current_owner);
        *current_owner = std::move(obsolete->prev);
        current = current_owner->get();
        ++purged;
      } else {
        current_owner = &current->prev;
        current = current_owner->get();
      }
    }

    it = (!head_ptr) ? m_versions.erase(it) : ++it;
  }

  return purged;
}

std::vector<CU::ColumnVersionManager::VersionEntry> CU::ColumnVersionManager::snapshot() const {
  std::shared_lock lock(m_mutex);
  std::vector<VersionEntry> result;
  result.reserve(m_versions.size());

  for (const auto &[rid, head] : m_versions) {
    // Walk the entire chain and flatten it (newest -> oldest).
    for (const Column_Version *cur = head.get(); cur != nullptr; cur = cur->prev.get()) {
      VersionEntry e;
      e.row_id = rid;
      e.txn_id = cur->txn_id;
      e.scn = cur->scn;
      e.value_length = cur->value_length;
      if (cur->value_length != UNIV_SQL_NULL && cur->old_value) {
        e.value_data.assign(cur->old_value.get(), cur->old_value.get() + cur->value_length);
      }

      result.push_back(std::move(e));
    }
  }

  return result;
}

const uchar *CU::get_data_address(row_id_t local_row_id) const {
  if (!m_data) return nullptr;  // constructor allocation failed

  auto cap = m_header.owner_imcu ? m_header.owner_imcu->get_capacity() : 0u;
  if (local_row_id >= cap) return nullptr;

  return m_data.get() + local_row_id * m_header.field_desc.normalized_length;
}

size_t CU::get_data_size() const {
  auto rows = m_header.owner_imcu ? m_header.owner_imcu->get_row_count() : 0u;
  return rows * m_header.field_desc.normalized_length;
}

VarlenDataPool::VarlenReadGuard CU::resolve_data(row_id_t local_row_id) const {
  // Inline slots (including dictionary IDs) need no logical length lookup.
  // In particular, do not lock the dictionary just to discard its length.
  // Pool-backed values still require the guard returned by the full resolver.
  if (!m_varlen_pool) return VarlenDataPool::VarlenReadGuard(get_data_address(local_row_id));

  size_t ignored{0};
  return resolve_data(local_row_id, ignored);
}

VarlenDataPool::VarlenReadGuard CU::resolve_data(row_id_t local_row_id, size_t &out_logical_length) const {
  out_logical_length = 0;

  if (!m_data) return {};
  auto cap = m_header.owner_imcu ? m_header.owner_imcu->get_capacity() : 0u;
  if (local_row_id >= cap) return {};

  const uchar *slot = m_data.get() + local_row_id * m_header.field_desc.normalized_length;
  if (!m_varlen_pool) {  // no pool → data is inline
    out_logical_length = logical_length_of_inline_slot(slot);
    return VarlenDataPool::VarlenReadGuard(slot);
  }

  // One read of the slot feeds both the payload and the length: a second read
  // could land on the other side of a concurrent publish_slot() and pair this
  // pointer with the other image's length.
  VarlenDataPool::VarlenReference ref{};
  std::memcpy(&ref, slot, std::min(sizeof(ref), m_header.field_desc.normalized_length));
  out_logical_length = static_cast<size_t>(ref.length);

  if (ref.is_inline()) {
    const uchar *inline_data = slot + sizeof(VarlenDataPool::VarlenReference);
    return VarlenDataPool::VarlenReadGuard(
        (m_header.field_desc.normalized_length > sizeof(VarlenDataPool::VarlenReference)) ? inline_data : nullptr);
  }

  return m_varlen_pool->get_data_ptr(ref);
}

size_t CU::logical_length_of_inline_slot(const uchar *slot) const {
  if (uses_dictionary_encoding()) {
    uint32 dict_id{0};
    std::memcpy(&dict_id, slot, sizeof(dict_id));
    // length_of(), not get().size(): resolve_data() calls this for every cell
    // of a dictionary-encoded column, and its one-argument overload then throws
    // the length away. Decoding the value to measure it cost a lock and a heap
    // string per cell.
    return m_header.field_desc.dictionary->length_of(dict_id);
  }

  return m_header.field_desc.normalized_length;
}

VarlenDataPool::VarlenReadGuard CU::resolve_data(const VarlenDataPool::VarlenReference &ref) const {
  if (!m_varlen_pool || ref.is_inline()) return {};
  return m_varlen_pool->get_data_ptr(ref);
}

bool CU::copy_varlen_cell(const uchar *slot, std::string &scratch, const uchar **data, size_t *length) const {
  if (!slot || !data || !length) return false;

  if (auto *dict = dictionary();
      dict && real_type() != MYSQL_TYPE_ENUM && real_type() != MYSQL_TYPE_SET && !is_blob_like()) {
    uint32 dict_id{0};
    std::memcpy(&dict_id, slot, sizeof(dict_id));
    const std::string_view view = dict->get_view(dict_id);
    if (view.data() != nullptr) {
      *data = reinterpret_cast<const uchar *>(view.data());
      *length = view.size();
      return true;
    }

    scratch = dict->get(dict_id);
    *data = reinterpret_cast<const uchar *>(scratch.data());
    *length = scratch.size();
    return true;
  }

  const size_t width = m_header.field_desc.normalized_length;
  if (!m_varlen_pool) {
    *data = slot;
    *length = width;
    return true;
  }

  VarlenDataPool::VarlenReference ref{};
  std::memcpy(&ref, slot, std::min(sizeof(ref), width));
  if (ref.length == 0) {
    static const uchar kEmpty{0};
    *data = &kEmpty;
    *length = 0;
    return true;
  }

  if (ref.is_inline()) {
    if (width <= sizeof(ref) || ref.length > width - sizeof(ref)) return false;

    *data = slot + sizeof(ref);
    *length = ref.length;
    return true;
  }

  if (!ref.is_pool()) return false;

  scratch.resize(ref.length);
  size_t copied{0};
  if (!m_varlen_pool->copy_data(ref, scratch.data(), scratch.size(), copied) || copied != ref.length) return false;

  *data = reinterpret_cast<const uchar *>(scratch.data());
  *length = copied;
  return true;
}

size_t CU::get_logical_length(row_id_t local_row_id) const {
  if (!m_data) return 0;

  auto cap = m_header.owner_imcu ? m_header.owner_imcu->get_capacity() : 0u;
  if (local_row_id >= cap) return 0;

  // No m_data_mutex here.  This used to take it in shared mode, which deadlocked
  // against DML: the varlen read path calls this while holding the guard
  // returned by resolve_data(), i.e. while holding the varlen pool's lock in
  // shared mode, whereas CU::write()/update() hold m_data_mutex exclusively and
  // then take the pool lock exclusively to retire the replaced reference. The
  // two orders are the inverse of each other and neither side times out.
  //
  // The caller holds the owning IMCU mutation lock while reading this slot.
  // Slot publication alone does not synchronize plain loads or memcpy.
  const uchar *slot = m_data.get() + local_row_id * m_header.field_desc.normalized_length;
  if (m_varlen_pool) {
    VarlenDataPool::VarlenReference ref{};
    std::memcpy(&ref, slot, std::min(sizeof(ref), m_header.field_desc.normalized_length));
    return static_cast<size_t>(ref.length);
  }

  return logical_length_of_inline_slot(slot);
}

uint8_t CU::pack(size_t row_count) {
  if (m_header.field_desc.encoding != Compress::ENCODING_TYPE::BITPACK) return 0;

  if (!m_data || m_varlen_pool || uses_dictionary_encoding()) return 0;

  if (!bitpackable_type(m_header.field_desc.type)) return 0;

  const size_t width = m_header.field_desc.normalized_length;
  if (!bitpackable_slot_width(width)) return 0;

  std::lock_guard lock(m_data_mutex);
  if (m_packed.valid()) return m_packed.width();
  // The stripe compressor already encoded m_data as slot bytes; unpacking it
  // here would silently undo the caller's compression setting.
  if (m_is_compressed.load(std::memory_order_relaxed)) return 0;
  // A packed CU has no update history: the journal stores canonical slot images
  // and rollback republishes them, and the snapshot format rejects the pair.
  if (m_version_manager->has_any_version()) return 0;

  if (row_count == 0) row_count = m_header.owner_imcu ? m_header.owner_imcu->get_row_count() : 0;
  if (row_count == 0) return 0;

  // The stream covers every slot the buffer can hold, not just the rows written
  // so far, so appends keep packing instead of unpacking on the next INSERT.
  const size_t stream_rows = m_data_capacity.load(std::memory_order_acquire) / width;
  if (stream_rows < row_count) return 0;

  // NULL rows are skipped: their slot is zeroed, and letting that zero into the
  // domain would widen it to [0, max] for any column with a large bias (a
  // BIGINT domain near 1e12 became 40 bits and never packed). A NULL cell is
  // never decoded -- the null mask answers for it -- so it needs no code.
  const bit_array_t *null_mask{nullptr};
  if (m_header.owner_imcu) {
    const auto &null_masks = m_header.owner_imcu->get_null_masks();
    if (m_header.column_id < null_masks.size()) null_mask = null_masks[m_header.column_id].get();
  }

  bool have_value{false};
  int64_t low{0}, high{0};
  for (size_t row = 0; row < row_count; ++row) {
    if (null_mask != nullptr && Utils::Util::bit_array_get_fast(null_mask->data, row)) continue;

    const int64_t value = slot_value(m_data.get() + row * width, width);
    if (!have_value) {
      low = high = value;
      have_value = true;
    } else {
      low = std::min(low, value);
      high = std::max(high, value);
    }
  }

  if (!have_value) return 0;  // nothing but NULLs: no code to store

  const uint8_t bits = Compress::BitPackedColumn::WidthFor(low, high);
  if (bits == 0) return 0;  // domain wider than the codec supports: keep slots

  const size_t bytes = Compress::BitPackedColumn::BytesFor(stream_rows, bits);
  if (bytes == 0 || bytes > m_data_capacity.load(std::memory_order_relaxed)) return 0;

  // Build the stream beside the slots, then publish it in one memcpy: packing
  // in place would read a slot after an earlier row's bits overwrote it.
  std::vector<uint8_t> packed(bytes, 0);
  Compress::BitPackedColumn stream;
  if (!stream.Attach(packed.data(), bytes, bits, low, stream_rows)) return 0;

  for (size_t row = 0; row < row_count; ++row) {
    // NULL rows keep code 0 from the zero-filled buffer, as in the domain scan.
    if (null_mask != nullptr && Utils::Util::bit_array_get_fast(null_mask->data, row)) continue;

    if (!stream.SetValue(row, slot_value(m_data.get() + row * width, width))) return 0;
  }

  std::memcpy(m_data.get(), packed.data(), bytes);
  if (!m_packed.Attach(m_data.get(), bytes, bits, low, stream_rows)) {
    m_packed = Compress::BitPackedColumn{};
    return 0;
  }

  m_packed_rows = row_count;
  RAPID_COUNT(cu_bitpacked_columns_total, 1);
  return bits;
}

void CU::unpack() {
  std::lock_guard lock(m_data_mutex);
  unpack_locked();
}

void CU::unpack_locked() {
  if (!m_packed.valid()) return;

  const size_t width = m_header.field_desc.normalized_length;
  std::vector<uchar> canonical(m_packed_rows * width, 0);
  for (size_t row = 0; row < m_packed_rows; ++row) {
    int64_t value{0};
    if (!m_packed.GetValue(row, &value)) break;

    bits_to_slot(static_cast<uint64_t>(value), canonical.data() + row * width, width);
  }
  // Rows past m_packed_rows were never written, so leaving their bytes alone is
  // the same "uninitialized slot" they were before.
  if (!canonical.empty()) std::memcpy(m_data.get(), canonical.data(), canonical.size());
  m_packed = Compress::BitPackedColumn{};
  m_packed_rows = 0;
}

bool CU::decode_packed_slot(row_id_t local_row_id, uchar *slot) const {
  if (!m_packed.valid() || slot == nullptr || local_row_id >= m_packed_rows) return false;

  int64_t value{0};
  if (!m_packed.GetValue(local_row_id, &value)) return false;

  bits_to_slot(static_cast<uint64_t>(value), slot, m_header.field_desc.normalized_length);
  return true;
}

bool CU::decode_packed_range(size_t row_begin, size_t count, uchar *dst, size_t stride) const {
  const size_t width = m_header.field_desc.normalized_length;
  if (!m_packed.valid() || dst == nullptr || stride < width) return false;

  if (row_begin + count > m_packed_rows) return false;

  uchar *out = dst;
  for (size_t row = row_begin; row < row_begin + count; ++row, out += stride) {
    int64_t value{0};
    if (!m_packed.GetValue(row, &value)) return false;

    bits_to_slot(static_cast<uint64_t>(value), out, width);
  }

  return true;
}

bool CU::reduce_packed_row(row_id_t local_row_id, PackedReduction &acc) const {
  if (!m_packed.valid()) return false;
  // NULL has no code. In particular, a trailing NULL append need not extend
  // m_packed_rows: its bitmap alone is authoritative for the reduction.
  if (m_header.field_desc.nullable && m_header.owner_imcu) {
    if (local_row_id >= m_packed.rows()) return false;

    const auto &masks = m_header.owner_imcu->get_null_masks();
    if (m_header.column_id < masks.size() && masks[m_header.column_id] &&
        Utils::Util::bit_array_get(masks[m_header.column_id].get(), local_row_id))
      return true;
  }

  if (local_row_id >= m_packed_rows) return false;

  int64_t value{0};
  if (!m_packed.GetValue(local_row_id, &value)) return false;

  acc.add_value(value);
  return true;
}

bool CU::match_value_range(size_t row_begin, size_t count, int64_t low, int64_t high, bit_array_t &bits) const {
  if (!m_packed.valid() || bits.data == nullptr) return false;

  const size_t bytes = (count + 7) / 8;
  if (count > bits.rows || bits.size < bytes) return false;

  if (bytes > 0) std::memset(bits.data, 0, bytes);
  return m_packed.MatchValueRange(row_begin, count, low, high, bits.data, bits.size);
}

bool CU::pack_value_locked(row_id_t local_row_id, const uchar *data, size_t len) {
  if (!m_packed.valid() || data == nullptr || local_row_id >= m_packed.rows()) return false;

  const size_t width = m_header.field_desc.normalized_length;
  uchar slot[16] = {};
  if (width > sizeof(slot)) return false;
  // Same truncation the canonical branch applies, so packing does not change
  // which bytes of a short value are significant.
  std::memcpy(slot, data, std::min(len, width));
  const int64_t value = slot_value(slot, width);

  if (!m_packed.SetValue(local_row_id, value)) return false;  // outside [bias, bias+max_code]

  if (m_packed_rows <= local_row_id) m_packed_rows = local_row_id + 1;
  return true;
}

bool CU::get_visible_cell(row_id_t local_row_id, bool current_is_null, Transaction::ID reader_txn_id,
                          uint64_t reader_scn, Transaction *reader_trx, const char *table_name,
                          VisibleCell &out) const {
  out.reset();

  if (!m_data) return false;

  auto cap = m_header.owner_imcu ? m_header.owner_imcu->get_capacity() : 0u;
  if (local_row_id >= cap) return false;

  if (m_version_manager->has_any_version()) {
    ColumnVersionManager::BeforeImage before;
    if (m_version_manager->get_before_image_for_snapshot(local_row_id, reader_txn_id, reader_scn, reader_trx,
                                                         table_name, before)) {
      out.is_null = before.is_null;
      out.logical_length = before.logical_length;
      out.owned_slot = std::move(before.slot);
      out.slot = out.is_null || out.owned_slot.empty() ? nullptr : out.owned_slot.data();
      return true;
    }
  }

  out.is_null = current_is_null;
  if (out.is_null) return true;

  if (is_bitpacked()) {
    // The row's bytes live inside a shared bit stream, so the caller cannot be
    // pointed at them: decode into the cell's own buffer (reset() keeps that
    // buffer's capacity, so this is not a per-row allocation).
    const size_t width = m_header.field_desc.normalized_length;
    out.owned_slot.resize(width, 0);
    if (!decode_packed_slot(local_row_id, out.owned_slot.data())) return false;

    out.slot = out.owned_slot.data();
    out.logical_length = width;
    return true;
  }

  out.slot = get_data_address(local_row_id);
  if (out.slot == nullptr) return false;

  if (m_varlen_pool) {
    VarlenDataPool::VarlenReference ref{};
    std::memcpy(&ref, out.slot, std::min(sizeof(ref), m_header.field_desc.normalized_length));
    out.logical_length = static_cast<size_t>(ref.length);
  } else if (uses_dictionary_encoding()) {
    uint32 dict_id{0};
    std::memcpy(&dict_id, out.slot, sizeof(dict_id));
    out.logical_length = m_header.field_desc.dictionary->length_of(dict_id);
  } else {
    out.logical_length = m_header.field_desc.normalized_length;
  }

  return true;
}

const uchar *CU::visible_scan_slot(row_id_t row, bool is_null, Rapid_scan_context *context,
                                   VisibleCell &scratch) const {
  // The batch needs only the slot. In particular a dictionary ID has a
  // fixed width, so copying it requires no lookup of the decoded length.
  if (!m_version_manager->has_any_version() && !is_bitpacked()) return is_null ? nullptr : get_data_address(row);

  if (!get_visible_cell(row, is_null, context->m_extra_info.m_trxid, context->m_extra_info.m_scn, context->m_trx,
                        context->m_table_name.c_str(), scratch) ||
      scratch.is_null)
    return nullptr;

  return scratch.slot;
}

bool CU::has_version_in_range(row_id_t start_row, size_t count) const {
  return m_version_manager->has_version_in_range(start_row, count);
}

void CU::commit_transaction(Transaction::ID txn_id, uint64_t commit_scn) {
  m_version_manager->commit_transaction(txn_id, commit_scn);
}

bool CU::rollback_transaction(Transaction::ID txn_id, std::vector<RollbackCell> &restored_cells) {
  const std::vector<row_id_t> rows = m_version_manager->active_rows(txn_id);
  bool ok{true};

  // Roll back in reverse creation order so repeated updates to the same cell
  // unwind exactly like an undo stack.
  for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
    bool is_null{false};
    size_t logical_length{0};
    if (rollback_update(*it, txn_id, &is_null, &logical_length) != ShannonBase::SHANNON_SUCCESS) {
      ok = false;
      continue;
    }

    restored_cells.push_back({*it, is_null, logical_length});
  }

  return ok;
}

void CU::retire_slot_varlen_ref_locked(const uchar *slot) {
  if (!m_varlen_pool) return;

  VarlenDataPool::VarlenReference old_ref{};
  std::memcpy(&old_ref, slot, std::min(sizeof(old_ref), m_header.field_desc.normalized_length));
  if (!old_ref.is_inline() && old_ref.block_id != 0) m_varlen_pool->retire(old_ref);
}

int CU::write(const Rapid_context *context, row_id_t local_row_id, const uchar *data, size_t len) {
  if (!m_data) return HA_ERR_OUT_OF_MEM;

  auto cap = m_header.owner_imcu ? m_header.owner_imcu->get_capacity() : 0u;
  if (local_row_id >= cap) return HA_ERR_KEY_NOT_FOUND;

  std::lock_guard lock(m_data_mutex);

  // If currently compressed, decompress before writing.
  if (m_is_compressed.load(std::memory_order_relaxed)) {
    const int decomp_ret = decompress_locked();
    if (decomp_ret != ShannonBase::SHANNON_SUCCESS) return decomp_ret;
  }

  uchar *dest = m_data.get() + local_row_id * m_header.field_desc.normalized_length;
  if (data == nullptr) {
    if (is_bitpacked()) {
      // A packed row has no slot to clear: `dest` points into a bit stream
      // shared with its neighbours, so zeroing normalized_length bytes would
      // corrupt their codes. The stale code stays and the null mask hides it.
      update_statistics(nullptr, 0);
      return ShannonBase::SHANNON_SUCCESS;
    }
    // Overwriting with NULL abandons whatever the slot pointed at just as much
    // as overwriting with a value does -- Snapshot restoration reaches this with an
    // already-populated slot -- so the old reference has to be retired here
    // too. Leaving it live pinned its block's live_allocations above zero
    // forever, which is exactly the condition reclaim() waits for.
    retire_slot_varlen_ref_locked(dest);
    std::memset(dest, 0, m_header.field_desc.normalized_length);
    // A NULL still has to reach the statistics: null_count/null_fraction are
    // exactly what this path used to drop by returning without a call.
    update_statistics(nullptr, 0);
  } else if (is_bitpacked() && pack_value_locked(local_row_id, data, len)) {
    // The code carries the value; the statistics still want the field image.
    update_statistics(data, len);
  } else if (is_bitpacked()) {
    // A packed column is always fixed-width (pack() refuses every other shape),
    // so the value only ever outgrows the domain: unpack and write the slot.
    unpack_locked();
    if (len == 0) {
      std::memset(dest, 0, m_header.field_desc.normalized_length);
    } else {
      std::memcpy(dest, data, std::min(len, m_header.field_desc.normalized_length));
    }

    update_statistics(data, len);
  } else if (m_varlen_pool) {
    // Retire whatever reference the slot already holds.  write() is the
    // no-version path, so nothing can still select the old bytes -- but the
    // slot is not always fresh: Snapshot restoration walks
    // several records into the same row, and each overwrite used to abandon
    // the previous pool allocation. That was invisible while the pool never
    // reused retired space; now it is a permanent leak that also pins the
    // whole block against reclaim().
    // Allocate first, retire and publish second.  Retiring or zeroing the live
    // slot before a failed allocation destroys the current value -- and snapshot
    // restoration reaches this path with an already-populated slot.
    //
    // An empty (non-NULL) string is a zeroed slot -- a valid INLINE
    // VarlenReference with length 0 -- and needs no pool allocation.
    VarlenDataPool::VarlenReference ref{};
    if (len > 0 && !m_varlen_pool->allocate_in_pool(data, len, ref)) return HA_ERR_OUT_OF_MEM;

    retire_slot_varlen_ref_locked(dest);
    std::memset(dest, 0, m_header.field_desc.normalized_length);
    if (len > 0) {
      std::memcpy(dest, &ref, std::min(sizeof(ref), m_header.field_desc.normalized_length));
    }
    // Pool-backed columns (BLOB/TEXT/JSON/VECTOR and long strings) were the
    // other path that never reported anything; feed the value, not the slot.
    update_statistics(data, len);
  } else {
    if (uses_dictionary_encoding()) {
      std::memset(dest, 0, m_header.field_desc.normalized_length);
      uint32 dict_id = m_header.field_desc.dictionary->store(data, len, m_header.field_desc.encoding);
      std::memcpy(dest, &dict_id, sizeof(uint32));
    } else {
      if (len == 0) {
        std::memset(dest, 0, m_header.field_desc.normalized_length);
      } else {
        std::memcpy(dest, data, std::min(len, m_header.field_desc.normalized_length));
      }
    }

    update_statistics(data, len);
  }

  return ShannonBase::SHANNON_SUCCESS;
}

int CU::update(const Rapid_context *context, row_id_t local_row_id, const uchar *new_data, size_t len) {
  std::vector<uchar> old_value;
  size_t old_len{0};

  if (!m_data) return HA_ERR_OUT_OF_MEM;

  auto cap = m_header.owner_imcu ? m_header.owner_imcu->get_capacity() : 0u;
  if (local_row_id >= cap) return HA_ERR_KEY_NOT_FOUND;

  Transaction::ID txn_id = context->m_extra_info.m_trxid;
  uint64_t scn = context->m_extra_info.m_scn;

  {
    std::lock_guard lock(m_data_mutex);
    if (m_is_compressed.load(std::memory_order_relaxed)) {
      const int decomp_ret = decompress_locked();
      if (decomp_ret != ShannonBase::SHANNON_SUCCESS) return decomp_ret;
    }
    // The version journal stores canonical slot images and rollback_update()
    // republishes them verbatim, so a packed column has to fall back before the
    // before-image is captured. Re-packing around a version chain is a later
    // step; losing the encoding here is a missed optimisation, not a wrong row.
    unpack_locked();

    const size_t slot_len = m_header.field_desc.normalized_length;
    uchar *current_slot = m_data.get() + local_row_id * slot_len;
    std::vector<uchar> old_slot(slot_len, 0);
    if (slot_len > 0) std::memcpy(old_slot.data(), current_slot, slot_len);

    const bool old_is_null = m_header.owner_imcu->is_null(m_header.column_id, local_row_id);
    bool retain_old_varlen_ref{false};

    if (!old_is_null) {
      auto src_guard = resolve_data(local_row_id);
      const uchar *src = src_guard.get();

      if (m_varlen_pool) {
        VarlenDataPool::VarlenReference old_ref{};
        std::memcpy(&old_ref, old_slot.data(), std::min(sizeof(old_ref), old_slot.size()));
        old_len = static_cast<size_t>(old_ref.length);
        retain_old_varlen_ref = !old_ref.is_inline() && old_ref.block_id != 0;

        if (old_len > 0) {
          if (src == nullptr) return HA_ERR_GENERIC;

          old_value.resize(old_len);
          std::memcpy(old_value.data(), src, old_len);
        }
      } else if (uses_dictionary_encoding()) {
        uint32 dict_id{0};
        std::memcpy(&dict_id, old_slot.data(), sizeof(dict_id));
        auto decode_str = m_header.field_desc.dictionary->get(dict_id);
        old_len = decode_str.length();
        old_value.assign(reinterpret_cast<const uchar *>(decode_str.data()),
                         reinterpret_cast<const uchar *>(decode_str.data()) + old_len);
      } else {
        old_len = slot_len;
        old_value.assign(old_slot.begin(), old_slot.end());
      }
    } else {
      old_len = UNIV_SQL_NULL;
    }

    // Allocate the new varlen payload before publishing the version head.
    VarlenDataPool::VarlenReference new_ref{};
    if (len != UNIV_SQL_NULL && len > 0 && m_varlen_pool && !m_varlen_pool->allocate_in_pool(new_data, len, new_ref)) {
      return HA_ERR_OUT_OF_MEM;
    }

    // Transfer ownership of the old pool-backed VarlenReference to the version
    // node. Do NOT retire it here: an older ReadView may still select it.
    m_version_manager->create_version(
        local_row_id, txn_id, scn, old_len == UNIV_SQL_NULL || old_value.empty() ? nullptr : old_value.data(), old_len,
        old_slot.empty() ? nullptr : old_slot.data(), old_slot.size(), m_varlen_pool.get(), retain_old_varlen_ref);

    // Stage the whole new image, then publish it in one step.  Readers do not
    // hold m_data_mutex (see publish_slot), so the old memset-then-memcpy
    // shape let a concurrent scan read the cell as all zeros -- a value that
    // was never written.
    SlotStage staged(slot_len);
    if (len == UNIV_SQL_NULL) {
      // A NULL cell is a zeroed slot; the null mask is what makes it NULL.
    } else if (m_varlen_pool) {
      if (len > 0) std::memcpy(staged.data(), &new_ref, std::min(sizeof(new_ref), slot_len));
    } else if (uses_dictionary_encoding()) {
      uint32 dict_id = m_header.field_desc.dictionary->store(new_data, len, m_header.field_desc.encoding);
      std::memcpy(staged.data(), &dict_id, std::min(sizeof(uint32), slot_len));
    } else {
      if (len > 0) std::memcpy(staged.data(), new_data, std::min(len, slot_len));
    }

    publish_slot(current_slot, staged.data(), slot_len);
  }

  // The zone-map sum is a running total of what is stored, so the replaced value
  // has to leave it; otherwise every UPDATE inflates it by the new value and it
  // is serialized that way. min/max only ever widen, which is the safe direction.
  // (Table-level ColumnStatistics has no remove API; it stays an upper bound.)
  if (old_len != UNIV_SQL_NULL && !old_value.empty() && stats_value_is_numeric(m_header.field_desc) &&
      m_header.field_desc.src_field != nullptr) {
    const double old_numeric =
        Utils::Util::get_field_numeric<double>(m_header.field_desc.src_field, old_value.data(), nullptr);
    m_header.sum.fetch_add(-old_numeric);
  }

  // A NULL arrives as len == UNIV_SQL_NULL with (usually) a null pointer; never
  // let that length reach std::string(data, len) in the tier-2 statistics.
  if (len == UNIV_SQL_NULL || new_data == nullptr) {
    update_statistics(nullptr, 0);
  } else {
    update_statistics(new_data, len);
  }

  return ShannonBase::SHANNON_SUCCESS;
}

/**
 * Publish one fully-formed slot image into the live CU slot.
 *
 * The owning IMCU mutation mutex serializes writers with readers. Scans
 * hold its shared side through version selection, predicate evaluation and
 * copying the selected slot; writers hold its exclusive side through the
 * complete row mutation. Atomic stores alone cannot protect plain memcpy or
 * SIMD readers, nor keep a multi-column row and its NULL bits consistent.
 * Standalone CU callers must provide equivalent external synchronization.
 */
void CU::publish_slot(uchar *dest, const uchar *src, size_t len) {
  if (dest == nullptr || src == nullptr || len == 0) return;

  const uintptr_t addr = reinterpret_cast<uintptr_t>(dest);

  // required_alignment, not alignof(T): on 32-bit targets alignof(uint64_t) can be
  // 4 while an atomic 64-bit access needs 8. And a store that is not lock-free
  // would go through a library lock the unlocked readers never take, which is
  // worse than the byte-wise copy, so those widths fall through to it.
  auto try_atomic_store = [&](auto tag) -> bool {
    using T = decltype(tag);
    if constexpr (!std::atomic_ref<T>::is_always_lock_free) {
      return false;
    } else {
      if (addr % std::atomic_ref<T>::required_alignment != 0) return false;

      T value;
      std::memcpy(&value, src, sizeof(value));
      std::atomic_ref<T>(*reinterpret_cast<T *>(dest)).store(value, std::memory_order_release);
      return true;
    }
  };

  switch (len) {
    case sizeof(uint64_t):
      if (try_atomic_store(uint64_t{})) return;
      break;
    case sizeof(uint32_t):
      if (try_atomic_store(uint32_t{})) return;
      break;
    case sizeof(uint16_t):
      if (try_atomic_store(uint16_t{})) return;
      break;
    case sizeof(uint8_t):
      std::atomic_ref<uint8_t>(*reinterpret_cast<uint8_t *>(dest)).store(src[0], std::memory_order_release);
      return;
    default:
      break;
  }

  std::memcpy(dest, src, len);
}

int CU::rollback_update(row_id_t local_row_id, Transaction::ID expected_txn_id, bool *restored_is_null,
                        size_t *restored_logical_length) {
  // m_data_mutex first, then the version head -- the same order CU::update()
  // uses when it holds m_data_mutex across create_version(). Popping first
  // left a window in which the row had no version entry while its slot still
  // held the uncommitted value, so a concurrent reader's
  // get_before_image_for_snapshot() found nothing, fell through to the current
  // slot, and read uncommitted data as committed.
  std::lock_guard lock(m_data_mutex);

  if (m_is_compressed.load(std::memory_order_relaxed)) {
    const int decomp_ret = decompress_locked();
    // Nothing has been popped yet, so there is no version head to put back.
    if (decomp_ret != ShannonBase::SHANNON_SUCCESS) return decomp_ret;
  }

  std::unique_ptr<ColumnVersionManager::Column_Version> head;
  if (!m_version_manager->pop_head(local_row_id, head, expected_txn_id) || !head) return HA_ERR_GENERIC;

  // update() already unpacked, so this is a belt-and-braces guard against a
  // journal restored under a packed CU: publishing slot bytes into a bit stream
  // would corrupt every neighbouring row.
  unpack_locked();

  const size_t slot_len = m_header.field_desc.normalized_length;
  uchar *current_slot = m_data.get() + local_row_id * slot_len;

  // The value being discarded is the current physical owner of its varlen
  // allocation. Retire it before transferring the old retained reference back.
  if (m_varlen_pool) {
    VarlenDataPool::VarlenReference current_ref{};
    std::memcpy(&current_ref, current_slot, std::min(sizeof(current_ref), slot_len));
    if (!current_ref.is_inline() && current_ref.block_id != 0) m_varlen_pool->retire(current_ref);
  }

  // One-step publication, as in update() -- see publish_slot().
  SlotStage staged(slot_len);
  if (head->value_length != UNIV_SQL_NULL && !head->old_slot.empty()) {
    std::memcpy(staged.data(), head->old_slot.data(), std::min(slot_len, head->old_slot.size()));
  }

  publish_slot(current_slot, staged.data(), slot_len);

  if (head->owns_varlen_ref) {
    // The retained reference is now the live CU slot again.
    head->relinquish_varlen_ownership();
  }

  if (restored_is_null) *restored_is_null = head->value_length == UNIV_SQL_NULL;
  if (restored_logical_length) *restored_logical_length = head->value_length == UNIV_SQL_NULL ? 0 : head->value_length;

  return ShannonBase::SHANNON_SUCCESS;
}

size_t CU::purge_versions(const Rapid_context *context, uint64_t min_active_scn, size_t limit,
                          uint64_t source_trx_limit) {
  return m_version_manager->purge(min_active_scn, limit, source_trx_limit);
}

Compress::CompressAlgorithm *CU::select_compressor(CU_CompressAlgo *algo_out) const {
  // Use ZSTD for SORTED encoding (better ratio for sorted runs) or when the
  // caller explicitly requested ZSTD-class compression.
  bool prefer_zstd = (m_header.field_desc.encoding == Compress::ENCODING_TYPE::SORTED) ||
                     (m_header.field_desc.compression_level == Compress::COMPRESS_LEVEL::ZSTD);

  if (prefer_zstd) {
    if (algo_out) *algo_out = CU_CompressAlgo::ZSTD;
    return Compress::get_compressor(Compress::COMPRESS_ALGO::ZSTD);
  }

  if (algo_out) *algo_out = CU_CompressAlgo::LZ4;
  return Compress::get_compressor(Compress::COMPRESS_ALGO::LZ4);
}

int CU::compress() {
  // Fast path: already compressed or disabled.
  if (m_is_compressed.load(std::memory_order_acquire)) return ShannonBase::SHANNON_SUCCESS;

  if (m_header.field_desc.compression_level == Compress::COMPRESS_LEVEL::NONE) return ShannonBase::SHANNON_SUCCESS;
  // A packed stream is not a slot array: the per-stripe compressor would treat
  // bit fields as row images and produce a payload nothing can read back.
  if (is_bitpacked()) return ShannonBase::SHANNON_SUCCESS;

  std::lock_guard lock(m_data_mutex);
  // Re-check under lock (another thread may have just compressed).
  if (m_is_compressed.load(std::memory_order_relaxed)) return ShannonBase::SHANNON_SUCCESS;

  const size_t data_sz = get_data_size();
  if (data_sz < 1024) return ShannonBase::SHANNON_SUCCESS;  // too small to benefit

  const size_t capacity = m_header.owner_imcu ? m_header.owner_imcu->get_capacity() : 0;
  if (capacity == 0) return ShannonBase::SHANNON_SUCCESS;

  // Stripe-based compression for latency-optimized point reads
  m_num_stripes = (capacity + STRIPE_ROWS - 1) / STRIPE_ROWS;
  m_stripes.clear();
  m_stripes.resize(m_num_stripes);

  CU_CompressAlgo best_algo;
  auto *compressor = select_compressor(&best_algo);
  constexpr double kThreshold{0.90};
  size_t total_compressed{0};
  size_t total_original{0};
  bool any_compressed{false};

  for (size_t si = 0; si < m_num_stripes; ++si) {
    const size_t row_start = si * STRIPE_ROWS;
    const size_t rows_in_stripe = std::min(STRIPE_ROWS, capacity - row_start);
    const size_t stripe_original_sz = rows_in_stripe * m_header.field_desc.normalized_length;
    total_original += stripe_original_sz;

    std::string_view input(
        reinterpret_cast<const char *>(m_data.get() + row_start * m_header.field_desc.normalized_length),
        stripe_original_sz);
    std::string compressed = compressor->compress(input);

    if (!compressed.empty() && compressed.size() < static_cast<size_t>(stripe_original_sz * kThreshold)) {
      // Allocate stripe compressed buffer from the memory pool.
      uchar *stripe_buf = static_cast<uchar *>(m_memory_pool->allocate_auto(compressed.size()));
      if (stripe_buf) {
        std::memcpy(stripe_buf, compressed.data(), compressed.size());
        m_stripes[si].compressed_data =
            std::unique_ptr<uchar[], PoolDeleter>(stripe_buf, PoolDeleter(m_memory_pool, compressed.size()));
        m_stripes[si].compressed_size = compressed.size();
        m_stripes[si].algo = best_algo;
        m_stripes[si].active = true;
        total_compressed += compressed.size();
        any_compressed = true;
      }
    }
  }

  if (!any_compressed) {
    // Incompressible data is a normal outcome, not a failure: report success and
    // leave the CU uncompressed (m_is_compressed stays false).
    m_stripes.clear();
    m_num_stripes = 0;
    return ShannonBase::SHANNON_SUCCESS;
  }

  m_original_data_size.store(total_original, std::memory_order_relaxed);
  m_compressed_data_size.store(total_compressed, std::memory_order_relaxed);
  m_compress_algo_used.store(static_cast<uint8_t>(best_algo), std::memory_order_relaxed);
  m_stripes_valid.store(true, std::memory_order_release);
  m_is_compressed.store(true, std::memory_order_release);
  return ShannonBase::SHANNON_SUCCESS;
}

int CU::decompress() {
  if (!m_is_compressed.load(std::memory_order_acquire)) return ShannonBase::SHANNON_SUCCESS;

  std::lock_guard lock(m_data_mutex);
  return decompress_locked();
}

namespace {
Compress::CompressAlgorithm *decompressor_for(CU_CompressAlgo algorithm) {
  switch (algorithm) {
    case CU_CompressAlgo::ZSTD:
      return Compress::get_compressor(Compress::COMPRESS_ALGO::ZSTD);
    case CU_CompressAlgo::ZLIB:
      return Compress::get_compressor(Compress::COMPRESS_ALGO::ZLIB);
    default:
      return Compress::get_compressor(Compress::COMPRESS_ALGO::LZ4);
  }
}
}  // namespace

int CU::decompress_locked() {
  if (!m_is_compressed.load(std::memory_order_relaxed)) return ShannonBase::SHANNON_SUCCESS;

  // Stripe mode: compress() copies each stripe into its own buffer and never
  // touches m_data, and every mutator calls this before writing -- so m_data is
  // still byte-for-byte the uncompressed image. Decompressing every stripe only
  // to memcpy it over identical bytes made the first DML after compress() cost a
  // full-CU decompress, and wrote to memory unlocked readers are scanning.
  // Dropping the stripes is all that is needed.
  if (m_stripes_valid.load(std::memory_order_relaxed) && !m_stripes.empty()) {
    invalidate_stripes_locked();
    m_is_compressed.store(false, std::memory_order_release);
    return ShannonBase::SHANNON_SUCCESS;
  }

  // Legacy path: single-block compressed data.
  const size_t compressed_sz = m_compressed_data_size.load(std::memory_order_relaxed);
  const size_t original_sz = m_original_data_size.load(std::memory_order_relaxed);
  const auto algo = static_cast<CU_CompressAlgo>(m_compress_algo_used.load(std::memory_order_relaxed));
  auto *decompressor = decompressor_for(algo);

  std::string_view payload(reinterpret_cast<const char *>(m_data.get()), compressed_sz);
  std::string plain = decompressor->decompress(payload);
  if (plain.size() != original_sz) {
    DBUG_PRINT("cu_decompress", ("size mismatch: expected %zu, got %zu", original_sz, plain.size()));
    return HA_ERR_GENERIC;
  }

  std::memcpy(m_data.get(), plain.data(), original_sz);

  m_is_compressed.store(false, std::memory_order_release);
  m_compressed_data_size.store(0, std::memory_order_relaxed);
  return ShannonBase::SHANNON_SUCCESS;
}

bool CU::decompress_stripe_locked(size_t stripe_idx, uchar *out_buffer, size_t out_size) const {
  if (stripe_idx >= m_stripes.size() || !m_stripes[stripe_idx].active) return false;

  const auto &stripe = m_stripes[stripe_idx];
  auto *decompressor = decompressor_for(stripe.algo);

  std::string_view payload(reinterpret_cast<const char *>(stripe.compressed_data.get()), stripe.compressed_size);
  std::string plain = decompressor->decompress(payload);
  // A short result used to be copied over the front of out_buffer, leaving the
  // tail holding whatever was there before -- silently wrong column values
  // rather than an error. The stripe covers a fixed row count, so its
  // uncompressed size is known exactly; anything else is corruption.
  if (plain.size() != out_size) {
    DBUG_PRINT("cu_decompress",
               ("stripe %zu size mismatch: expected %zu, got %zu", stripe_idx, out_size, plain.size()));
    return false;
  }

  std::memcpy(out_buffer, plain.data(), plain.size());
  return true;
}

void CU::invalidate_stripes_locked() {
  m_stripes.clear();
  m_num_stripes = 0;
  m_stripes_valid.store(false, std::memory_order_release);
}

ColumnStatistics *CU::table_column_statistics() const {
  auto *imcu = m_header.owner_imcu;
  if (imcu == nullptr) return nullptr;

  auto *owner = imcu->owner();
  if (owner == nullptr) return nullptr;

  return owner->get_column_stats(m_header.column_id);
}

void CU::update_statistics(const uchar *data, size_t len) {
  // Tier 2 (table-level ColumnStatistics: HLL / histogram / quantiles) is fed
  // here as well as tier 1. It used to be fed nowhere at all -- every
  // ColumnStatistics::update* overload had zero callers repo-wide, so HLL
  // stayed empty, finalize() computed distinct_count == 0, and every consumer
  // of NDV (SelectivityEstimator::estimate_join_selectivity, the NDV check in
  // prune.cpp) silently fell back to its fixed default. Tier 1 already decodes
  // the value on this path, so tier 2 costs one call and no extra decode.
  //
  // Unlike tier 1 below, tier 2 tracks every column type and counts NULLs:
  // null_fraction and row_count must cover the whole table, not just the
  // numeric columns whose zone map tier 1 maintains.
  ColumnStatistics *col_stats = m_bulk_copy.load(std::memory_order_relaxed) ? nullptr : table_column_statistics();

  if (data == nullptr) {
    if (col_stats) col_stats->update_null();
  } else if (col_stats != nullptr) {
    if (col_stats->is_string_type()) {
      col_stats->update(std::string(reinterpret_cast<const char *>(data), len));
    } else if (m_header.field_desc.src_field && stats_value_is_numeric(m_header.field_desc)) {
      col_stats->update(Utils::Util::get_field_numeric<double>(m_header.field_desc.src_field, data, nullptr));
    }
    // JSON / VECTOR / GEOMETRY / BIT payloads are not numbers: reading them as
    // double produced garbage min/max/NDV, so they are not fed to tier 2.
  }

  if (!is_numeric_type(m_header.field_desc.type) && !is_temporal_type(m_header.field_desc.type) &&
      !(m_header.field_desc.src_field &&
        (m_header.field_desc.real_type() == MYSQL_TYPE_ENUM || m_header.field_desc.real_type() == MYSQL_TYPE_SET)))
    return;

  // NULL column value — nothing to decode; skip min/max/sum update.
  if (!data) return;

  double value = Utils::Util::get_field_numeric<double>(m_header.field_desc.src_field, data, nullptr);
  m_header.sum.fetch_add(value);

  // Compare-exchange, not load-then-store: this runs outside m_data_mutex (see
  // the call at the end of CU::update()), so two writers racing here used to
  // lose one of the two updates and leave a range narrower than the data. That
  // range is serialized into the CU snapshot header, where a narrow min/max
  // prunes rows away on reload. StorageIndex::update() -- the copy the live
  // pruning path reads -- has always done it this way.
  double current_min = m_header.min_value.load(std::memory_order_relaxed);
  while (value < current_min &&
         !m_header.min_value.compare_exchange_weak(current_min, value, std::memory_order_relaxed)) {
  }

  double current_max = m_header.max_value.load(std::memory_order_relaxed);
  while (value > current_max &&
         !m_header.max_value.compare_exchange_weak(current_max, value, std::memory_order_relaxed)) {
  }
}

int CU::serialize(std::ostream &out, size_t snapshot_row_count, bool checkpoint) const {
  try {
    return serialize_payload(out, snapshot_row_count, checkpoint);
  } catch (const std::exception &) {
    // Streams and allocations may throw std::exception derivatives; persistence
    // callers expect a status.
    return HA_ERR_GENERIC;
  }
}

int CU::serialize_payload(std::ostream &out, size_t snapshot_row_count, bool checkpoint) const {
  // Reuse an existing compressed payload. Only non-checkpoint snapshots attempt
  // new compression; checkpoints keep an uncompressed CU in its current format.
  std::lock_guard lock(m_data_mutex);
  if (snapshot_row_count == 0) snapshot_row_count = m_header.owner_imcu ? m_header.owner_imcu->get_row_count() : 0;

  // Pool-backed (BLOB / TEXT / JSON / VECTOR) payloads cannot be reconstructed
  // from a compressed slot array: decompress first so the varlen section below
  // reads the raw VarlenReference slots.
  if (m_varlen_pool && m_is_compressed.load(std::memory_order_relaxed)) {
    const int decomp_ret = const_cast<CU *>(this)->decompress_locked();
    if (decomp_ret != ShannonBase::SHANNON_SUCCESS) return decomp_ret;
  }

  const size_t original_sz = snapshot_row_count * m_header.field_desc.normalized_length;
  // Prepare data payload (we may compress on-the-fly if not already so).
  // Only the legacy single-block layout leaves compressed bytes in m_data. In
  // stripe mode m_data is the raw image and m_compressed_data_size is the sum of
  // the stripe buffers, so writing the first m_compressed_data_size bytes of m_data labelled as
  // compressed produced a snapshot whose CRC verifies and whose payload cannot
  // be decoded. Treat stripe data as uncompressed; only non-checkpoint snapshots may recompress it.
  bool payload_compressed =
      m_is_compressed.load(std::memory_order_relaxed) && !m_stripes_valid.load(std::memory_order_relaxed);
  size_t payload_size{0};
  std::string temp_compressed;  // non-empty when we just compressed
  CU_CompressAlgo payload_algo{CU_CompressAlgo::NONE};

  // A packed stream replaces the slot array: the payload is the codes of the
  // rows this snapshot covers, and it is never re-compressed (the stream is
  // already denser than the compressor could make the slots).
  const bool bitpacked = m_packed.valid();

  if (bitpacked) {
    payload_size = Compress::BitPackedColumn::BytesFor(snapshot_row_count, m_packed.width());
  } else if (payload_compressed) {
    // Already compressed — use the bytes already in m_data.
    payload_size = m_compressed_data_size.load(std::memory_order_relaxed);
    payload_algo = static_cast<CU_CompressAlgo>(m_compress_algo_used.load(std::memory_order_relaxed));
  } else {
    // Try to compress on-the-fly for a more compact snapshot.
    if (!checkpoint && m_header.field_desc.compression_level != Compress::COMPRESS_LEVEL::NONE && original_sz >= 1024) {
      CU_CompressAlgo algo;
      auto *comp = select_compressor(&algo);
      std::string_view input(reinterpret_cast<const char *>(m_data.get()), original_sz);
      temp_compressed = comp->compress(input);

      if (!temp_compressed.empty() && temp_compressed.size() < original_sz * 9 / 10) {
        payload_compressed = true;
        payload_size = temp_compressed.size();
        payload_algo = algo;
      }
    }

    if (!payload_compressed) payload_size = original_sz;
  }

  // Determine presence of optional sections.
  bool has_dict = (m_header.field_desc.dictionary && m_header.field_desc.dictionary->size() > 1);
  auto version_snap = checkpoint ? std::vector<ColumnVersionManager::VersionEntry>{} : m_version_manager->snapshot();
  bool has_versions = !version_snap.empty();
  bool has_varlen = (m_varlen_pool != nullptr);
  // pack() refuses a column that still has an update history, so a packed CU
  // never carries one; the reader rejects the combination as corruption.
  ut_a(!bitpacked || version_snap.empty());

  uint8_t flags{0};
  if (payload_compressed) flags |= CU_FLAG_COMPRESSED;
  if (has_dict) flags |= CU_FLAG_HAS_DICT;
  if (has_versions) flags |= CU_FLAG_HAS_VERSIONS;
  if (has_varlen) flags |= CU_FLAG_HAS_VARLEN;
  if (bitpacked) flags |= CU_FLAG_BITPACKED;

  // Write through CrcStream so we compute the checksum as we go
  CrcStream cs(out);

  // Fixed header (20 bytes)
  cs.write_pod(CU_SERIAL_MAGIC);                                     // 4
  cs.write_pod(CU_FORMAT_VERSION);                                   // 2
  cs.write_pod(flags);                                               // 1
  cs.write_pod(m_header.column_id);                                  // 4
  cs.write_pod(static_cast<uint8_t>(m_header.field_desc.type));      // 1
  cs.write_pod(static_cast<uint8_t>(m_header.field_desc.encoding));  // 1
  cs.write_pod(static_cast<uint8_t>(payload_algo));                  // 1
  const uint8_t reserved[6] = {};
  cs.write(reserved, 6);  // 6
  // total: 4+2+1+4+1+1+1+6 = 20 ✓

  // Lengths (32 bytes)
  cs.write_pod(static_cast<uint64_t>(m_header.field_desc.pack_length));        // 8
  cs.write_pod(static_cast<uint64_t>(m_header.field_desc.normalized_length));  // 8
  cs.write_pod(static_cast<uint64_t>(original_sz));                            // 8
  cs.write_pod(static_cast<uint64_t>(snapshot_row_count));                     // 8
  // total: 32 ✓

  // Zone map (24 bytes)
  double zm_min = m_header.min_value.load(std::memory_order_acquire);
  double zm_max = m_header.max_value.load(std::memory_order_acquire);
  double zm_sum = m_header.sum.load(std::memory_order_acquire);
  cs.write_pod(zm_min);
  cs.write_pod(zm_max);
  cs.write_pod(zm_sum);
  // total: 24 ✓

  // Data payload
  cs.write_pod(static_cast<uint64_t>(payload_size));  // 8

  if (bitpacked) {
    cs.write(m_data.get(), payload_size);
  } else if (payload_compressed && !temp_compressed.empty()) {
    cs.write(temp_compressed.data(), payload_size);
  } else if (payload_compressed) {
    // m_data currently holds the compressed bytes.
    cs.write(m_data.get(), payload_size);
  } else {
    // Uncompressed — write raw data.
    cs.write(m_data.get(), payload_size);
  }

  // Bit-packed section: the code width and the bias the codes are relative to.
  if (bitpacked) {
    cs.write_pod(static_cast<uint8_t>(m_packed.width()));
    cs.write_pod(static_cast<int64_t>(m_packed.bias()));
  }

  // Dictionary
  if (has_dict) {
    uint32_t entry_count = static_cast<uint32_t>(m_header.field_desc.dictionary->content_size());
    cs.write_pod(entry_count);

    // Entry 0 is reserved; start from 1.
    for (uint32_t id = 1; id < entry_count; ++id) {
      // Retrieve the raw stored string (flag byte + payload).
      // We call get() which decompresses; to persist the compressed form we
      // need the internal storage.  For now store the decoded value and re-
      // encode on load — this is the safest cross-version approach.
      std::string value = m_header.field_desc.dictionary->get(id);
      uint64_t vlen = static_cast<uint64_t>(value.size());
      cs.write_pod(vlen);
      if (vlen > 0) cs.write(value.data(), vlen);
    }
  }

  // Version journal
  if (has_versions) {
    uint64_t vcnt = static_cast<uint64_t>(version_snap.size());
    cs.write_pod(vcnt);

    for (const auto &ve : version_snap) {
      cs.write_pod(static_cast<uint64_t>(ve.row_id));
      cs.write_pod(static_cast<uint64_t>(ve.txn_id));
      cs.write_pod(ve.scn);
      cs.write_pod(static_cast<uint64_t>(ve.value_length));
      if (ve.value_length != UNIV_SQL_NULL && !ve.value_data.empty())
        cs.write(ve.value_data.data(), ve.value_data.size());
    }
  }

  // Varlen payload section: persist the logical value of every pool-backed
  // cell so a reconstructed CU does not depend on the old allocator layout.
  // block_id / offset / sizeof(VarlenReference) ABI are all rebuilt on load.
  if (has_varlen) {
    const bit_array_t *null_mask{nullptr};
    if (m_header.owner_imcu) {
      const auto &null_masks = m_header.owner_imcu->get_null_masks();
      if (m_header.column_id < null_masks.size()) null_mask = null_masks[m_header.column_id].get();
    }

    const auto reference = [&](uint64_t row) {
      VarlenDataPool::VarlenReference ref{};
      if (!null_mask || !Utils::Util::bit_array_get_fast(null_mask->data, row)) {
        const uchar *slot = m_data.get() + row * m_header.field_desc.normalized_length;
        std::memcpy(&ref, slot, std::min(sizeof(ref), m_header.field_desc.normalized_length));
      }

      return ref;
    };
    uint64_t count{0};
    for (uint64_t row = 0; row < snapshot_row_count; ++row) {
      const auto ref = reference(row);
      if (!ref.is_inline() && ref.length) ++count;
    }

    cs.write_pod(count);
    // Stream one logical value at a time rather than retaining the whole CU.
    // Use the same pooled allocation/deleter ownership as CU data.
    ResMgmt::SystemPoolBuffer scratch(nullptr, ResMgmt::SystemPoolDeleter{});
    size_t capacity{0};
    for (uint64_t row = 0; row < snapshot_row_count; ++row) {
      const auto ref = reference(row);
      if (ref.is_inline() || !ref.length) continue;

      if (checkpoint && ref.length > ResMgmt::system_memory_limits().query) return HA_ERR_GENERIC;

      if (ref.length > capacity) {
        scratch.reset();
        scratch = ResMgmt::allocate_system_buffer(ref.length);
        if (!scratch) return HA_ERR_GENERIC;

        capacity = ref.length;
      }

      size_t length{0};
      if (!m_varlen_pool->copy_data(ref, scratch.get(), ref.length, length) || length != ref.length)
        return HA_ERR_GENERIC;

      cs.write_pod(row);
      cs.write_pod(static_cast<uint64_t>(length));
      cs.write(scratch.get(), length);
      if (!out.good()) return HA_ERR_GENERIC;
    }
  }

  // Checksum trailer
  uint32_t checksum = cs.crc;
  out.write(reinterpret_cast<const char *>(&checksum), sizeof(checksum));
  return out.good() ? ShannonBase::SHANNON_SUCCESS : HA_ERR_GENERIC;
}

int CU::deserialize(DictionaryRestoreContext *dictionaries, std::istream &in, size_t expected_rows) {
  if (dictionaries && expected_rows == SIZE_MAX) return HA_ERR_GENERIC;

  try {
    return deserialize_payload(dictionaries, in, expected_rows);
  } catch (const std::exception &) {
    // Keep the same status-based contract as serialize(), including stream errors.
    return HA_ERR_GENERIC;
  }
}

struct CU::DictionaryRestoreContext::State {
  std::mutex mutex;
  bool ready{false}, has_dictionary{false};
};

struct CU::DecodedSnapshot {
  struct VersionRecord {
    uint64_t row_id, txn_id, scn, val_len;
    std::vector<uchar> val_data;
  };

  struct VarlenRecord {
    uint64_t row_id{0};
    std::vector<uchar> val_data;
  };

  uint8_t flags{0};
  uint8_t compression_algorithm{0};
  bool bitpacked{false};
  uint8_t bitpack_width{0};
  int64_t bitpack_bias{0};
  uint64_t pack_length{0}, slot_width{0}, uncompressed_bytes{0}, row_count{0}, payload_bytes{0};
  double min_value{0}, max_value{0}, sum{0};
  std::vector<uchar> payload;
  std::vector<std::string> dictionary_entries;
  std::vector<std::pair<uint32_t, std::string>> dictionary_extensions;
  std::vector<VersionRecord> versions;
  std::vector<VarlenRecord> varlen_values;
  std::shared_ptr<DictionaryRestoreContext::State> dictionary_state;
  std::unique_lock<std::mutex> dictionary_lock;
  bool dictionary_shared{false};
};

int CU::deserialize_payload(DictionaryRestoreContext *dictionaries, std::istream &in, size_t expected_rows) {
  DecodedSnapshot snapshot;
  const int result = read_snapshot(dictionaries, in, expected_rows, snapshot);
  if (result != ShannonBase::SHANNON_SUCCESS) return result;

  if (snapshot.dictionary_lock.owns_lock() || !snapshot.dictionary_extensions.empty()) {
    // Publish the canonical dictionary only after the entire first CU passes
    // CRC and structural validation. Other CUs then compare against immutable
    // arena views, without allocating or restoring another complete dictionary.
    if (!snapshot.dictionary_lock.owns_lock())
      snapshot.dictionary_lock = std::unique_lock(snapshot.dictionary_state->mutex);
    auto &state = *snapshot.dictionary_state;
    auto restore = [&](uint32_t id, const std::string &value) {
      const auto existing = m_header.field_desc.dictionary->get_view(id);
      if (existing.data()) return existing == value;

      m_header.field_desc.dictionary->restore_entry(id, reinterpret_cast<const uchar *>(value.data()), value.size());
      ++dictionaries->entries_restored;
      return true;
    };
    for (size_t i = 1; i < snapshot.dictionary_entries.size(); ++i) {
      if (!restore(static_cast<uint32_t>(i), snapshot.dictionary_entries[i])) return HA_ERR_GENERIC;
    }
    // A later CU can contain a longer consistent prefix. Recheck under the
    // per-dictionary lock: another CU may have published the same new ID while
    // we verified this CU's CRC. Conflicting ID/value pairs are corruption.
    for (const auto &[id, value] : snapshot.dictionary_extensions) {
      if (!restore(id, value)) return HA_ERR_GENERIC;
    }

    if (!state.has_dictionary && (snapshot.flags & CU_FLAG_HAS_DICT)) ++dictionaries->dictionaries_restored;
    state.has_dictionary |= bool(snapshot.flags & CU_FLAG_HAS_DICT);
    if (!state.ready) state.ready = true;
    snapshot.dictionary_lock.unlock();
  }

  return restore_snapshot(snapshot);
}

int CU::read_snapshot(DictionaryRestoreContext *dictionaries, std::istream &in, size_t expected_rows,
                      DecodedSnapshot &snapshot) const {
  // Parse and verify the record before touching live state.
  CrcIStream cis(in);

  constexpr size_t kMaxDictEntries = 1u << 20;      // 1M
  constexpr size_t kMaxVersionEntries = 1u << 20;   // 1M
  constexpr size_t kMaxVarlenEntries = 1u << 20;    // 1M
  constexpr size_t kMaxVarlenValueLen = 64u << 20;  // 64 MiB

  // Fixed header
  uint32_t magic{0};
  uint16_t version{0};
  uint32_t col_id{0};
  uint8_t ftype{0};
  uint8_t enc{0};
  uint8_t reserved[6] = {};

  if (!cis.read_pod(magic) || magic != CU_SERIAL_MAGIC) return HA_ERR_GENERIC;

  if (!cis.read_pod(version) || version != CU_FORMAT_VERSION) return HA_ERR_GENERIC;

  if (!cis.read_pod(snapshot.flags)) return HA_ERR_GENERIC;

  if (!cis.read_pod(col_id)) return HA_ERR_GENERIC;

  if (!cis.read_pod(ftype)) return HA_ERR_GENERIC;

  if (!cis.read_pod(enc)) return HA_ERR_GENERIC;

  if (!cis.read_pod(snapshot.compression_algorithm)) return HA_ERR_GENERIC;

  if (!cis.read(reserved, 6)) return HA_ERR_GENERIC;

  // Cross-check header identity before trusting any sizes that follow.
  if (col_id != m_header.column_id) return HA_ERR_GENERIC;

  if (ftype != static_cast<uint8_t>(m_header.field_desc.type)) return HA_ERR_GENERIC;

  if (enc != static_cast<uint8_t>(m_header.field_desc.encoding)) return HA_ERR_GENERIC;

  constexpr uint8_t known_flags =
      CU_FLAG_COMPRESSED | CU_FLAG_HAS_DICT | CU_FLAG_HAS_VERSIONS | CU_FLAG_HAS_VARLEN | CU_FLAG_BITPACKED;
  if (snapshot.flags & ~known_flags) return HA_ERR_GENERIC;

  if ((snapshot.flags & CU_FLAG_HAS_DICT) && !m_header.field_desc.dictionary) return HA_ERR_GENERIC;

  if (bool(snapshot.flags & CU_FLAG_HAS_VARLEN) != bool(m_varlen_pool)) return HA_ERR_GENERIC;

  snapshot.bitpacked = (snapshot.flags & CU_FLAG_BITPACKED) != 0;
  if (snapshot.bitpacked) {
    // A packed payload replaces the slot array, so it is never compressed and
    // cannot coexist with the sections that describe slots.
    if (snapshot.flags & (CU_FLAG_COMPRESSED | CU_FLAG_HAS_VERSIONS | CU_FLAG_HAS_DICT | CU_FLAG_HAS_VARLEN))
      return HA_ERR_GENERIC;

    if (m_header.field_desc.encoding != Compress::ENCODING_TYPE::BITPACK) return HA_ERR_GENERIC;

    if (snapshot.compression_algorithm != static_cast<uint8_t>(CU_CompressAlgo::NONE)) return HA_ERR_GENERIC;
  }

  // Lengths
  if (!cis.read_pod(snapshot.pack_length)) return HA_ERR_GENERIC;

  if (!cis.read_pod(snapshot.slot_width)) return HA_ERR_GENERIC;

  if (!cis.read_pod(snapshot.uncompressed_bytes)) return HA_ERR_GENERIC;

  if (!cis.read_pod(snapshot.row_count)) return HA_ERR_GENERIC;

  if (expected_rows != SIZE_MAX && (snapshot.row_count != expected_rows || (snapshot.flags & CU_FLAG_HAS_VERSIONS)))
    return HA_ERR_GENERIC;

  // Zone map
  if (!cis.read_pod(snapshot.min_value)) return HA_ERR_GENERIC;

  if (!cis.read_pod(snapshot.max_value)) return HA_ERR_GENERIC;

  if (!cis.read_pod(snapshot.sum)) return HA_ERR_GENERIC;

  // Data payload
  if (!cis.read_pod(snapshot.payload_bytes)) return HA_ERR_GENERIC;

  // ---- Defensive boundary: validate every untrusted size before allocating. ----
  const size_t data_capacity = m_data_capacity.load(std::memory_order_acquire);
  if (snapshot.uncompressed_bytes > data_capacity) return HA_ERR_GENERIC;

  if (snapshot.payload_bytes > snapshot.uncompressed_bytes) return HA_ERR_GENERIC;

  if (!snapshot.bitpacked && !(snapshot.flags & CU_FLAG_COMPRESSED) &&
      (snapshot.payload_bytes != snapshot.uncompressed_bytes ||
       snapshot.compression_algorithm != static_cast<uint8_t>(CU_CompressAlgo::NONE)))
    return HA_ERR_GENERIC;

  if ((snapshot.flags & CU_FLAG_COMPRESSED) &&
      (snapshot.compression_algorithm == static_cast<uint8_t>(CU_CompressAlgo::NONE) || snapshot.payload_bytes == 0))
    return HA_ERR_GENERIC;

  if (snapshot.pack_length != m_header.field_desc.pack_length) return HA_ERR_GENERIC;

  if (snapshot.slot_width != m_header.field_desc.normalized_length) return HA_ERR_GENERIC;

  if (snapshot.slot_width == 0) {
    if (snapshot.uncompressed_bytes != 0 || snapshot.row_count != 0) return HA_ERR_GENERIC;
  } else {
    if (snapshot.uncompressed_bytes % snapshot.slot_width != 0 ||
        snapshot.row_count != snapshot.uncompressed_bytes / snapshot.slot_width)
      return HA_ERR_GENERIC;
  }

  if (enc > static_cast<uint8_t>(Compress::ENCODING_TYPE::BITPACK)) return HA_ERR_GENERIC;

  if (snapshot.compression_algorithm > static_cast<uint8_t>(CU_CompressAlgo::ZLIB)) return HA_ERR_GENERIC;

  snapshot.payload.resize(snapshot.payload_bytes);
  if (snapshot.payload_bytes > 0 && !cis.read(snapshot.payload.data(), snapshot.payload_bytes)) return HA_ERR_GENERIC;

  // Bit-packed section (optional)
  if (snapshot.bitpacked) {
    uint8_t bit_width{0};
    int64_t bias{0};
    if (!cis.read_pod(bit_width) || !cis.read_pod(bias)) return HA_ERR_GENERIC;

    if (bit_width == 0 || bit_width > Compress::BitPackedColumn::kMaxWidth) return HA_ERR_GENERIC;
    // The payload must cover exactly the codes of the rows it claims.
    if (snapshot.payload_bytes != Compress::BitPackedColumn::BytesFor(snapshot.row_count, bit_width))
      return HA_ERR_GENERIC;

    snapshot.bitpack_width = bit_width;
    snapshot.bitpack_bias = bias;
  }

  // Dictionary (optional)
  bool compare_dictionary{false};
  if (dictionaries && m_header.field_desc.dictionary) {
    {
      std::lock_guard lock(dictionaries->mutex);
      auto &state = dictionaries->states[m_header.field_desc.dictionary.get()];
      if (!state) state = std::make_shared<DictionaryRestoreContext::State>();
      snapshot.dictionary_state = state;
    }
    snapshot.dictionary_shared = true;
    snapshot.dictionary_lock = std::unique_lock(snapshot.dictionary_state->mutex);
    if (snapshot.dictionary_state->ready) {
      if (snapshot.dictionary_state->has_dictionary && !(snapshot.flags & CU_FLAG_HAS_DICT)) return HA_ERR_GENERIC;

      compare_dictionary = true;
      snapshot.dictionary_lock.unlock();
    }
  }

  if (snapshot.flags & CU_FLAG_HAS_DICT) {
    uint32_t entry_count{0};
    if (!cis.read_pod(entry_count)) return HA_ERR_GENERIC;

    if (entry_count > kMaxDictEntries) return HA_ERR_GENERIC;

    if (!compare_dictionary) {
      snapshot.dictionary_entries.resize(entry_count);
    }

    for (uint32_t i = 1; i < entry_count; ++i) {
      uint64_t vlen{0};
      if (!cis.read_pod(vlen)) return HA_ERR_GENERIC;

      if (vlen > kMaxVarlenValueLen) return HA_ERR_GENERIC;

      if (compare_dictionary) {
        const auto canonical = m_header.field_desc.dictionary->get_view(i);
        if (!canonical.data()) {
          auto &entry = snapshot.dictionary_extensions.emplace_back(i, std::string{});
          entry.second.resize(vlen);
          if (vlen && !cis.read(entry.second.data(), vlen)) return HA_ERR_GENERIC;
        } else {
          if (canonical.size() != vlen) return HA_ERR_GENERIC;

          char buffer[4096];
          for (size_t offset = 0; offset < vlen;) {
            const size_t count = std::min<size_t>(sizeof(buffer), vlen - offset);
            if (!cis.read(buffer, count) || std::memcmp(buffer, canonical.data() + offset, count))
              return HA_ERR_GENERIC;

            offset += count;
          }
        }
      } else if (vlen > 0) {
        snapshot.dictionary_entries[i].resize(vlen);
        if (!cis.read(&snapshot.dictionary_entries[i][0], vlen)) return HA_ERR_GENERIC;
      }
    }
  }

  // Version journal (optional)
  if (snapshot.flags & CU_FLAG_HAS_VERSIONS) {
    uint64_t vcnt{0};
    if (!cis.read_pod(vcnt)) return HA_ERR_GENERIC;

    if (vcnt > kMaxVersionEntries) return HA_ERR_GENERIC;

    snapshot.versions.resize(vcnt);
    for (auto &vr : snapshot.versions) {
      if (!cis.read_pod(vr.row_id)) return HA_ERR_GENERIC;

      if (!cis.read_pod(vr.txn_id)) return HA_ERR_GENERIC;

      if (!cis.read_pod(vr.scn)) return HA_ERR_GENERIC;

      if (!cis.read_pod(vr.val_len)) return HA_ERR_GENERIC;

      if (vr.val_len != UNIV_SQL_NULL && vr.val_len > kMaxVarlenValueLen) return HA_ERR_GENERIC;

      if (vr.val_len != UNIV_SQL_NULL && vr.val_len > 0) {
        vr.val_data.resize(vr.val_len);
        if (!cis.read(vr.val_data.data(), vr.val_len)) return HA_ERR_GENERIC;
      }
    }
  }

  if (snapshot.flags & CU_FLAG_HAS_VARLEN) {
    uint64_t vcnt{0};
    if (!cis.read_pod(vcnt)) return HA_ERR_GENERIC;

    if (vcnt > kMaxVarlenEntries) return HA_ERR_GENERIC;

    snapshot.varlen_values.resize(vcnt);
    for (auto &vr : snapshot.varlen_values) {
      if (!cis.read_pod(vr.row_id)) return HA_ERR_GENERIC;

      uint64_t vlen{0};
      if (!cis.read_pod(vlen)) return HA_ERR_GENERIC;

      if (vlen > VarlenDataPool::MAX_VARLEN_VALUE_SIZE) return HA_ERR_GENERIC;

      if (vlen > 0) {
        vr.val_data.resize(vlen);
        if (!cis.read(vr.val_data.data(), vlen)) return HA_ERR_GENERIC;
      }
    }
  }

  // Checksum verification
  uint32_t stored_crc{0};
  if (!in.read(reinterpret_cast<char *>(&stored_crc), sizeof(stored_crc))) return HA_ERR_GENERIC;

  if (cis.crc != stored_crc) {
    DBUG_PRINT("cu_deserialize", ("CRC mismatch: computed 0x%08x stored 0x%08x", cis.crc, stored_crc));
    return HA_ERR_GENERIC;
  }

  return ShannonBase::SHANNON_SUCCESS;
}

int CU::restore_snapshot(const DecodedSnapshot &snapshot) {
  // All checks passed — commit to live state
  std::lock_guard lock(m_data_mutex);
  // Snapshots carry canonical slot images, so a restored CU starts unpacked.
  m_packed = Compress::BitPackedColumn{};
  m_packed_rows = 0;

  // Ensure our buffer is large enough.
  if (snapshot.uncompressed_bytes > m_data_capacity.load(std::memory_order_relaxed)) {
    DBUG_PRINT("cu_deserialize",
               ("snapshot size %llu exceeds buffer capacity %llu", (unsigned long long)snapshot.uncompressed_bytes,
                (unsigned long long)m_data_capacity.load()));
    return HA_ERR_GENERIC;
  }

  // Decompress payload if needed before writing into m_data.
  bool snap_compressed = (snapshot.flags & CU_FLAG_COMPRESSED) != 0;

  if (snap_compressed) {
    auto snap_algo = static_cast<CU_CompressAlgo>(snapshot.compression_algorithm);
    auto *decomp = decompressor_for(snap_algo);

    std::string_view cv(reinterpret_cast<const char *>(snapshot.payload.data()), snapshot.payload_bytes);
    std::string plain = decomp->decompress(cv);
    if (plain.size() != static_cast<size_t>(snapshot.uncompressed_bytes)) return HA_ERR_GENERIC;

    std::memcpy(m_data.get(), plain.data(), snapshot.uncompressed_bytes);
  } else if (!snapshot.bitpacked) {
    std::memcpy(m_data.get(), snapshot.payload.data(), snapshot.payload_bytes);
  }

  if (snapshot.bitpacked) {
    // Install the stream and re-attach it over the whole buffer, so rows
    // appended after the restore keep packing. The bytes past the payload were
    // never written by the snapshot and must read as code 0.
    const size_t width = m_header.field_desc.normalized_length;
    const size_t stream_rows = width == 0 ? 0 : m_data_capacity.load(std::memory_order_relaxed) / width;
    const size_t stream_bytes = Compress::BitPackedColumn::BytesFor(stream_rows, snapshot.bitpack_width);
    if (stream_bytes < snapshot.payload_bytes || stream_bytes > m_data_capacity.load(std::memory_order_relaxed))
      return HA_ERR_GENERIC;

    if (snapshot.payload_bytes > 0) std::memcpy(m_data.get(), snapshot.payload.data(), snapshot.payload_bytes);
    if (stream_bytes > snapshot.payload_bytes)
      std::memset(m_data.get() + snapshot.payload_bytes, 0, stream_bytes - snapshot.payload_bytes);
    if (!m_packed.Attach(m_data.get(), stream_bytes, snapshot.bitpack_width, snapshot.bitpack_bias, stream_rows))
      return HA_ERR_GENERIC;

    m_packed_rows = static_cast<size_t>(snapshot.row_count);
  }

  // Mark uncompressed after loading (runtime can re-compress if desired).
  m_is_compressed.store(false, std::memory_order_release);
  m_original_data_size.store(snapshot.uncompressed_bytes, std::memory_order_relaxed);
  m_compressed_data_size.store(0, std::memory_order_relaxed);
  m_compress_algo_used.store(static_cast<uint8_t>(CU_CompressAlgo::NONE), std::memory_order_relaxed);

  // Restore zone-map statistics.
  m_header.field_desc.pack_length = static_cast<size_t>(snapshot.pack_length);
  m_header.field_desc.normalized_length = static_cast<size_t>(snapshot.slot_width);
  m_header.min_value.store(snapshot.min_value, std::memory_order_relaxed);
  m_header.max_value.store(snapshot.max_value, std::memory_order_relaxed);
  m_header.sum.store(snapshot.sum, std::memory_order_relaxed);

  if (!snapshot.dictionary_shared && (snapshot.flags & CU_FLAG_HAS_DICT) && m_header.field_desc.dictionary) {
    for (size_t i = 1; i < snapshot.dictionary_entries.size(); ++i) {
      const auto &val = snapshot.dictionary_entries[i];
      m_header.field_desc.dictionary->restore_entry(i, reinterpret_cast<const uchar *>(val.data()), val.size());
    }
  }

  // Restore version journal. serialize() flattens each row newest -> oldest;
  // create_version() pushes at the head, so replay in reverse to preserve the
  // original chain order.
  for (auto it = snapshot.versions.rbegin(); it != snapshot.versions.rend(); ++it) {
    const auto &vr = *it;
    const size_t logical_len = static_cast<size_t>(vr.val_len);
    const uchar *val_ptr = vr.val_len != UNIV_SQL_NULL && !vr.val_data.empty() ? vr.val_data.data() : nullptr;

    std::vector<uchar> old_slot(m_header.field_desc.normalized_length, 0);
    bool owns_varlen_ref{false};

    if (vr.val_len != UNIV_SQL_NULL) {
      if (m_varlen_pool) {
        if (!vr.val_data.empty()) {
          VarlenDataPool::VarlenReference ref{};
          if (!m_varlen_pool->allocate_in_pool(vr.val_data.data(), vr.val_data.size(), ref)) return HA_ERR_GENERIC;

          std::memcpy(old_slot.data(), &ref, std::min(sizeof(ref), old_slot.size()));
          owns_varlen_ref = !ref.is_inline() && ref.block_id != 0;
        }
      } else if (uses_dictionary_encoding()) {
        // Dictionary::store() should never receive a null pointer for a
        // non-NULL logical value, even when that value is the empty string.
        static const uchar kEmptyValue{0};
        const uchar *dict_value = val_ptr != nullptr ? val_ptr : &kEmptyValue;
        uint32 dict_id = m_header.field_desc.dictionary->store(dict_value, logical_len, m_header.field_desc.encoding);
        std::memcpy(old_slot.data(), &dict_id, sizeof(dict_id));
      } else if (val_ptr != nullptr && logical_len > 0) {
        std::memcpy(old_slot.data(), val_ptr, std::min(logical_len, old_slot.size()));
      }
    }

    m_version_manager->create_version(static_cast<row_id_t>(vr.row_id), static_cast<Transaction::ID>(vr.txn_id), vr.scn,
                                      val_ptr, logical_len, old_slot.data(), old_slot.size(), m_varlen_pool.get(),
                                      owns_varlen_ref);
  }

  if ((snapshot.flags & CU_FLAG_HAS_VARLEN) && m_varlen_pool) {
    for (const auto &vr : snapshot.varlen_values) {
      if (vr.row_id >= snapshot.row_count) return HA_ERR_GENERIC;

      uchar *slot = m_data.get() + static_cast<size_t>(vr.row_id) * m_header.field_desc.normalized_length;
      std::memset(slot, 0, m_header.field_desc.normalized_length);

      // An empty (non-NULL) string round-trips as a zeroed slot — a valid
      // INLINE VarlenReference with length 0.
      if (vr.val_data.empty()) continue;

      VarlenDataPool::VarlenReference new_ref;
      if (!m_varlen_pool->allocate_in_pool(vr.val_data.data(), vr.val_data.size(), new_ref)) return HA_ERR_GENERIC;

      std::memcpy(slot, &new_ref, std::min(sizeof(new_ref), m_header.field_desc.normalized_length));
    }
  }

  return ShannonBase::SHANNON_SUCCESS;
}

}  // namespace Imcs
}  // namespace ShannonBase
