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

   Copyright (c) 2023, 2024, Shannon Data AI and/or its affiliates.

   The fundmental code for imcs. Rapid Table.
*/

/**DataTable to mock a table hehaviors. We can use a DataTable to open the IMCS
 * with sepecific table information. After the Cu belongs to this table were found
 * , we can use this DataTable object to read/write, etc., just like a normal innodb
 * table.
 */
#include "storage/rapid_engine/imcs/table.h"
#include "scope_guard.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <numeric>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_map>

#include "sql/field.h"  //field
#include "sql/key.h"    //COPY_KEY
#include "sql/table.h"  //TABLE
#include "storage/innobase/include/mach0data.h"
#include "storage/innobase/include/univ.i"  //ut_a

#include "storage/innobase/handler/ha_innodb.h"

#include "storage/rapid_engine/imcs/index/encoder.h"
#include "storage/rapid_engine/imcs/index/iterator.h"
#include "storage/rapid_engine/imcs/index/key_codec.h"
#include "storage/rapid_engine/imcs/table0persistence.h"
#include "storage/rapid_engine/include/rapid_const.h"  // INVALID_ROW_ID
#include "storage/rapid_engine/include/rapid_context.h"
#include "storage/rapid_engine/populate/log_copy_info.h"
#include "storage/rapid_engine/recovery/recovery.h"
#include "storage/rapid_engine/utils/memory_pool.h"  //Blob
#include "storage/rapid_engine/utils/utils.h"        //Blob

namespace ShannonBase {
// global memory pool

namespace Imcs {
// Out-of-line special members of FieldMetadata, defined here because this TU has
// the complete ColumnStatistics (table.h -> cu.h -> col0stats.h). Defining them
// in the header would force every includer of table0meta.h to see that type.
FieldMetadata::~FieldMetadata() = default;
FieldMetadata::FieldMetadata(FieldMetadata &&) noexcept = default;
FieldMetadata &FieldMetadata::operator=(FieldMetadata &&) noexcept = default;

namespace {

bool record_applied_imcu(const Rapid_load_context *context, const std::shared_ptr<Imcu> &imcu) {
  if (!context->m_detached_row_image) return true;

  return Populate::PropagationTransactionTracker::instance().on_imcu_applied(context->m_extra_info.m_trxid,
                                                                             context->m_table_id, imcu);
}

// Last-resort guard for the shared Field clones, used only when a thread
// cannot allocate its own copy (see ThreadLocalKeyField below). A mutex per
// key part would not do: the same Field is referenced by every index that
// includes that column.
std::mutex &KeyCodecFieldMutex() {
  static std::mutex mutex;
  return mutex;
}

/*
  Per-thread Field instances for key encoding.

  get_key_image() reads through Field::ptr, so producing a key from a row
  image means repointing the Field at that image. TableMetadata::fields holds
  one clone per column shared by every thread that touches the table, so that
  repointing used to be serialized on a single process-global mutex -- one
  acquisition per row per key part, which put every row of every parallel
  SECONDARY_LOAD and every propagated INSERT/UPDATE in the server through the
  same lock, and made rapid_parallel_load_max largely decorative.

  Giving each thread its own clone removes the shared mutable state instead of
  guarding it. The cache is keyed by the source Field pointer, which is only
  meaningful for as long as the owning RpdTable holds its MEM_ROOT alive; that
  destructor bumps the epoch below so threads discard their clones rather than
  matching a recycled address.
*/
std::atomic<uint64_t> g_key_field_epoch{0};

Field *ThreadLocalKeyField(Field *field) {
  struct KeyFieldCache {
    MEM_ROOT mem_root{PSI_NOT_INSTRUMENTED, 8192};
    std::unordered_map<const Field *, Field *> clones;
    uint64_t epoch{0};
  };

  static SHANNON_THREAD_LOCAL KeyFieldCache cache;

  const uint64_t epoch = g_key_field_epoch.load(std::memory_order_acquire);
  if (cache.epoch != epoch) {
    cache.clones.clear();
    cache.mem_root.Clear();
    cache.epoch = epoch;
  }

  auto it = cache.clones.find(field);
  if (it != cache.clones.end()) return it->second;

  Field *clone = field->clone(&cache.mem_root);
  if (clone == nullptr) return nullptr;

  cache.clones.emplace(field, clone);
  return clone;
}

size_t MaterializeFieldKeyImage(Field *field, const uchar *source, uchar *dst, uint length) {
  if (field == nullptr || source == nullptr || dst == nullptr || length == 0) return 0;

  Field *local = ThreadLocalKeyField(field);
  if (local != nullptr) {
    uchar *old_ptr = local->field_ptr();
    local->set_field_ptr(const_cast<uchar *>(source));
    const size_t written = local->get_key_image(dst, length, Field::itRAW);
    local->set_field_ptr(old_ptr);
    return written;
  }

  // Clone allocation failed. Fall back to the shared Field under the global
  // mutex rather than returning a short key, which the caller would encode as
  // a valid-but-wrong index entry.
  std::lock_guard<std::mutex> guard(KeyCodecFieldMutex());
  uchar *old_ptr = field->field_ptr();
  field->set_field_ptr(const_cast<uchar *>(source));
  const size_t written = field->get_key_image(dst, length, Field::itRAW);
  field->set_field_ptr(old_ptr);
  return written;
}

}  // namespace

void Index::RapidKeyCodec::PatchDetachedOffPagePointers(const Rapid_load_context *context, const TableMetadata &meta,
                                                        uchar *rowdata, bool use_offpage_data1) {
  if (context == nullptr || !context->m_detached_row_image || rowdata == nullptr) return;

  const auto *offpage = use_offpage_data1 ? context->m_offpage_data1 : context->m_offpage_data0;
  if (offpage == nullptr || offpage->empty()) return;

  for (const auto &[col_idx, payload] : *offpage) {
    if (col_idx >= meta.fields.size()) continue;

    Field *field = meta.fields[col_idx].source_fld;
    if (field == nullptr || !Utils::Util::is_off_page(field)) continue;

    // A NULL column carries no payload and its slot is not read.
    if (field->is_nullable()) {
      const ulong null_byte = rowdata[meta.null_byte_offsets[col_idx]];
      if ((null_byte & meta.null_bitmasks[col_idx]) != 0) continue;
    }

    auto *blob = down_cast<Field_blob *>(field);
    const uint pack_len = blob->pack_length_no_ptr();
    uchar *slot = rowdata + meta.col_offsets[col_idx];
    const uchar *data = payload.second.get();

    // store_length() only formats bytes at the address given; it does not
    // touch the Field, so sharing source_fld across threads is safe here.
    blob->store_length(slot, pack_len, static_cast<uint32>(payload.first));
    std::memcpy(slot + pack_len, &data, sizeof(data));
  }
}

bool Index::RapidKeyCodec::IsCollatedTextField(const Field *field) {
  if (field == nullptr) return false;

  if (field->real_type() == MYSQL_TYPE_ENUM || field->real_type() == MYSQL_TYPE_SET) return false;

  switch (field->type()) {
    case MYSQL_TYPE_STRING:
    case MYSQL_TYPE_VAR_STRING:
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_LONG_BLOB:
    case MYSQL_TYPE_BLOB:
      return true;
    default:
      return false;
  }
}

bool Index::RapidKeyCodec::IsBlobField(const Field *field) {
  if (field == nullptr) return false;

  switch (field->type()) {
    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_LONG_BLOB:
    case MYSQL_TYPE_BLOB:
      return true;
    default:
      return false;
  }
}

uint32 Index::RapidKeyCodec::PrefixCharacters(const Field *field, uint16_t part_length) {
  if (field == nullptr || part_length == 0) return 0;

  const CHARSET_INFO *cs = field->charset();
  const uint mbmaxlen = (cs != nullptr && cs->mbmaxlen != 0) ? cs->mbmaxlen : 1;
  return std::max<uint32>(1, static_cast<uint32>(part_length / mbmaxlen));
}

bool Index::RapidKeyCodec::TransformCollation(const ArtKeyPartDescriptor &part, const uchar *src, size_t src_len,
                                              KeyBuffer *out) {
  if (part.source_field == nullptr || src == nullptr || out == nullptr) return false;

  const CHARSET_INFO *cs = part.source_field->charset();
  if (cs == nullptr || cs->coll == nullptr || cs->coll->strnxfrm == nullptr || part.encoded_capacity == 0) return false;

  // strnxfrm() requires that the source contain at most num_codepoints.  MySQL
  // KEY_PART_INFO::length is a maximum byte length, so trim at a character
  // boundary before asking the collation for the canonical weights.
  const uint32 max_chars = std::max<uint32>(1, part.prefix_characters);
  const uchar *end = src + src_len;
  size_t trimmed_len = static_cast<size_t>(my_charpos(cs, src, end, max_chars));
  trimmed_len = std::min(trimmed_len, src_len);

  size_t capacity = part.encoded_capacity;
  if (capacity & 1U) ++capacity;  // strnxfrm() requires an even destination size.
  out->assign(capacity, 0);
  const size_t written = cs->coll->strnxfrm(cs, out->data(), capacity, max_chars, src, trimmed_len, 0);
  if (written > capacity) return false;

  out->resize(written);
  return true;
}

bool Index::RapidKeyCodec::EncodeSortableValue(const ArtKeyPartDescriptor &part, const uchar *source,
                                               bool db_low_byte_first, bool row_image, KeyBuffer *out) {
  Field *field = part.source_field;
  const uint16_t length = static_cast<uint16_t>(part.payload_length);
  if (field == nullptr || source == nullptr || out == nullptr || length == 0) return false;

  out->assign(length, 0);

  // part.field_type/part.is_unsigned were resolved by CompilePart(); this path
  // runs per lookup, so it must not go back through Field's virtual interface.
  const bool is_unsigned = part.is_unsigned;
  const auto numeric = [&](auto tag) {
    using V = decltype(tag);
    return Utils::Util::get_field_numeric_typed<V>(field, part.field_type, is_unsigned, source, nullptr,
                                                   db_low_byte_first);
  };

  switch (part.field_type) {
    case MYSQL_TYPE_TINY:
      if (length != sizeof(uint8_t)) return false;

      if (is_unsigned) {
        Encoder<uint8_t>::Encode(numeric(uint8_t{}), out->data());
      } else {
        Encoder<int8_t>::Encode(numeric(int8_t{}), out->data());
      }

      return true;

    case MYSQL_TYPE_SHORT:
      if (length != sizeof(uint16_t)) return false;

      if (is_unsigned) {
        Encoder<uint16_t>::Encode(numeric(uint16_t{}), out->data());
      } else {
        Encoder<int16_t>::Encode(numeric(int16_t{}), out->data());
      }

      return true;

    case MYSQL_TYPE_LONG:
      if (length != sizeof(uint32_t)) return false;

      if (is_unsigned) {
        Encoder<uint32_t>::Encode(numeric(uint32_t{}), out->data());
      } else {
        Encoder<int32_t>::Encode(numeric(int32_t{}), out->data());
      }

      return true;

    case MYSQL_TYPE_LONGLONG:
      if (length != sizeof(uint64_t)) return false;

      if (is_unsigned) {
        Encoder<uint64_t>::Encode(numeric(uint64_t{}), out->data());
      } else {
        Encoder<int64_t>::Encode(numeric(int64_t{}), out->data());
      }

      return true;

    case MYSQL_TYPE_FLOAT: {
      if (length != sizeof(float)) return false;

      Encoder<float>::Encode(static_cast<float>(numeric(double{})), out->data());
      return true;
    }

    case MYSQL_TYPE_DOUBLE: {
      if (length != sizeof(double)) return false;

      Encoder<double>::Encode(numeric(double{}), out->data());
      return true;
    }

    case MYSQL_TYPE_NEWDECIMAL:
    case MYSQL_TYPE_DECIMAL:
      if (!row_image) {
        std::memcpy(out->data(), source, length);
        return true;
      } else {
        // Decimal is the only ordered numeric path that still needs Field to
        // materialize the exact MySQL key image.
        return MaterializeFieldKeyImage(field, source, out->data(), length) == length;
      }

    default:
      return false;
  }
}

bool Index::RapidKeyCodec::CompilePart(ArtKeyPartDescriptor *part, ArtKeyMode *index_mode) {
  if (part == nullptr || index_mode == nullptr || part->source_field == nullptr || part->payload_length == 0 ||
      part->store_length == 0) {
    return false;
  }

  Field *field = part->source_field;
  part->codec = ArtKeyPartCodec::KEY_IMAGE;
  part->field_type = field->type();
  part->is_unsigned = field->is_unsigned();
  part->prefix_characters = 0;
  part->encoded_capacity = part->store_length - (part->nullable ? 1U : 0U);
  if (part->encoded_capacity == 0) return false;

  if (IsCollatedTextField(field) && field->real_type() != MYSQL_TYPE_JSON) {
    const CHARSET_INFO *cs = field->charset();
    // A raw string key image is not an equality key for non-binary collations
    // (for example 'a' and 'A' may compare equal). Fail closed instead of
    // silently creating an ART that can miss SQL-equal values.
    if (cs == nullptr || cs->coll == nullptr || cs->coll->strnxfrm == nullptr || cs->coll->strnxfrmlen == nullptr) {
      return false;
    }

    part->codec = ArtKeyPartCodec::COLLATION_WEIGHT;
    part->prefix_characters = PrefixCharacters(field, static_cast<uint16_t>(part->payload_length));
    part->encoded_capacity = cs->coll->strnxfrmlen(cs, part->payload_length);
    if (part->encoded_capacity & 1U) ++part->encoded_capacity;

    return part->encoded_capacity != 0;
  }

  const bool full_width = !part->variable_length && part->payload_length == field->pack_length();
  switch (part->field_type) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG:
    case MYSQL_TYPE_FLOAT:
    case MYSQL_TYPE_DOUBLE:
    case MYSQL_TYPE_NEWDECIMAL:
    case MYSQL_TYPE_DECIMAL:
      if (full_width) {
        part->codec = ArtKeyPartCodec::SORTABLE_VALUE;
        part->encoded_capacity = part->payload_length;
        return true;
      }

      break;
    default:
      break;
  }

