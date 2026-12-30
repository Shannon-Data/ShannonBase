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
#ifndef __SHANNONBASE_JOIN_KEY_H__
#define __SHANNONBASE_JOIN_KEY_H__

#include <cstdint>
#include <cstring>
#include <memory>
#include <memory_resource>

#include "sql/field.h"
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/executor/iterators/iterator.h"
#include "storage/rapid_engine/utils/decimal_native.h"

namespace ShannonBase {
namespace Executor {
constexpr size_t kMaxDirectJoinKeyParts{4};
constexpr size_t kMaxBufferedJoinKeyParts{8};
// Canonical key: one type tag byte plus the sign-extended int64 value.
constexpr size_t kDirectJoinKeyCanonicalBytes = 1 + sizeof(int64_t);

struct DirectJoinKeyPart {
  const ColumnChunk *build_chunk{nullptr};
  const ColumnChunk *probe_chunk{nullptr};
  uint8_t width{0};
  uint8_t type{0};
  enum_field_types field_type{MYSQL_TYPE_NULL};
  bool decimal64{false};
};

enum class DirectJoinKeyStatus { OK = 0, NULL_KEY, ERROR };

// Join-key metadata for one fixed-width signed numeric, DATE or DECIMAL(<=18)
// field. More complex keys keep the scalar Item path.
inline bool BuildDirectJoinKeyPart(const Field *field, DirectJoinKeyPart *part) {
  if (field == nullptr || part == nullptr) return false;

  *part = DirectJoinKeyPart{};
  uint8_t width{0};
  bool decimal64{false};

  switch (field->type()) {
    case MYSQL_TYPE_TINY:
      if (field->is_unsigned()) return false;
      width = 1;
      break;
    case MYSQL_TYPE_SHORT:
      if (field->is_unsigned()) return false;
      width = 2;
      break;
    case MYSQL_TYPE_INT24:
      if (field->is_unsigned()) return false;
      width = 3;
      break;
    case MYSQL_TYPE_LONG:
      if (field->is_unsigned()) return false;
      width = 4;
      break;
    case MYSQL_TYPE_LONGLONG:
      if (field->is_unsigned()) return false;
      width = 8;
      break;
    case MYSQL_TYPE_DATE:
      if (field->real_type() != MYSQL_TYPE_NEWDATE) return false;
      width = 3;
      break;
    case MYSQL_TYPE_NEWDECIMAL: {
      if (field->is_unsigned()) return false;
      const auto *decimal = down_cast<const Field_new_decimal *>(field);
      if (decimal->precision == 0 || decimal->precision > 18) return false;
      width = Utils::Decimal::WidthForPrecision(decimal->precision);
      if (width == 0 || width > sizeof(int64_t)) return false;
      decimal64 = true;
    } break;
    default:
      return false;
  }

  part->width = width;
  part->type = static_cast<uint8_t>(field->type());
  part->field_type = field->type();
  part->decimal64 = decimal64;
  return true;
}

inline bool DirectJoinKeyFieldsCompatible(const Field *left, const Field *right) {
  if (left == nullptr || right == nullptr) return false;
  if (left->type() != right->type() || left->real_type() != right->real_type()) return false;
  if (left->is_unsigned() || right->is_unsigned()) return false;
  if (left->real_type() == MYSQL_TYPE_NEWDECIMAL) {
    const auto *lhs = down_cast<const Field_new_decimal *>(left);
    const auto *rhs = down_cast<const Field_new_decimal *>(right);
    if (lhs->precision != rhs->precision || lhs->decimals() != rhs->decimals()) return false;
  }
  return true;
}

// Caller has validated the chunk layout and row bounds.
inline DirectJoinKeyStatus DecodeDirectJoinKeyValueUnchecked(const ColumnChunk &chunk, size_t row,
                                                             const DirectJoinKeyPart &part, uint64_t *value) {
  if (chunk.nullable_fast(row)) return DirectJoinKeyStatus::NULL_KEY;
  const uchar *data = chunk.data_fast(row);
  switch (part.field_type) {
    case MYSQL_TYPE_TINY: {
      *value = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(data[0])));
      return DirectJoinKeyStatus::OK;
    }
    case MYSQL_TYPE_SHORT: {
      int16_t narrow{0};
      std::memcpy(&narrow, data, sizeof(narrow));
      *value = static_cast<uint64_t>(static_cast<int64_t>(narrow));
      return DirectJoinKeyStatus::OK;
    }
    case MYSQL_TYPE_INT24: {
      int32_t raw =
          static_cast<int32_t>(data[0]) | (static_cast<int32_t>(data[1]) << 8) | (static_cast<int32_t>(data[2]) << 16);
      if (raw & 0x800000) raw |= ~0xFFFFFF;
      *value = static_cast<uint64_t>(static_cast<int64_t>(raw));
      return DirectJoinKeyStatus::OK;
    }
    case MYSQL_TYPE_LONG: {
      int32_t narrow{0};
      std::memcpy(&narrow, data, sizeof(narrow));
      *value = static_cast<uint64_t>(static_cast<int64_t>(narrow));
      return DirectJoinKeyStatus::OK;
    }
    case MYSQL_TYPE_LONGLONG: {
      int64_t wide{0};
      std::memcpy(&wide, data, sizeof(wide));
      *value = static_cast<uint64_t>(wide);
      return DirectJoinKeyStatus::OK;
    }
    case MYSQL_TYPE_DATE: {
      *value = static_cast<uint64_t>(data[0]) | (static_cast<uint64_t>(data[1]) << 8) |
               (static_cast<uint64_t>(data[2]) << 16);
      return DirectJoinKeyStatus::OK;
    }
    case MYSQL_TYPE_NEWDECIMAL: {
      int64_t decoded{0};
      if (!part.decimal64 || !Utils::Decimal::Load64(data, part.width, &decoded)) return DirectJoinKeyStatus::ERROR;
      *value = static_cast<uint64_t>(decoded);
      return DirectJoinKeyStatus::OK;
    }
    default:
      return DirectJoinKeyStatus::ERROR;
  }
}