  // KEY_IMAGE is the thin exact-only fallback: row-build materializes MySQL's
  // key image and handler lookup consumes the same bytes. It is deliberately
  // not promoted to ordered/range access until that type has an audited codec.
  *index_mode = ArtKeyMode::EXACT;
  return true;
}

void Index::RapidKeyCodec::AppendPart(const KeyBuffer &part_bytes, bool is_null, bool descending, KeyBuffer *out) {
  if (out == nullptr) return;

  const size_t begin = out->size();
  const size_t width = 1 + (is_null ? 0 : part_bytes.size() * 2 + 1);
  out->resize(begin + width);

  // DESC is the bitwise NOT of the ASC part, so XOR it in as the bytes are
  // written rather than walking the part a second time.
  const uchar mask = descending ? 0xFF : 0x00;
  uchar *p = out->data() + begin;
  *p++ = static_cast<uchar>((is_null ? 0x00 : 0x01) ^ mask);
  if (!is_null) {
    for (uchar b : part_bytes) {
      *p++ = static_cast<uchar>(0x01 ^ mask);
      *p++ = static_cast<uchar>(b ^ mask);
    }

    *p++ = mask;
  }
}

bool Index::RapidKeyCodec::EncodeRowPart(const ArtIndexDescriptor &index_desc, size_t part_no, const uchar *source,
                                         KeyBuffer *part_bytes) {
  if (part_no >= index_desc.parts.size() || source == nullptr || part_bytes == nullptr) return false;

  const auto &part = index_desc.parts[part_no];
  Field *field = part.source_field;
  if (field == nullptr) return false;

  switch (part.codec) {
    case ArtKeyPartCodec::SORTABLE_VALUE:
      return EncodeSortableValue(part, source, index_desc.db_low_byte_first, true, part_bytes);

    case ArtKeyPartCodec::COLLATION_WEIGHT: {
      const uchar *data = source;
      size_t data_len{0};

      if (field->type() == MYSQL_TYPE_VARCHAR || field->type() == MYSQL_TYPE_VAR_STRING) {
        const uint len_bytes = field->get_length_bytes();
        if (len_bytes == 1) {
          data_len = static_cast<size_t>(source[0]);
        } else {
          data_len = static_cast<size_t>(uint2korr(source));
        }

        data = source + len_bytes;
      } else if (IsBlobField(field)) {
        // Blob row storage contains a pointer; ask Field only to produce its
        // ordinary MySQL key image, then feed those bytes into the same stateless
        // collation transform used by handler keys.
        KeyBuffer image(part.payload_length + HA_KEY_BLOB_LENGTH, 0);
        const size_t written = MaterializeFieldKeyImage(field, source, image.data(), part.payload_length);
        if (image.size() < HA_KEY_BLOB_LENGTH) return false;

        data_len = std::min<size_t>(uint2korr(image.data()), part.payload_length);
        if (written > 0) data_len = std::min(data_len, written);

        data = image.data() + HA_KEY_BLOB_LENGTH;
        return TransformCollation(part, data, data_len, part_bytes);
      } else {
        data_len = std::min<size_t>(field->pack_length(), part.payload_length);
      }

      return TransformCollation(part, data, data_len, part_bytes);
    }

    case ArtKeyPartCodec::KEY_IMAGE: {
      part_bytes->assign(part.encoded_capacity, 0);
      const size_t written = MaterializeFieldKeyImage(field, source, part_bytes->data(), part.payload_length);
      // Keep the compiled MySQL key-image width, including any varlen framing
      // and padding, so the handler-side full key image normalizes identically.
      if (!part.variable_length && written != part.payload_length) return false;

      return true;
    }
  }

  return false;
}

bool Index::RapidKeyCodec::EncodeSearchPart(const ArtIndexDescriptor &index_desc, size_t part_no, const uchar *source,
                                            uint source_len, KeyBuffer *part_bytes) {
  if (part_no >= index_desc.parts.size() || source == nullptr || part_bytes == nullptr) return false;

  const auto &part = index_desc.parts[part_no];
  Field *field = part.source_field;
  if (field == nullptr) return false;

  switch (part.codec) {
    case ArtKeyPartCodec::SORTABLE_VALUE:
      if (source_len < part.payload_length) return false;

      return EncodeSortableValue(part, source, index_desc.db_low_byte_first, false, part_bytes);

    case ArtKeyPartCodec::COLLATION_WEIGHT: {
      const uchar *data = source;
      size_t data_len = source_len;
      if (part.variable_length) {
        if (source_len < HA_KEY_BLOB_LENGTH) return false;

        data_len = std::min<size_t>(uint2korr(source), source_len - HA_KEY_BLOB_LENGTH);
        data_len = std::min<size_t>(data_len, part.payload_length);
        data = source + HA_KEY_BLOB_LENGTH;
      } else {
        data_len = std::min<size_t>(data_len, part.payload_length);
      }

      return TransformCollation(part, data, data_len, part_bytes);
    }

    case ArtKeyPartCodec::KEY_IMAGE:
      part_bytes->assign(source, source + source_len);
      return true;
  }

  return false;
}

namespace {
/**
  Scratch for one key part, reused across calls on this thread.

  A point lookup encodes one or two key parts and throws the buffer away. Both
  encoders are static, so the buffer cannot hang off an index or a cursor; a
  thread-local keeps the capacity without a heap allocation per lookup. Neither
  encoder recurses, so a single buffer per thread is enough.
*/
Index::RapidKeyCodec::KeyBuffer &PartScratch() {
  static SHANNON_THREAD_LOCAL Index::RapidKeyCodec::KeyBuffer buffer;
  buffer.clear();
  return buffer;
}
}  // namespace

bool Index::RapidKeyCodec::EncodeRowKey(const ArtIndexDescriptor &index_desc, const uchar *rowdata,
                                        const ulong *col_offsets, const ulong *null_byte_offsets,
                                        const ulong *null_bitmasks, KeyBuffer *out) {
  if (rowdata == nullptr || col_offsets == nullptr || null_byte_offsets == nullptr || null_bitmasks == nullptr ||
      out == nullptr) {
    return false;
  }

  out->clear();
  out->reserve(index_desc.max_art_key_length);
  KeyBuffer &part_bytes = PartScratch();

  for (size_t part_no = 0; part_no < index_desc.parts.size(); ++part_no) {
    const auto &part = index_desc.parts[part_no];
    const uint32 field_index = part.field_index;

    bool is_null{false};
    if (part.nullable) {
      const ulong null_byte = rowdata[null_byte_offsets[field_index]];
      is_null = (null_byte & null_bitmasks[field_index]) != 0;
    }

    part_bytes.clear();
    if (!is_null && !EncodeRowPart(index_desc, part_no, rowdata + col_offsets[field_index], &part_bytes)) return false;

    AppendPart(part_bytes, is_null, part.descending, out);
  }

  return !out->empty();
}

bool Index::RapidKeyCodec::RequiredSearchImageLength(const ArtIndexDescriptor &index_desc, const uchar *mysql_key,
                                                     uint mysql_key_len, uint *image_len) {
  if (mysql_key == nullptr || image_len == nullptr || mysql_key_len == 0 || mysql_key_len > index_desc.key_length) {
    return false;
  }

  uint required{0}, expected_offset{0};
  size_t touched_parts{0};

  for (size_t part_no = 0; part_no < index_desc.parts.size(); ++part_no) {
    const auto &part = index_desc.parts[part_no];
    if (part.mysql_key_offset != expected_offset || part.store_length == 0) return false;

    expected_offset += part.store_length;
    if (expected_offset > index_desc.key_length) return false;

    // Same participation test as key_cmp(): key_length is checked only at the
    // beginning of a KEY_PART_INFO. Once this byte is in range, Field::key_cmp()
    // defines how many bytes of this part are actually inspected.
    if (part.mysql_key_offset >= mysql_key_len) break;

    ++touched_parts;

    bool next_part_touched{false};
    if (part_no + 1 < index_desc.parts.size()) {
      next_part_touched = index_desc.parts[part_no + 1].mysql_key_offset < mysql_key_len;
    }

    const uchar *source = mysql_key + part.mysql_key_offset;
    uint part_required{0}, framing{0};
    bool is_null{false};

    if (part.nullable) {
      // key_cmp() always reads the NULL marker first. A NULL part needs no
      // payload bytes unless a following key part also participates.
      framing = 1;
      part_required = 1;
      is_null = source[0] != 0;
      ++source;
    }

    if (!is_null) {
      if (part.variable_length) {
        // MySQL handler key images for VARCHAR/BLOB-family key parts use the
        // fixed HA_KEY_BLOB_LENGTH (2-byte) length prefix. Field::key_cmp()
        // reads exactly that prefix plus the encoded payload, not the unused
        // zero-padding at the tail of store_length.
        const uint payload_capacity = part.store_length - framing;
        if (payload_capacity < HA_KEY_BLOB_LENGTH) return false;

        const uint data_len = static_cast<uint>(uint2korr(source));
        if (data_len > part.payload_length || HA_KEY_BLOB_LENGTH + data_len > payload_capacity) return false;

        part_required = framing + HA_KEY_BLOB_LENGTH + data_len;
      } else {
        // Fixed-width Field::key_cmp() consumes the full key-part image.
        part_required = part.store_length;
      }
    }

    // To reach a following participating part, the backing image necessarily
    // spans this part's complete store_length even if this part is NULL or a
    // compact variable-length image.
    if (next_part_touched) part_required = part.store_length;

    required = std::max(required, part.mysql_key_offset + part_required);
  }

  if (touched_parts == 0 || required == 0 || required > index_desc.key_length) return false;

  *image_len = required;
  return true;
}

bool Index::RapidKeyCodec::EncodeSearchKey(const ArtIndexDescriptor &index_desc, const uchar *mysql_key,
                                           uint logical_key_len, uint backing_image_len, KeyBuffer *out) {
  if (mysql_key == nullptr || out == nullptr || logical_key_len == 0 || logical_key_len > index_desc.key_length ||
      backing_image_len == 0 || backing_image_len > index_desc.key_length) {
    return false;
  }

  out->clear();
  out->reserve(index_desc.max_art_key_length);
  KeyBuffer &part_bytes = PartScratch();
  size_t encoded_parts{0};

  for (size_t part_no = 0; part_no < index_desc.parts.size(); ++part_no) {
    const auto &part = index_desc.parts[part_no];

    // MySQL's logical key length decides whether this KEY_PART_INFO
    // participates in the comparison. Do not substitute the amount of backing
    // storage copied for that semantic boundary.
    if (part.mysql_key_offset >= logical_key_len) break;

    // The handler may expand the start key through keypart_map, while a copied
    // final VARCHAR/BLOB range boundary may contain only length-prefix+payload.
    // Never read beyond the actual backing image in either case.
    if (part.mysql_key_offset >= backing_image_len) return false;

    const uint part_end = part.mysql_key_offset + part.store_length;
    const bool logical_complete_part = part_end <= logical_key_len;
    if (!logical_complete_part && part.codec != ArtKeyPartCodec::COLLATION_WEIGHT) {
      // A compact final collation endpoint is self-describing through its
      // handler length prefix. Numeric/raw partial parts are not.
      return false;
    }

    const uchar *source = mysql_key + part.mysql_key_offset;
    uint source_len = std::min<uint>(part.store_length, backing_image_len - part.mysql_key_offset);
    bool is_null{false};
    if (part.nullable) {
      if (source_len == 0) return false;

      is_null = source[0] != 0;
      ++source;
      --source_len;
    }

    part_bytes.clear();
    if (!is_null && !EncodeSearchPart(index_desc, part_no, source, source_len, &part_bytes)) return false;

    AppendPart(part_bytes, is_null, part.descending, out);
    ++encoded_parts;
  }

  return encoded_parts != 0 && !out->empty();
}

RpdTable::~RpdTable() {
  // The Field clones in m_metadata die with m_mem_root below. ThreadLocalKeyField()
  // caches per-thread copies keyed by those pointers, so retire every cache
  // rather than let a later table reuse an address and match a stale entry.
  g_key_field_epoch.fetch_add(1, std::memory_order_acq_rel);
}

RpdTable::RpdTable(const TABLE *&mysql_table, const TableConfig &config)
    : m_mem_root(std::make_unique<MEM_ROOT>()), m_source_table(mysql_table) {
  m_memory_pool = ShannonBase::Utils::MemoryPool::create_from_parent(
      ShannonBase::shannon_rpd_memory_pool(),
      config.tenant_name + "." + mysql_table->s->db.str + "." + mysql_table->s->table_name.str,
      config.max_table_mem_size);
  m_metadata.db_name = mysql_table->s->db.str;
  m_metadata.table_name = mysql_table->s->table_name.str;
  m_metadata.table_id = mysql_table->file->get_table_id();
  m_metadata.rows_per_imcu = config.rows_per_imcu;
  DBUG_EXECUTE_IF("rapid_finalize_small_imcus", { m_metadata.rows_per_imcu = 4; });

  // from MySQL TABLE get fields infor.
  m_metadata.db_low_byte_first = mysql_table->s->db_low_byte_first;
  m_metadata.num_columns = mysql_table->s->fields;
  m_metadata.col_offsets.resize(m_metadata.num_columns);
  m_metadata.null_byte_offsets.resize(m_metadata.num_columns);
  m_metadata.null_bitmasks.resize(m_metadata.num_columns);

  m_metadata.fields.reserve(m_metadata.num_columns);
  for (uint32 ind = 0; ind < m_metadata.num_columns; ind++) {
    Field *field = mysql_table->field[ind];

    m_metadata.col_offsets[ind] = field->offset(mysql_table->record[0]);
    if (field->is_nullable()) {
      m_metadata.null_byte_offsets[ind] = field->null_offset();
      m_metadata.null_bitmasks[ind] = field->null_bit;
    }

    std::string comment;
    if (field->comment.str && field->comment.length > 0) {
      comment = std::string(field->comment.str, field->comment.length);
      std::transform(comment.begin(), comment.end(), comment.begin(), ::toupper);
    }

    Compress::ENCODING_TYPE encoding{Compress::ENCODING_TYPE::NONE};
    const char *const patt_str = "RAPID_COLUMN\\s*=\\s*ENCODING\\s*=\\s*(SORTED|VARLEN|BITPACK)";
    std::regex column_encoding_patt(patt_str, std::regex_constants::nosubs | std::regex_constants::icase);

    if (std::regex_search(comment, column_encoding_patt)) {
      if (comment.find("SORTED") != std::string::npos)
        encoding = Compress::ENCODING_TYPE::SORTED;
      else if (comment.find("VARLEN") != std::string::npos)
        encoding = Compress::ENCODING_TYPE::VARLEN;
      else if (comment.find("BITPACK") != std::string::npos)
        encoding = Compress::ENCODING_TYPE::BITPACK;
    }

    FieldMetadata fm;
    fm.source_fld = field->clone(m_mem_root.get());
    fm.field_id = ind;
    fm.field_name = (field->field_name && field->field_name[0] != '\0') ? std::string(field->field_name) : "unknown";
    fm.type = field->type();
    fm.pack_length = field->pack_length();
    fm.normalized_length = Utils::Util::normalized_length(field);
    fm.nullable = field->is_nullable();
    fm.is_key = field->is_flag_set(PRI_KEY_FLAG);
    fm.is_secondary_field = !field->is_flag_set(NOT_SECONDARY_FLAG);
    fm.compression_level = Compress::COMPRESS_LEVEL::DEFAULT;
    fm.encoding = encoding;
    fm.charset = field->charset();
    fm.dictionary = (is_string_type(field->type()) && !Utils::Util::is_off_page(field) &&
                     field->real_type() != MYSQL_TYPE_ENUM && field->real_type() != MYSQL_TYPE_SET)
                        ? std::make_shared<Compress::Dictionary>(encoding)
                        : nullptr;
    fm.global_min = 0.0;
    fm.global_max = 0.0;
    fm.distinct_count = 0;
    fm.null_ratio = 0.0;
    fm.statistics = std::make_unique<ColumnStatistics>(ind, field->field_name, field->type());
    m_metadata.fields.emplace_back(std::move(fm));
  }
}

Table::Table(const TABLE *&mysql_table, const TableConfig &config) : RpdTable(mysql_table, config) {
  // create intial IMCU
  create_initial_imcu();

  // Wire the shared checkpoint and volatile-notification manager.
  Recovery::RecoveryManager *rmgr{nullptr};
  if (auto *sched = Recovery::CheckpointScheduler::global(); sched && (rmgr = sched->recovery_manager())) {
    m_recovery_manager = rmgr->table_manager(m_metadata.db_name, m_metadata.table_name);
  }
}

Table::~Table() {
  std::scoped_lock lk(m_table_mutex);
  m_imcus.clear();
  m_imcu_index.clear();
  if (m_memory_pool) m_memory_pool.reset();
}

int Table::build_user_defined_index_memo(const Rapid_load_context *context) {
  auto source = context->m_table;

  m_art_index_descriptors.clear();
  m_art_index_descriptors.reserve(source->s->keys);

  for (auto ind = 0u; ind < source->s->keys; ind++) {
    auto key_info = source->key_info + ind;

    Key key;
    key.key_name = key_info->name;
    key.key_length = key_info->key_length;

    ArtIndexDescriptor descriptor;
    descriptor.key_name = key_info->name;
    descriptor.key_length = key_info->key_length;
    descriptor.db_low_byte_first = m_metadata.db_low_byte_first;
    descriptor.mode = Index::ArtKeyMode::ORDERED;
    descriptor.parts.reserve(key_info->user_defined_key_parts);

    // KEY_INFO/KEY_PART_INFO is interpreted exactly once here. Every execution
    // path below this point uses ArtIndexDescriptor instead of reopening the
    // handler TABLE metadata.
    uint mysql_key_offset{0};

    for (uint i = 0u; i < key_info->user_defined_key_parts /**actual_key_parts*/; i++) {
      const KEY_PART_INFO &mysql_part = key_info->key_part[i];
      Field *field = mysql_part.field;
      if (field == nullptr) return HA_ERR_INTERNAL_ERROR;

      const uint field_index = field->field_index();
      if (field_index >= m_metadata.fields.size() || m_metadata.fields[field_index].source_fld == nullptr) {
        return HA_ERR_INTERNAL_ERROR;
      }

      KeyPart key_part;
      key_part.key_field_ind = field_index;
      key_part.null_bit = mysql_part.null_bit;
      key_part.key_part_flag = mysql_part.key_part_flag;
      key_part.length = mysql_part.length;

      const bool variable_length = (mysql_part.key_part_flag & (HA_BLOB_PART | HA_VAR_LENGTH_PART)) != 0;
      const bool descending = (mysql_part.key_part_flag & HA_REVERSE_SORT) != 0;

      ArtKeyPartDescriptor part_descriptor;
      part_descriptor.field_index = field_index;
      // Bind execution to RpdTable's stable Field clone, not to the live
      // handler TABLE's Field object used while compiling this descriptor.
      part_descriptor.source_field = m_metadata.fields[field_index].source_fld;
      part_descriptor.mysql_key_offset = mysql_key_offset;
      part_descriptor.store_length = mysql_part.store_length;
      part_descriptor.payload_length = mysql_part.length;
      part_descriptor.nullable = mysql_part.null_bit != 0;
      part_descriptor.variable_length = variable_length;
      part_descriptor.descending = descending;

      if (!Index::RapidKeyCodec::CompilePart(&part_descriptor, &descriptor.mode)) return HA_ERR_INTERNAL_ERROR;

      // marker + escaped part bytes + terminator. NULL is shorter, so this is
      // the maximum contribution of this part to one physical ART key.
      descriptor.max_art_key_length += 2 + 2 * part_descriptor.encoded_capacity;

      key.key_parts.emplace_back(std::move(key_part));
      descriptor.parts.emplace_back(std::move(part_descriptor));

      // store_length, not Field::pack_length(), is the packed handler key-part
      // width. It includes nullable and variable-length framing bytes.
      mysql_key_offset += mysql_part.store_length;
    }

    if (descriptor.parts.empty()) return HA_ERR_INTERNAL_ERROR;

    // Keep the legacy TableMetadata capability in sync for existing users; the
    // compiled descriptor is now the execution-time source of truth.
    key.art_ordering_preserving = descriptor.supports_ordered_access();

    m_metadata.keys.push_back(std::move(key));
    m_art_index_descriptors.emplace_back(std::move(descriptor));

    // Physical index inventory mirrors MySQL's KEY inventory. Equality/ref
    // lookup and internal PRIMARY-key row location are independent from whether
    // this byte representation has been certified for ordered/range access.
    m_indexes.emplace(key_info->name, std::make_unique<Index::Index<uchar, row_id_t>>(key_info->name));
    m_index_mutexes.emplace(key_info->name, std::make_unique<std::mutex>());
  }

  return ShannonBase::SHANNON_SUCCESS;
}

int Table::build_index(const ArtIndexDescriptor &index_desc, row_id_t *rowids, uchar *rows, size_t count,
                       size_t stride) {
  DBUG_EXECUTE_IF("secondary_engine_rapid_index_build_error", { return HA_ERR_INTERNAL_ERROR; });

  auto &index = *m_indexes.at(index_desc.key_name);
  std::unique_lock lock(*m_index_mutexes.at(index_desc.key_name), std::defer_lock);
  Index::RapidKeyCodec::KeyBuffer key;
  for (size_t i = 0; i < count; ++i, rows += stride) {
    if (!Index::RapidKeyCodec::EncodeRowKey(index_desc, rows, m_metadata.col_offsets.data(),
                                            m_metadata.null_byte_offsets.data(), m_metadata.null_bitmasks.data(), &key))
      return HA_ERR_INTERNAL_ERROR;

    // Debug-only hook: leave the physical index empty so callers that must
    // repair a half-built index can be exercised. Compiled out in release.
    if (DBUG_EVALUATE_IF("secondary_engine_rapid_index_skip_insert", true, false)) continue;

    if (!lock.owns_lock()) lock.lock();
    if (index.insert(key.data(), key.size(), &rowids[i], sizeof(rowids[i]))) return HA_ERR_INTERNAL_ERROR;
  }

  return SHANNON_SUCCESS;
}

int Table::create_index_memo(const Rapid_load_context *context) {
  ut_a(context != nullptr && context->m_table != nullptr);
  return build_user_defined_index_memo(context);
}

int Table::rebuild_indexes(const Rapid_load_context *context, TABLE *source) {
  if (source == nullptr) return HA_ERR_GENERIC;

  if (m_art_index_descriptors.empty()) return ShannonBase::SHANNON_SUCCESS;

  // Snapshots persist the column cells. EncodeRowKey only touches the
  // fields named by its parts, so decode the union once per restored row.
  std::vector<uint32> projection;
  for (const auto &descriptor : m_art_index_descriptors) {
    for (const auto &part : descriptor.parts) projection.push_back(part.field_index);
  }
  std::sort(projection.begin(), projection.end());
  projection.erase(std::unique(projection.begin(), projection.end()), projection.end());

  // Visibility is not in question here. The rows in the CUs are the recovered
  // base state: the load paths stamp them with OperType::LOAD and so leave no
  // journal entry, and snapshot restore writes cells directly. A zero txn id reads as
  // committed-to-everyone (Transaction::changes_visible), which is what a
  // restored row is. Tombstones are still honoured -- check_visibility_for_rows
  // consults del_mask -- so a row deleted before the checkpoint stays out of
  // the index.
  Rapid_scan_context scan_ctx;
  scan_ctx.m_thd = context ? context->m_thd : current_thd;
  scan_ctx.m_table_name = m_metadata.table_name;
  scan_ctx.m_extra_info.m_trxid = 0;
  scan_ctx.m_extra_info.m_scn = TransactionCoordinator::instance().get_current_scn();

  VarlenDataPool::VarlenReadGuard varlen_guard;
  std::vector<std::unique_ptr<Predicate>> no_predicates;
  size_t indexed_rows{0};
  int rc{ShannonBase::SHANNON_SUCCESS};

  for (const auto &imcu : get_imcus()) {
    if (!imcu) continue;

    const size_t published = imcu->get_row_count();
    if (published == 0) continue;

    std::vector<uint32_t> offsets(published);
    std::iota(offsets.begin(), offsets.end(), 0u);

    imcu->scan_rows_vectorized(&scan_ctx, offsets, no_predicates, projection,
                               [&](row_id_t global_row_id, const std::vector<const uchar *> &row_data) {
                                 if (rc != ShannonBase::SHANNON_SUCCESS) return;

                                 for (size_t j = 0; j < projection.size(); ++j) {
                                   const uint32 col_idx = projection[j];
                                   Field *fld = source->field[col_idx];
                                   if (fld == nullptr || fld->is_flag_set(NOT_SECONDARY_FLAG)) continue;

                                   const size_t width = m_metadata.fields[col_idx].normalized_length;
                                   const uchar *cell = row_data[j];
                                   auto resolve = [&]() -> std::pair<const uchar *, size_t> {
                                     return resolve_varlen_cell(imcu.get(), col_idx, cell, width, varlen_guard);
                                   };
                                   const int store_rc =
                                       store_cell_to_field(m_metadata, fld, col_idx, cell, width, resolve);
                                   if (store_rc != ShannonBase::SHANNON_SUCCESS) {
                                     rc = store_rc;
                                     return;
                                   }
                                 }

                                 for (const auto &index_desc : m_art_index_descriptors) {
                                   if (m_indexes.find(index_desc.key_name) == m_indexes.end() ||
                                       m_index_mutexes.find(index_desc.key_name) == m_index_mutexes.end()) {
                                     rc = HA_ERR_INTERNAL_ERROR;
                                     return;
                                   }
                                   if (build_index(index_desc, &global_row_id, source->record[0], 1, 0)) {
                                     rc = HA_ERR_INTERNAL_ERROR;
                                     return;
                                   }
                                 }

                                 ++indexed_rows;
                               });

    if (rc != ShannonBase::SHANNON_SUCCESS) break;
  }

  if (rc != ShannonBase::SHANNON_SUCCESS) {
    // A half-built index is the dangerous state: it answers some lookups and
    // silently drops the rest. Empty it, so the caller can reject the restore
    // and fall back to a reload that builds it properly.
    for (auto &entry : m_indexes) {
      if (!entry.second) continue;

      std::lock_guard<std::mutex> idx_lock(*m_index_mutexes.at(entry.first));
      entry.second = std::make_unique<Index::Index<uchar, row_id_t>>(entry.first);
    }

    return rc;
  }

  DBUG_PRINT("recovery", ("Table::rebuild_indexes: %s -- %zu row(s) into %zu index(es)", m_metadata.table_name.c_str(),
                          indexed_rows, m_art_index_descriptors.size()));
  return ShannonBase::SHANNON_SUCCESS;
}

std::pair<const uchar *, size_t> Table::resolve_varlen_cell(Imcu *imcu, uint32 col_idx, const uchar *cell, size_t width,
                                                            VarlenDataPool::VarlenReadGuard &guard) {
  guard = VarlenDataPool::VarlenReadGuard{};
  if (cell == nullptr || imcu == nullptr) return {nullptr, 0};

  VarlenDataPool::VarlenReference ref{};
  std::memcpy(&ref, cell, std::min(sizeof(ref), width));
  if (ref.length == 0) return {nullptr, 0};

  if (ref.is_inline()) {
    if (width < sizeof(ref)) return {nullptr, 0};

    const size_t available = width - sizeof(ref);
    if (ref.length > available) return {nullptr, 0};
    return {cell + sizeof(ref), ref.length};
  }

  auto *cu = imcu->get_cu(col_idx);
  if (!cu) return {nullptr, 0};
  if (cu->get_varlen_pool() == nullptr) return {nullptr, 0};

  guard = cu->resolve_data(ref);
  const uchar *data = guard.get();
  if (data == nullptr) return {nullptr, 0};

  return {data, static_cast<size_t>(ref.length)};
}

int Table::register_transaction(Transaction *trx) {
  // Transaction registration is not wired to the per-IMCU transaction journal
  // yet.  Returning a non-success code keeps this API honest instead of
  // pretending every IMCU registered the transaction (stubs must not create a
  // false success path).
  (void)trx;
  return HA_ERR_UNSUPPORTED;
}

namespace {
/**
  Back off while waiting for an IMCU to become pinnable.

  try_acquire_reader() fails only while an IMCU is not ACTIVE, which today
  means a compaction swap -- and compaction is disabled (see
  Imcu::compaction_supported()), so these loops do not spin in practice. That
  is what makes an unbounded yield() loop easy to leave in place and expensive
  to have left: re-enabling compaction turns each of them into a livelock
  risk, on the DML path, with nothing to show in a stack sample but yield().

  Yield for the first few attempts, then sleep, so a waiter that is not going
  to win quickly stops burning a core.
*/
inline void backoff_for_imcu_pin(unsigned attempt) {
  if (attempt < 64) {
    std::this_thread::yield();
    return;
  }

  const unsigned us = std::min(1000u, 50u * (1u + (attempt - 64) / 16u));
  std::this_thread::sleep_for(std::chrono::microseconds(us));
}
}  // namespace

// Parallel load owns the source MDL. A failed callback aborts the load and
// guard_load discards the unpublished table, including partially built indexes.
int Table::insert_load_batch(const Rapid_load_context *context, uchar *rows, size_t stride, size_t count,
                             const std::shared_ptr<Imcu> &target) {
  for (unsigned attempt = 0; !target->try_acquire_reader(); ++attempt) {
    if (context->m_thd->killed) return HA_ERR_GENERIC;

    backoff_for_imcu_pin(attempt);
  }

  auto unpin = create_scope_guard([&] { target->release_reader(); });
  RowBuffer row(m_metadata.num_columns);
  std::vector<row_id_t> rowids(count);
  for (size_t i = 0; i < count; ++i) {
    if (context->m_thd->killed ||
        row.zero_copy_from_mysql_fields(context, rows + i * stride, m_metadata.fields, m_metadata.col_offsets.data(),
                                        m_metadata.null_byte_offsets.data(), m_metadata.null_bitmasks.data()))
      return HA_ERR_GENERIC;

    const auto local = target->insert_row(context, row);
    if (local == INVALID_ROW_ID) return HA_ERR_GENERIC;

    rowids[i] = target->get_start_row() + local;
  }

  for (const auto &index : m_art_index_descriptors) {
    if (build_index(index, rowids.data(), rows, count, stride)) return HA_ERR_INTERNAL_ERROR;
  }

  m_metadata.total_rows.fetch_add(count, std::memory_order_relaxed);
  return SHANNON_SUCCESS;
}

int Table::insert_row(const Rapid_load_context *context, uchar *rowdata, row_id_t *row_id) {
  SHANNON_THREAD_LOCAL RowBuffer row_data(m_metadata.num_columns);
  row_data.resize(m_metadata.num_columns);

  if (context->m_extra_info.m_oper == Rapid_context::extra_info_t::OperType::LOAD) {
    if (row_data.zero_copy_from_mysql_fields(context, rowdata, m_metadata.fields, m_metadata.col_offsets.data(),
                                             m_metadata.null_byte_offsets.data(), m_metadata.null_bitmasks.data()))
      return HA_ERR_INTERNAL_ERROR;
  } else {
    if (row_data.copy_from_mysql_fields(context, rowdata, m_metadata.fields, m_metadata.col_offsets.data(),
                                        m_metadata.null_byte_offsets.data(), m_metadata.null_bitmasks.data()))
      return HA_ERR_INTERNAL_ERROR;
    // Index encoding reads the raw record, including its off-page pointers.
    Index::RapidKeyCodec::PatchDetachedOffPagePointers(context, m_metadata, rowdata, /*use_offpage_data1=*/false);
  }

  for (unsigned attempt = 0;; ++attempt) {
    auto current_imcu = get_or_create_write_imcu();
    if (!current_imcu) return HA_ERR_GENERIC;

    if (!current_imcu->try_acquire_reader()) {
      backoff_for_imcu_pin(attempt);
      continue;
    }

    auto unpin = create_scope_guard([&] { current_imcu->release_reader(); });
    row_id_t local_row_id = current_imcu->insert_row(context, row_data);
    if (local_row_id == INVALID_ROW_ID) {
      if (!current_imcu->is_full()) return HA_ERR_GENERIC;

      continue;
    }

    // global current rowid.
    auto rowid = current_imcu->get_start_row() + local_row_id;

    // Build user-defined indexes while still holding the reader pin.  The pin
    // spans CU write -> index commit -> (on failure) rollback, so compact()
    // cannot copy this row out of the IMCU before the index is settled.
    std::vector<const ArtIndexDescriptor *> built_indexes;
    built_indexes.reserve(m_art_index_descriptors.size());

    bool index_failed{false};
    for (const auto &index_desc : m_art_index_descriptors) {
      // Every MySQL key owns a physical Rapid ART. Missing index state is an
      // internal invariant violation, not an unsupported key-layout case.
      if (m_indexes.find(index_desc.key_name) == m_indexes.end() ||
          m_index_mutexes.find(index_desc.key_name) == m_index_mutexes.end()) {
        index_failed = true;
        break;
      }

      if (build_index(index_desc, &rowid, rowdata, 1, 0)) {
        index_failed = true;
        break;
      }

      built_indexes.push_back(&index_desc);
    }

    if (index_failed) {
      // Undo indexes already built for this row.  The removal must take the
      // same per-index mutex build_index() uses so rollback never races a
      // concurrent insert/lookup on the same key.
      for (const auto *index_desc : built_indexes) {
        if (index_desc == nullptr) continue;

        Index::RapidKeyCodec::KeyBuffer key_buffer;
        if (!Index::RapidKeyCodec::EncodeRowKey(*index_desc, rowdata, m_metadata.col_offsets.data(),
                                                m_metadata.null_byte_offsets.data(), m_metadata.null_bitmasks.data(),
                                                &key_buffer)) {
          continue;
        }
        std::lock_guard<std::mutex> idx_lock(*m_index_mutexes.at(index_desc->key_name));
        // Value-selective remove: for a non-unique secondary index the same
        // key may map to several rowids; drop only this row's entry.
        m_indexes[index_desc->key_name]->remove(key_buffer.data(), key_buffer.size(), &rowid, sizeof(rowid));
      }
      // Repair the in-memory row after table-level index construction fails.
      if (context->m_extra_info.m_oper == Rapid_context::extra_info_t::OperType::LOAD) {
        current_imcu->rollback_inserted_row(local_row_id);
      } else if (current_imcu->delete_row(context, local_row_id) != ShannonBase::SHANNON_SUCCESS) {
        // The propagation caller fences the table after this failed apply.
        current_imcu->rollback_inserted_row(local_row_id);
      }

      return HA_ERR_GENERIC;
    }

    unpin.reset();
    if (!record_applied_imcu(context, current_imcu)) return HA_ERR_GENERIC;

    m_metadata.total_rows.fetch_add(1);
    if (context->m_extra_info.m_oper == Rapid_context::extra_info_t::OperType::LOAD) {
      if ((m_metadata.total_rows.load(std::memory_order_relaxed) & 0x3FFF) == 0) m_metadata.update_stat_n_rows();
    } else {
      m_metadata.update_stat_n_rows();
    }

    if (row_id) *row_id = rowid;
    return ShannonBase::SHANNON_SUCCESS;
  }
}

int Table::delete_row(const Rapid_load_context *context, row_id_t global_row_id) {
  for (unsigned attempt = 0;; ++attempt) {
    auto imcu = locate_imcu_by_rowid(global_row_id);
    if (!imcu) return HA_ERR_KEY_NOT_FOUND;

    if (!imcu->try_acquire_reader()) {
      backoff_for_imcu_pin(attempt);
      continue;
    }

    // 2. calc row_id
    ut_a((imcu->get_start_row() % m_metadata.rows_per_imcu) == 0);
    row_id_t local_row_id = global_row_id - imcu->get_start_row();

    // 3. delete row from IMCU.
    bool already_tombstoned{false};
    const int error = imcu->delete_row(context, local_row_id, &already_tombstoned);

    imcu->release_reader();

    if (error != ShannonBase::SHANNON_SUCCESS) return error;

    if (!record_applied_imcu(context, imcu)) return HA_ERR_GENERIC;

    // 4. update statistics if delete operation succeeded. A DELETE delivered
    // twice (replay or retry) succeeds without tombstoning anything again, so
    // it must not inflate deleted_rows/version_count.
    if (!already_tombstoned) {
      m_metadata.deleted_rows.fetch_add(1);
      m_metadata.version_count.fetch_add(1);
      m_metadata.update_stat_n_rows();
    }

    return ShannonBase::SHANNON_SUCCESS;
  }
}

size_t Table::delete_rows(const Rapid_load_context *context, const std::vector<row_id_t> &row_ids) {
  // 1. group global row IDs by their IMCU index (not by shared_ptr — a
  //    concurrent compact may swap the IMCU out and re-map local row ids).
  std::unordered_map<size_t, std::vector<row_id_t>> imcu_groups;

  for (row_id_t global_row_id : row_ids) {
    size_t imcu_idx = global_row_id / m_metadata.rows_per_imcu;
    imcu_groups[imcu_idx].push_back(global_row_id);
  }

  // 2. delete rows in each IMCU with reader protection.
  size_t total_deleted{0};
  for (auto &[imcu_idx, global_ids] : imcu_groups) {
    unsigned pin_attempt{0};
    while (true) {
      auto imcu = locate_imcu(imcu_idx);
      if (!imcu) break;

      // Pin the IMCU only while ACTIVE; a concurrent compact makes it
      // non-ACTIVE, in which case wait and re-locate (the swap re-maps rows).
      if (!imcu->try_acquire_reader()) {
        backoff_for_imcu_pin(pin_attempt++);
        continue;
      }

      // Compute local row ids after pinning: compact preserves row order but
      // re-maps local ids.
      std::vector<row_id_t> local_ids;
      local_ids.reserve(global_ids.size());
      for (row_id_t gid : global_ids) {
        local_ids.push_back(gid - imcu->get_start_row());
      }

      total_deleted += imcu->delete_rows(context, local_ids);
      imcu->release_reader();
      break;
    }
  }

  // 3. update statistics.
  m_metadata.deleted_rows.fetch_add(total_deleted);
  m_metadata.update_stat_n_rows();

  return total_deleted;
}

int Table::update_row(const Rapid_load_context *context, row_id_t global_row_id,
                      const std::unordered_map<uint32, RowBuffer::ColumnValue> &updates) {
  // This only mutates CU column data (MVCC-versioned per column already).
  // Callers whose updates touch an indexed column must retain the old ART
  // key for older MVCC readers and insert the new key with the same rowid before
  // calling this -- see CopyInfoParser::parse_and_apply_update() -- since
  // that requires the raw old/new row images this function does not have.

  // Retry loop: wait out any concurrent compact that makes the owning IMCU
  // non-ACTIVE, then re-locate the (possibly swapped-in) IMCU.
  for (unsigned attempt = 0;; ++attempt) {
    auto imcu = locate_imcu_by_rowid(global_row_id);
    if (!imcu) return HA_ERR_KEY_NOT_FOUND;

    if (!imcu->try_acquire_reader()) {
      backoff_for_imcu_pin(attempt);
      continue;
    }

    // 2. calc row_id.
    row_id_t local_row_id = global_row_id - imcu->get_start_row();

    // 3. update.
    int ret = imcu->update_row(context, local_row_id, updates);

    imcu->release_reader();
    if (ret == ShannonBase::SHANNON_SUCCESS && !record_applied_imcu(context, imcu)) return HA_ERR_GENERIC;

    return ret;
  }
}

row_id_t Table::locate_row(const Rapid_load_context *context, uchar *rowdata) {
  const auto *primary_desc = get_art_index_descriptor(ShannonBase::SHANNON_PRIMARY_KEY_NAME);
  if (primary_desc == nullptr) return INVALID_ROW_ID;

  // Must happen before the key is encoded: EncodeRowPart() reads out-of-line
  // columns through the record's own pointer.
  Index::RapidKeyCodec::PatchDetachedOffPagePointers(context, m_metadata, rowdata,
                                                     /*use_offpage_data1=*/false);

  Index::RapidKeyCodec::KeyBuffer primary_key;
  if (!Index::RapidKeyCodec::EncodeRowKey(*primary_desc, rowdata, m_metadata.col_offsets.data(),
                                          m_metadata.null_byte_offsets.data(), m_metadata.null_bitmasks.data(),
                                          &primary_key)) {
    return INVALID_ROW_ID;
  }

  const_cast<Rapid_load_context *>(context)->m_extra_info.m_key_len = primary_key.size();
  const_cast<Rapid_load_context *>(context)->m_extra_info.m_key_buff = std::make_unique<uchar[]>(primary_key.size());
  std::memcpy(context->m_extra_info.m_key_buff.get(), primary_key.data(), primary_key.size());

  // A loaded Rapid table with a PRIMARY KEY must own the corresponding
  // physical ART regardless of its ordered/range capability. Keep the lookup
  // fail-closed in production; a missing PRIMARY ART is an invariant violation.
  auto index_it = m_indexes.find(primary_desc->key_name);
  if (index_it == m_indexes.end() || !index_it->second) return INVALID_ROW_ID;

  // Historical ART keys are candidates, including keys of deleted rows and
  // keys reused by another source row. Locate the current physical pre-image;
  // query ReadView visibility is deliberately not used by the apply worker.
  RowBuffer expected(m_metadata.num_columns);
  const bool versioned_keys = index_it->second->has_versioned_keys();
  if (versioned_keys &&
      expected.copy_from_mysql_fields(context, rowdata, m_metadata.fields, m_metadata.col_offsets.data(),
                                      m_metadata.null_byte_offsets.data(), m_metadata.null_bitmasks.data()))
    return INVALID_ROW_ID;

  Index::Art_Iterator candidates(index_it->second->impl());
  candidates.init_scan(primary_key.data(), primary_key.size(), true, primary_key.data(), primary_key.size(), true);
  const uchar *candidate_key{nullptr};
  uint32_t candidate_length{0};
  row_id_t rowid{INVALID_ROW_ID};
  while (candidates.next(&candidate_key, &candidate_length, &rowid)) {
    if (candidate_length != primary_key.size() ||
        std::memcmp(candidate_key, primary_key.data(), primary_key.size()) != 0)
      continue;
    auto imcu = locate_imcu_by_rowid(rowid);
    if (!imcu) continue;

    std::shared_lock mutation_lock(imcu->mutation_mutex());
    const row_id_t local = rowid - imcu->get_start_row();
    if (imcu->is_physically_deleted(local)) continue;

    if (!versioned_keys) return rowid;

    bool matches{true};
    for (const auto &part : primary_desc->parts) {
      const uint32 col = part.field_index;
      const auto *value = expected.get_column(col);
      auto *cu = imcu->get_cu(col);
      if (!value || !cu || value->flags.is_null != imcu->is_null(col, local)) {
        matches = false;
        break;
      }

      if (value->flags.is_null) continue;

      if (cu->is_bitpacked()) {
        // No slot image to dereference: compare the decoded value.
        std::array<uchar, 16> slot{};
        const size_t width = cu->get_normalized_length();
        if (width > slot.size() || !cu->decode_packed_slot(local, slot.data())) {
          matches = false;
          break;
        }

        matches = value->length == width && (width == 0 || std::memcmp(slot.data(), value->data, width) == 0);
        if (!matches) break;

        continue;
      }

      const uchar *slot = cu->get_data_address(local);
      auto dict = cu->dictionary();
      if (dict && cu->real_type() != MYSQL_TYPE_ENUM && cu->real_type() != MYSQL_TYPE_SET) {
        uint32 id{0};
        std::memcpy(&id, slot, sizeof(id));
        std::string_view decoded = dict->get_view(id);
        SHANNON_THREAD_LOCAL std::string decode_buf;
        if (decoded.data() == nullptr) {
          decode_buf = dict->get(id);
          decoded = decode_buf;
        }
        matches = decoded.size() == value->length &&
                  (value->length == 0 || std::memcmp(decoded.data(), value->data, value->length) == 0);
      } else {
        size_t length{0};
        auto data = cu->resolve_data(local, length);
        matches = length == value->length &&
                  (length == 0 || (data.get() && std::memcmp(data.get(), value->data, length) == 0));
      }

      if (!matches) break;
    }

    if (matches) return rowid;
  }

  return INVALID_ROW_ID;
}

ColumnStatistics *Table::get_column_stats(uint32 col_idx) const {
  if (col_idx >= m_metadata.fields.size()) return nullptr;

  return m_metadata.fields[col_idx].statistics.get();
}

void Table::update_statistics(bool force) {
  std::unique_lock lock(m_table_mutex);
  for (auto &imcu : m_imcus) {
    ut_a(imcu);
    /* force was accepted and ignored, so the periodic refresh rebuilt every
     * IMCU of every loaded table whether or not anything had changed. The
     * rebuild holds that IMCU's mutation lock exclusively for O(rows x
     * columns), which is the table's DML blocked for as long as it takes --
     * paid every ten minutes for tables nobody had written to. Callers that
     * must rebuild regardless (recovery, after replay) pass force. */
    if (!force && !imcu->statistics_dirty()) continue;

    imcu->update_statistics();
  }

  for (const auto &col_stat : m_metadata.fields) col_stat.statistics->finalize();
  // The refresh takes its own IMCU snapshot and only holds read locks for
  // one batch at a time. Never hold the table lock while scanning columns.
  lock.unlock();
  if (!force) {
    for (const auto &field : m_metadata.fields) {
      if (field.statistics->get_basic_stats().row_count.load() != count_total_rows())
        field.statistics->planning_snapshot(*this, true);
    }
  }
}

size_t Table::garbage_collect(uint64 min_active_scn) {
  // A queued task's retention watermark may be stale by the time it runs.
  const auto &coordinator = TransactionCoordinator::instance();
  min_active_scn = std::min(min_active_scn, coordinator.get_gc_safe_scn());
  const uint64_t source_trx_limit = coordinator.get_gc_source_trx_limit();
  size_t total_freed{0};

  // 1. Snapshot the IMCU list under a shared lock to avoid data race with compact().
  std::vector<std::shared_ptr<Imcu>> snapshot;
  {
    std::shared_lock lock(m_table_mutex);
    snapshot = m_imcus;
  }

  // 2. perform GC on each IMCU OUTSIDE the lock.
  for (auto &imcu : snapshot) {
    // Pin the IMCU for the whole collection.  Testing has_active_readers() and
    // then collecting left a TOCTOU window in which a foreground DML could pin
    // this IMCU and start mutating while the purge ran; try_acquire_reader()
    // tests and reserves in one step, and the pin is dropped afterwards.
    if (!imcu->try_acquire_reader()) continue;

    auto unpin = create_scope_guard([&] { imcu->release_reader(); });
    {
      std::unique_lock mutation_lock(imcu->mutation_mutex());
      total_freed += imcu->garbage_collect(min_active_scn, source_trx_limit);
    }
  }

  // CU purge returns versions and varlen reclaim returns blocks; neither is
  // the table's deleted-row count. Do not subtract mixed units from it.

  return total_freed;
}

size_t Table::compact(double delete_ratio_threshold) {
  size_t total_freed{0}, total_physically_removed{0};

  // 1. Snapshot the IMCU list under a shared lock — readers can still proceed.
  std::vector<std::shared_ptr<Imcu>> old_imcus;
  {
    std::shared_lock lock(m_table_mutex);
    old_imcus = m_imcus;
  }

  // 2. Compact IMCUs OUTSIDE the lock — the expensive part.
  std::vector<std::shared_ptr<Imcu>> new_imcus;
  new_imcus.reserve(old_imcus.size());
  for (auto &imcu : old_imcus) {
    if (!imcu->needs_compaction() || imcu->get_delete_ratio() < delete_ratio_threshold || imcu->has_active_readers()) {
      new_imcus.emplace_back(imcu);
      continue;
    }

    const size_t rows_before = imcu->get_row_count();
    auto compacted = imcu->compact();
    if (!compacted) {
      new_imcus.emplace_back(imcu);
      continue;
    }

    const size_t rows_after = compacted->get_row_count();
    total_freed += imcu->estimate_size() - compacted->estimate_size();
    total_physically_removed += rows_before - rows_after;
    new_imcus.emplace_back(std::move(compacted));
  }

  // 3. Atomically swap the IMCU list — brief exclusive lock.
  //    Preserve any IMCUs that were concurrently added between the snapshot
  //    and the swap (e.g. by get_or_create_write_imcu).
  {
    std::unique_lock lock(m_table_mutex);
    // Merge any new IMCUs that appeared after we took the snapshot.
    if (m_imcus.size() > old_imcus.size()) {
      for (size_t i = old_imcus.size(); i < m_imcus.size(); ++i) {
        new_imcus.push_back(m_imcus[i]);
      }
    }

    m_imcus = std::move(new_imcus);
    build_imcu_index();
  }

  if (total_physically_removed > 0) {
    m_metadata.total_rows.fetch_sub(total_physically_removed, std::memory_order_release);
    m_metadata.deleted_rows.fetch_sub(total_physically_removed, std::memory_order_release);
    m_metadata.update_stat_n_rows();
  }

  return total_freed;
}

void Table::compact_imcu(std::shared_ptr<Imcu> imcu) {
  if (!imcu || imcu->has_active_readers() || !imcu->needs_compaction()) return;

  const size_t rows_before = imcu->get_row_count();
  auto compacted = imcu->compact();
  if (!compacted) return;  // compaction disabled (stable row-id model) or nothing to do.

  const size_t rows_after = compacted->get_row_count();

  // Replace the old IMCU with the compacted one and rebuild the shadow index
  // atomically under the table lock.
  {
    std::unique_lock lock(m_table_mutex);
    for (auto &slot : m_imcus) {
      if (slot.get() == imcu.get()) {
        slot = std::move(compacted);
        break;
      }
    }

    build_imcu_index();
  }

  if (rows_after < rows_before) {
    m_metadata.total_rows.fetch_sub(rows_before - rows_after, std::memory_order_release);
    m_metadata.deleted_rows.fetch_sub(rows_before - rows_after, std::memory_order_release);
    m_metadata.update_stat_n_rows();
  }
}

// Reorganize is not implemented yet; returning false (failure) keeps this
// honest so callers never assume the table was actually reorganized.
bool Table::reorganize() { return false; }

int PartTable::register_transaction(Transaction *trx) {
  std::shared_lock lock(m_partitions_mutex);
  for (const auto &[_, table_ptr] : m_partitions) {
    if (table_ptr) {
      int rc = table_ptr.get()->register_transaction(trx);
      if (rc != ShannonBase::SHANNON_SUCCESS) return rc;
    }
  }

  return ShannonBase::SHANNON_SUCCESS;
}

int PartTable::guard_partition_load(const std::function<int()> &load) {
  // Load/unload DDL holds exclusive table MDL. Keep the existing objects,
  // including any partition explicitly selected for reload, until success.
  decltype(m_partitions) previous;
  {
    std::shared_lock lock(m_partitions_mutex);
    previous = m_partitions;
  }
  auto rollback = create_scope_guard([&] {
    std::unique_lock lock(m_partitions_mutex);
    m_partitions.swap(previous);
  });
  const int rc = load();
  if (rc == SHANNON_SUCCESS) rollback.release();
  return rc;
}

int PartTable::build_partitions(const Rapid_load_context *context, uint64_t load_watermark) {
  auto ret{ShannonBase::SHANNON_SUCCESS};
  ut_a(context->m_table);
  m_part_key = context->m_sch_tb_name;

  // start to add partitions.
  for (auto &[part_name, part_id] : context->m_extra_info.m_partition_infos) {
    auto part_key = part_name;
    part_key.append("#").append(std::to_string(part_id));
    // each sub-part table is a normal rpd table. But using small table mem size.
    TableConfig config;
    config.tenant_name = part_key;
    config.max_table_mem_size = SHANNON_SMALL_TABLE_MEMORY_SIZE;

    const TABLE *mysql_source = context->m_table;
    auto sub_part_table = std::make_unique<Table>(mysql_source, config);
    if (!sub_part_table->has_memory_pool()) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
               "Out of Rapid memory while reserving a partition sub-pool. Raise rapid_memory_size_max or unload "
               "tables.");
      return HA_ERR_GENERIC;
    }