// A native-DECIMAL part can only decode CU-normalized slots, never a raw
// MySQL record-image chunk whose width happens to match the native slot width.
inline bool DirectJoinKeyChunkCompatible(const ColumnChunk &chunk, const DirectJoinKeyPart &part) {
  if (!chunk.valid() || chunk.width() != part.width) return false;

  return !(part.field_type == MYSQL_TYPE_NEWDECIMAL && part.decimal64 && !chunk.holds_native_slots());
}

inline DirectJoinKeyStatus DecodeDirectJoinKeyValue(const ColumnChunk &chunk, size_t row, const DirectJoinKeyPart &part,
                                                    uint64_t *value) {
  if (value == nullptr || row >= chunk.size() || !DirectJoinKeyChunkCompatible(chunk, part))
    return DirectJoinKeyStatus::ERROR;
  return DecodeDirectJoinKeyValueUnchecked(chunk, row, part, value);
}

inline uint64_t DirectJoinKeyBits(const DirectJoinKeyPart &part, uint64_t value) {
  if (part.width >= sizeof(uint64_t)) return value;
  return value & ((uint64_t{1} << (part.width * 8)) - 1);
}

inline size_t EncodeDirectJoinKeyCanonical(const DirectJoinKeyPart &part, uint64_t value, uint8_t *out) {
  out[0] = part.type;
  const int64_t canonical = static_cast<int64_t>(value);
  std::memcpy(out + 1, &canonical, sizeof(canonical));
  return kDirectJoinKeyCanonicalBytes;
}

// A single- and multi-part direct key hash agree because both fold the same
// (type tag, sign-extended value) pairs. The splitmix finalizer replaces
// XXH64 on the fixed 9-byte canonical part, which dominated wide join probes.
constexpr uint64_t kDirectJoinHashSeed{0x9e3779b97f4a7c15ULL};

inline uint64_t MixDirectJoinKeyPart(uint64_t hash, uint8_t type, uint64_t value) {
  uint64_t mixed = value ^ hash ^ (static_cast<uint64_t>(type) * 0xbf58476d1ce4e5b9ULL);
  mixed ^= mixed >> 30;
  mixed *= 0xbf58476d1ce4e5b9ULL;
  mixed ^= mixed >> 27;
  mixed *= 0x94d049bb133111ebULL;
  return mixed ^ (mixed >> 31);
}

inline uint64_t HashCanonicalDirectJoinKey(const uint8_t *canonical, size_t length) {
  uint64_t hash{kDirectJoinHashSeed};
  for (size_t offset = 0; offset + kDirectJoinKeyCanonicalBytes <= length; offset += kDirectJoinKeyCanonicalBytes) {
    int64_t value{0};
    std::memcpy(&value, canonical + offset + 1, sizeof(value));
    hash = MixDirectJoinKeyPart(hash, canonical[offset], static_cast<uint64_t>(value));
  }
  return hash;
}

struct DictionaryStringJoinKeyPart {
  const ColumnChunk *build_chunk{nullptr};
  const ColumnChunk *probe_chunk{nullptr};
  std::shared_ptr<Compress::Dictionary> build_dictionary;
  std::shared_ptr<Compress::Dictionary> probe_dictionary;
  const CHARSET_INFO *collation{nullptr};
  size_t max_character_length{0};
  bool use_padding{false};
};

struct BufferedJoinKeyPart {
  bool is_string{false};
  DirectJoinKeyPart direct;
  DictionaryStringJoinKeyPart string_part;
};

// Caches each dictionary code's collation-transformed bytes once per execution.
class DictionaryJoinKeyCache {
 public:
  explicit DictionaryJoinKeyCache(std::pmr::memory_resource *memory)
      : m_offsets(memory), m_lengths(memory), m_arena(memory), m_decode(memory), m_encoded(memory) {}

  void Clear() {
    m_offsets.clear();
    m_lengths.clear();
    m_arena.clear();
    m_decode.clear();
    m_encoded.clear();
    m_max_length = 0;
  }

  bool Resolve(uint32_t code, const Compress::Dictionary &dictionary, const CHARSET_INFO *collation,
               size_t max_character_length, bool use_padding, uint32_t *offset, uint32_t *length);

  bool Lookup(uint32_t code, uint32_t *offset, uint32_t *length) const {
    if (offset == nullptr || length == nullptr || code >= m_offsets.size() || m_offsets[code] == UINT32_MAX)
      return false;
    *offset = m_offsets[code];
    *length = m_lengths[code];
    return true;
  }

  size_t max_length() const { return m_max_length; }

  const uint8_t *bytes(uint32_t offset) const { return m_arena.data() + offset; }

 private:
  std::pmr::vector<uint32_t> m_offsets;
  std::pmr::vector<uint32_t> m_lengths;
  std::pmr::vector<uchar> m_arena;
  std::pmr::vector<uchar> m_decode;
  std::pmr::vector<uchar> m_encoded;
  size_t m_max_length{0};
};
}  // namespace Executor
}  // namespace ShannonBase
#endif