    // step 1: build indexes.
    if ((ret = sub_part_table.get()->create_index_memo(context))) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Build indexes memo for partition failed");
      return ret;
    }

    // step 2: set load type.
    sub_part_table.get()->set_load_type(load_type_t::USER);

    // Partitions require distinct persistent identities; use primary reload.
    sub_part_table.get()->disable_recovery();

    // step 4: publish the sub-table and stamp the watermark of the load that
    // fills it, so change propagation skips the changes this scan already sees.
    sub_part_table.get()->set_load_watermark(load_watermark);

    std::unique_lock lock(m_partitions_mutex);
    m_partitions.insert_or_assign(part_key, std::shared_ptr<ShannonBase::Imcs::RpdTable>(std::move(sub_part_table)));
  }

  return ShannonBase::SHANNON_SUCCESS;
}

row_id_t PartTable::rows(const Rapid_context *) { return static_cast<row_id_t>(count_total_rows()); }

size_t PartTable::garbage_collect(uint64 min_active_scn) {
  std::shared_lock lock(m_partitions_mutex);
  size_t total_freed{0};
  for (const auto &[_, table_ptr] : m_partitions) {
    if (table_ptr) total_freed += table_ptr->garbage_collect(min_active_scn);
  }

  return total_freed;
}

size_t PartTable::compact(double delete_ratio_threshold) {
  std::shared_lock lock(m_partitions_mutex);
  size_t total_freed{0};
  for (const auto &[_, table_ptr] : m_partitions) {
    if (table_ptr) total_freed += table_ptr->compact(delete_ratio_threshold);
  }

  return total_freed;
}

void PartTable::compact_imcu(std::shared_ptr<Imcu> imcu) {
  if (!imcu) return;
  // Route to the owning partition table (a normal Table), not the parent.
  auto *owner = imcu->owner();
  if (owner && owner != this) {
    owner->compact_imcu(std::move(imcu));
  }
}

void PartTable::update_statistics(bool force) {
  std::shared_lock lock(m_partitions_mutex);
  for (const auto &[_, table_ptr] : m_partitions) {
    if (table_ptr) table_ptr->update_statistics(force);
  }
}

void PartTable::foreach_imcu(std::function<void(Imcu *)> func) {
  std::shared_lock lock(m_partitions_mutex);
  for (const auto &[_, table_ptr] : m_partitions) {
    if (table_ptr) table_ptr->foreach_imcu(func);
  }
}
}  // namespace Imcs
}  // namespace ShannonBase
