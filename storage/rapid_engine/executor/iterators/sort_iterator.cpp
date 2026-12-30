/*
   Copyright (c) 2014, 2023, Oracle and/or its affiliates.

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

#include "storage/rapid_engine/executor/iterators/sort_iterator.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <numeric>
#include <string_view>

#include "my_dbug.h"
#include "scope_guard.h"
#include "sql/field.h"
#include "sql/filesort.h"
#include "sql/item.h"
#include "sql/item_func.h"
#include "sql/opt_trace.h"
#include "sql/sort_param.h"
#include "sql/sql_class.h"
#include "sql/table.h"
#include "storage/rapid_engine/imcs/imcs.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/monitor/rapid_monitor.h"
#include "storage/rapid_engine/optimizer/utils.h"
#include "storage/rapid_engine/resource_management/io_scheduler.h"
#include "storage/rapid_engine/utils/decimal_native.h"
#include "storage/rapid_engine/utils/utils.h"

namespace ShannonBase {
namespace Executor {
namespace {
// Bytes Field::make_sort_key writes for this column, or 0 when it cannot key it.
size_t KeyPartWidth(const Field *field) {
  // BIT, JSON, the BLOB family and GEOMETRY have no byte-comparable image.
  const enum_field_types type = field->real_type();
  if (type == MYSQL_TYPE_BIT || type == MYSQL_TYPE_JSON || Utils::Util::is_blob(type)) return 0;

  // ENUM and SET are stored as their numeric code, which is already comparable.
  if (Utils::Util::is_enum_or_set(type)) return field->pack_length();

  if (field->is_flag_set(BLOB_FLAG) || field->is_array()) return 0;

  if (!is_temporal_type(field->type()) && field->result_type() == STRING_RESULT) {
    const CHARSET_INFO *cs = field->charset();
    return cs->coll->strnxfrmlen(cs, field->field_length);
  }

  return field->pack_length();
}
}  // namespace

bool CanEncodeScalarKey(THD *thd, Item *item, bool fixed_width) {
  // Only expressions with stable scalar values can be re-evaluated on
  // representative rows and during spill replay. JSON needs deep comparison.
  if (item->result_type() == ROW_RESULT || item->data_type() == MYSQL_TYPE_JSON || item->has_subquery() ||
      item->has_aggregation() || item->has_wf() || item->is_outer_reference())
    return false;

  const bool unsafe = WalkItem(item, enum_walk::PREFIX, [](Item *part) {
    if (part->is_non_deterministic()) return true;
    if (part->type() != Item::FUNC_ITEM) return false;
    switch (down_cast<Item_func *>(part)->functype()) {
      case Item_func::SUSERVAR_FUNC:
      case Item_func::GUSERVAR_FUNC:
      case Item_func::FUNC_SP:
      case Item_func::UDF_FUNC:
        return true;
      default:
        return false;
    }
  });
  if (unsafe) return false;

  st_sort_field part{};
  part.item = item;
  const size_t width = sortlength(thd, &part, 1);
  if (fixed_width && (part.is_varlen || width == 0 || width > VectorizedSortIterator::kMaxKeyPartBytes)) return false;

  // A prefix truncated by max_sort_length cannot be an equality key.
  if (part.is_varlen || part.result_type != STRING_RESULT) return true;
  const auto *cs = item->collation.collation;
  return part.length >= cs->coll->strnxfrmlen(cs, item->max_length);
}

bool VectorizedSortIterator::CanVectorize(const Filesort *filesort, bool unwrap_rollup,
                                          table_map tables_to_get_rowid_for) {
  // Lets a test run the same query on MySQL's filesort for comparison.
  DBUG_EXECUTE_IF("rapid_disable_vectorized_sort", { return false; });

  if (filesort == nullptr || tables_to_get_rowid_for != 0) return false;

  if (filesort->m_force_sort_rowids) return false;

  if (filesort->sort_order_length() == 0 || filesort->tables.empty()) return false;

  bool has_expression = false;
  for (uint i = 0; i < filesort->sort_order_length(); ++i) {
    const st_sort_field &part = filesort->sortorder[i];
    if (!part.item) return false;
    Item *item = part.item->real_item();
    if (item->type() != Item::FIELD_ITEM) {
      if (filesort->m_remove_duplicates || !CanEncodeScalarKey(filesort->m_thd, item, /*fixed_width=*/true))
        return false;
      if (WalkItem(item, enum_walk::PREFIX, [&](Item *arg) {
            if (arg->type() != Item::FIELD_ITEM) return false;
            Field *field = down_cast<Item_field *>(arg)->field;
            return !field || !field->table ||
                   std::find(filesort->tables.begin(), filesort->tables.end(), field->table) ==
                       filesort->tables.end() ||
                   !bitmap_is_set(field->table->read_set, field->field_index());
          }))
        return false;
      has_expression = true;
      continue;
    }

    const Field *field = down_cast<Item_field *>(item)->field;
    if (field == nullptr || field->table == nullptr ||
        std::find(filesort->tables.begin(), filesort->tables.end(), field->table) == filesort->tables.end())
      return false;
    // Deduplication needs complete equality keys, not a collation prefix or an
    // IEEE bit pattern (notably +0/-0). Admit only exact fixed-width SQL keys.
    if (filesort->m_remove_duplicates && !Utils::Util::is_integer(field->type()) && !is_temporal_type(field->type()) &&
        field->type() != MYSQL_TYPE_NEWDECIMAL)
      return false;

    const size_t width = KeyPartWidth(field);
    if (width == 0 || width > kMaxKeyPartBytes) return false;
  }

  // Hypergraph marks ordinary pre-grouping sorts for rollup unwrapping.
  // Filesort already resolved the keys. Admit fixed-width expressions
  // without changing the existing strategy for field-only grouping sorts.
  return !unwrap_rollup || has_expression;
}

bool VectorizedSortIterator::ResetState() {
  decltype(m_runs)(&m_aux_memory).swap(m_runs);
  m_spool.reset();
  m_manifest.reset();
  m_spool_run_count = 0;
  m_max_record_bytes = 0;
  decltype(m_merge_heap)(&m_aux_memory).swap(m_merge_heap);
  m_last_run = SIZE_MAX;
  std::pmr::vector<uchar>(&m_sort_memory).swap(m_keys);
  std::pmr::vector<uchar>(&m_sort_memory).swap(m_payload);
  std::pmr::vector<size_t>(&m_sort_memory).swap(m_payload_offsets);
  if (!ShannonBase::Utils::Reserve(m_payload_offsets, 1))
    return AllocationError("Rapid sort payload offsets allocation failed");

  m_payload_offsets.push_back(0);
  std::pmr::vector<uint32_t>(&m_sort_memory).swap(m_order);
  decltype(m_topn_payload)(&m_sort_memory).swap(m_topn_payload);
  decltype(m_chunks)(&m_aux_memory).swap(m_chunks);
  decltype(m_input_selection)(&m_aux_memory).swap(m_input_selection);
  decltype(m_payload_fields)(&m_aux_memory).swap(m_payload_fields);
  decltype(m_batch_dictionaries)(&m_aux_memory).swap(m_batch_dictionaries);
  decltype(m_dictionary_decode_scratch)(&m_aux_memory).swap(m_dictionary_decode_scratch);
  decltype(m_row_image)(&m_aux_memory).swap(m_row_image);
  decltype(m_block_keys)(&m_aux_memory).swap(m_block_keys);
  m_row_buffer.set(static_cast<char *>(nullptr), 0, &my_charset_bin);
  decltype(m_row_storage)(&m_aux_memory).swap(m_row_storage);
  m_next = 0;
  m_emitted = 0;
  m_have_distinct_key = false;
  m_radix_runs = m_comparison_runs = 0;
  decltype(m_distinct_key)(&m_aux_memory).swap(m_distinct_key);
  decltype(m_output_tail)(&m_aux_memory).swap(m_output_tail);
  decltype(m_output_columns)(&m_aux_memory).swap(m_output_columns);
  m_output_tail_start = m_output_tail_count = 0;
  return false;
}

// NULL sorts first ascending and last descending: the marker byte is 0 for
// NULL and is inverted with the rest of the part.
bool VectorizedSortIterator::EncodeKey(uchar *to) const {
  for (const KeyPart &kp : m_key_parts) {
    if (kp.expression) {
      // Sort_param owns the NULL marker and direction of this fixed-width part.
      Sort_param param;
      param.local_sortorder = make_array(kp.expression, 1);
      const Mem_root_array<TABLE *> no_refs(thd()->mem_root);
      if (param.make_sortkey(to, kp.width, no_refs) != kp.width || thd()->is_error()) return true;
      to += kp.width;
      continue;
    }
    uchar *const start = to;
    const bool is_null = kp.field->is_null();
    if (kp.maybe_null) *to++ = is_null ? 0 : 1;
    if (is_null) {
      memset(to, 0, kp.width);
    } else {
      const size_t written = kp.field->make_sort_key(to, kp.width);
      if (written < kp.width) memset(to + written, 0, kp.width - written);
    }

    to += kp.width;

    if (kp.reverse) {
      for (uchar *p = start; p < to; ++p) *p = static_cast<uchar>(~*p);
    }
  }
  return false;
}

bool VectorizedSortIterator::CanUseTopN() const {
  // The first N input rows can contain fewer than N distinct keys.
  if (m_filesort->m_remove_duplicates) return false;

  if (m_limit == HA_POS_ERROR || m_limit > kMaxTopNRows) return false;

  if (m_limit == 0) return true;

  if (m_tables.has_blob_column()) return false;

  const size_t row_upper_bound =
      m_batch_source != nullptr ? m_row_width : pack_rows::ComputeRowSizeUpperBound(m_tables);
  const size_t fixed = 2 * m_key_width + 2 * sizeof(std::string) + 3 * sizeof(uint32_t) + 64;
  if (row_upper_bound > std::numeric_limits<size_t>::max() / 2 - fixed) return false;

  const size_t slot_upper_bound = fixed + 2 * row_upper_bound;
  return static_cast<size_t>(m_limit) <= (m_memory_budget / 2) / slot_upper_bound;
}

// Sorts row indices; comparison sort preserves input order for ties. DISTINCT
// may choose any representative, allowing an in-place radix partition instead.
bool VectorizedSortIterator::SortBuffered() {
  const size_t rows = m_payload_offsets.size() - 1;
  const size_t width = m_key_width;
  const uchar *keys = m_keys.data();
  if (!ShannonBase::Utils::Reserve(m_order, rows)) return AllocationError("Rapid sort order buffer allocation failed");

  m_order.resize(rows);
  std::iota(m_order.begin(), m_order.end(), 0u);
  bool radix = m_filesort->m_remove_duplicates && UseRadixForDistinct(rows, width);
  DBUG_EXECUTE_IF("rapid_sort_compare_distinct", { radix = false; });

  {
    // At most 8 KiB, charged to the AP grant and released before spill/merge.
    // If the grant cannot fit scratch, retain the comparison-sort path.
    std::pmr::vector<size_t> scratch(&m_aux_memory);
    radix = radix && Utils::Reserve(scratch, FixedKeySortScratchSize(width));
    if (radix) {
      scratch.resize(FixedKeySortScratchSize(width));
      SortFixedDistinctKeys(m_order.data(), rows, keys, width, scratch.data());
      ++m_radix_runs;
    } else {
      std::sort(m_order.begin(), m_order.end(), [keys, width](uint32_t a, uint32_t b) {
        const int c = memcmp(keys + size_t{a} * width, keys + size_t{b} * width, width);
        return c < 0 || (c == 0 && a < b);
      });
      ++m_comparison_runs;
    }
  }
  if (m_filesort->m_remove_duplicates) {
    m_order.erase(std::unique(m_order.begin(), m_order.end(),
                              [keys, width](uint32_t a, uint32_t b) {
                                return memcmp(keys + size_t{a} * width, keys + size_t{b} * width, width) == 0;
                              }),
                  m_order.end());
  }

  return false;
}

// Chunk indices span every input table. Field indices alone alias columns
// from different join inputs and cannot describe a multi-table batch.
size_t VectorizedSortIterator::ChunkIndex(const Field *field) const {
  for (const auto &column : m_payload_fields) {
    if (column.field == field) return column.chunk_index;
  }

  return SIZE_MAX;
}

bool VectorizedSortIterator::CanVectorizeBatches(const Filesort *filesort) {
  if (filesort == nullptr) return false;

  for (TABLE *table : filesort->tables) {
    // Null-complemented table flags require their own retained representation.
    if (table == nullptr || table->is_nullable() || table->read_set == nullptr) return false;

    for (uint i = 0; i < table->s->fields; ++i) {
      if (!bitmap_is_set(table->read_set, i)) continue;

      Field *field = table->field[i];
      if (field->is_flag_set(NOT_SECONDARY_FLAG) || Utils::Util::is_off_page(field)) return false;

      if (Utils::Util::is_string(field->type())) {
        auto *source = Optimizer::Utils::rpd_lookup_func()(table);
        if (source == nullptr || i >= source->meta().fields.size() || !source->meta().fields[i].dictionary)
          return false;
      } else if (Utils::Decimal::WidthForField(field) != 0 ||
                 Utils::Util::normalized_length(field) != field->pack_length()) {
        return false;
      }
    }
  }

  return !filesort->tables.empty();
}

bool VectorizedSortIterator::SetupBatch() {
  m_batch_source = nullptr;
  auto *batch = dynamic_cast<BatchReadable *>(m_source->real_iterator());
  if (batch == nullptr || !batch->SupportsBatchRead()) return false;

  m_payload_fields.clear();
  m_batch_dictionaries.clear();
  m_chunks.clear();
  m_row_width = 0;

  size_t index{0};
  for (const auto &input : m_tables.tables()) {
    TABLE *table = input.table;
    if (table->is_nullable()) return false;

    if (!ShannonBase::Utils::Reserve(m_batch_dictionaries, index + table->s->fields) ||
        !ShannonBase::Utils::Grow(m_payload_fields, m_payload_fields.size() + input.columns.size())) {
      AllocationError("Rapid sort batch schema allocation failed");
      return false;
    }
    m_batch_dictionaries.resize(index + table->s->fields);
    for (const auto &column : input.columns) {
      Field *field = column.field;
      if (field->is_flag_set(NOT_SECONDARY_FLAG) || Utils::Util::is_off_page(field)) return false;

      size_t image_width = field->pack_length();
      if (Utils::Util::is_string(field->type())) {
        auto dictionary = batch->Dictionary(field);
        if (dictionary == nullptr) return false;

        m_batch_dictionaries[index + field->field_index()] = std::move(dictionary);
        image_width = sizeof(uint32_t);
      } else if (Utils::Decimal::WidthForField(field) != 0 || image_width != Utils::Util::normalized_length(field)) {
        return false;
      }

      m_payload_fields.push_back({field, m_row_width, image_width, index + field->field_index()});
      m_row_width += 1 + image_width;
    }

    index += table->s->fields;
  }

  for (const KeyPart &key : m_key_parts) {
    if (key.field && ChunkIndex(key.field) == SIZE_MAX) return false;
  }

  if (m_key_width > SIZE_MAX - m_row_width || m_key_width + m_row_width == 0) return false;

  m_batch_capacity = SelectBatchRows(m_key_width + m_row_width, m_memory_budget, 4);
  if (m_batch_capacity == 0) return false;

  if (!ShannonBase::Utils::Reserve(m_chunks, index)) {
    AllocationError("Rapid sort input descriptors allocation failed");
    return false;
  }

  for (const auto &input : m_tables.tables()) {
    TABLE *table = input.table;
    for (uint i = 0; i < table->s->fields; ++i) {
      Field *field = table->field[i];
      if (bitmap_is_set(table->read_set, i) && !field->is_flag_set(NOT_SECONDARY_FLAG)) {
        m_chunks.emplace_back(field, m_batch_capacity, &m_aux_memory);
        // A refused buffer cannot be told apart from an unread field later.
        if (m_chunks.back().failed()) {
          AllocationError("Rapid sort input column allocation failed");
          return false;
        }
      } else
        m_chunks.emplace_back(nullptr, 0);
    }
  }

  for (const auto &column : m_payload_fields) {
    if (m_chunks[column.chunk_index].width() != column.width) return false;
  }

  m_batch_source = batch;
  return true;
}

std::shared_ptr<Compress::Dictionary> VectorizedSortIterator::Dictionary(const Field *field) const {
  if (m_batch_source == nullptr) return {};

  const size_t index = ChunkIndex(field);
  return index < m_batch_dictionaries.size() ? m_batch_dictionaries[index] : nullptr;
}

bool VectorizedSortIterator::RestoreDictionaryField(Field *field, uint32_t code) {
  const auto dictionary = Dictionary(field);
  if (dictionary == nullptr) return true;

  const auto value = DecodeDictionaryValue(*dictionary, code, m_dictionary_decode_scratch, field->field_length + 1);
  if (!value.data()) return AllocationError("Rapid sort could not decode a dictionary value");

  field->set_notnull();
  if (field->real_type() == MYSQL_TYPE_VARCHAR && value.size() <= field->field_length) {
    // This value was stored in the same column before Rapid encoded it. The
    // charset and field width have already been checked, so recreate the
    // Field_varstring record image directly instead of converting it again.
    auto *varstring = down_cast<Field_varstring *>(field);
    uchar *to = varstring->field_ptr();
    const uint32 length_bytes = varstring->get_length_bytes();
    if (length_bytes == 1)
      to[0] = static_cast<uchar>(value.size());
    else
      int2store(to, static_cast<uint16>(value.size()));
    memcpy(to + length_bytes, value.data(), value.size());
    return false;
  }

  Utils::ColumnMapGuard write_guard(field->table, Utils::ColumnMapGuard::TYPE::WRITE);
  field->store(value.data(), value.size(), field->charset());
  return false;
}

bool VectorizedSortIterator::EncodeDictionaryVarstringKey(const KeyPart &key_part, uint32_t code, uchar *to) {
  Field *field = key_part.field;
  const auto dictionary = Dictionary(field);
  if (dictionary == nullptr) return true;

  const auto decoded = DecodeDictionaryValue(*dictionary, code, m_dictionary_decode_scratch, field->field_length + 1);
  if (!decoded.data()) return AllocationError("Rapid sort could not decode a dictionary key");

  const CHARSET_INFO *charset = field->charset();
  const auto *value = pointer_cast<const uchar *>(decoded.data());
  const size_t prefix_length = my_charpos(charset, value, value + decoded.size(), field->char_length());
  const size_t value_length = std::min(decoded.size(), prefix_length);
  const int flags = charset->pad_attribute == NO_PAD ? 0 : MY_STRXFRM_PAD_TO_MAXLEN;
  const size_t written =
      charset->coll->strnxfrm(charset, to, key_part.width, field->char_length(), value, value_length, flags);
  if (written < key_part.width) memset(to + written, 0, key_part.width - written);
  return false;
}

// Keys of block row `row` from the column chunks. Integers, DATE and YEAR are
// encoded directly (big-endian, sign bit flipped); DECIMAL's record image is
// already byte-comparable; anything else goes through Field::make_sort_key.
bool VectorizedSortIterator::EncodeBatchKeys(size_t rows) {
  const size_t width = m_key_width;
  if (!ShannonBase::Utils::Reserve(m_block_keys, rows * width)) {
    AllocationError("Rapid sort block_keys allocation failed");
    return true;
  }

  m_block_keys.resize(rows * width);
  if (std::any_of(m_key_parts.begin(), m_key_parts.end(), [](const KeyPart &part) { return part.expression; })) {
    for (size_t row = 0; row < rows; ++row) {
      if (LoadRow(nullptr, row) || EncodeKey(m_block_keys.data() + row * width)) return true;
    }
    return false;
  }

  size_t offset{0};
  for (const KeyPart &kp : m_key_parts) {
    const ColumnChunk &chunk = m_chunks[ChunkIndex(kp.field)];
    const enum_field_types type = kp.field->real_type();
    const bool is_unsigned = kp.field->is_flag_set(UNSIGNED_FLAG);
    for (size_t r = 0; r < rows; ++r) {
      uchar *to = m_block_keys.data() + r * width + offset;
      uchar *const start = to;
      const size_t physical = m_input_selection.empty() ? r : m_input_selection[r];
      const bool is_null = chunk.nullable_fast(physical);
      if (kp.maybe_null) *to++ = is_null ? 0 : 1;
      if (is_null) {
        memset(to, 0, kp.width);
      } else {
        const uchar *from = chunk.data_fast(physical);
        switch (type) {
          case MYSQL_TYPE_TINY:
          case MYSQL_TYPE_SHORT:
          case MYSQL_TYPE_INT24:
          case MYSQL_TYPE_LONG:
          case MYSQL_TYPE_LONGLONG:
            for (size_t i = 0; i < kp.width; ++i) to[i] = from[kp.width - 1 - i];
            if (!is_unsigned) to[0] ^= 0x80;
            break;
          case MYSQL_TYPE_NEWDATE:
          case MYSQL_TYPE_YEAR:
            for (size_t i = 0; i < kp.width; ++i) to[i] = from[kp.width - 1 - i];
            break;
          case MYSQL_TYPE_NEWDECIMAL:
            memcpy(to, from, kp.width);
            break;
          default: {
            if (Utils::Util::is_varstring(type)) {
              uint32_t code;
              memcpy(&code, from, sizeof(code));
              if (EncodeDictionaryVarstringKey(kp, code, to)) return true;

              break;
            }

            if (Utils::Util::is_string(type)) {
              uint32_t code;
              memcpy(&code, from, sizeof(code));
              if (RestoreDictionaryField(kp.field, code)) return true;
            } else {
              kp.field->set_notnull();
              memcpy(kp.field->field_ptr(), from, kp.field->pack_length());
            }

            const size_t written = kp.field->make_sort_key(to, kp.width);
            if (written < kp.width) memset(to + written, 0, kp.width - written);
          }
        }
      }

      if (kp.reverse)
        for (uchar *p = start; p < to + kp.width; ++p) *p = static_cast<uchar>(~*p);
    }

    offset += kp.width + (kp.maybe_null ? 1 : 0);
  }

  return false;
}

// Reads the next block: one row on the row path, one batch on the batch path.
// Its keys land in m_block_keys. Returns the row count, 0 at the end, -1 on error.
long VectorizedSortIterator::FetchBlock() {
  if (thd()->killed) {
    thd()->send_kill_message();
    return -1;
  }

  if (m_batch_source == nullptr) {
    const int err = m_source->Read();
    if (err == -1) return 0;

    if (err != 0) return -1;

    if (!ShannonBase::Utils::Reserve(m_block_keys, m_key_width)) {
      AllocationError("Rapid sort block_keys allocation failed");
      return -1;
    }

    m_block_keys.resize(m_key_width);
    if (EncodeKey(m_block_keys.data())) return -1;
    if (m_examined_rows != nullptr) ++*m_examined_rows;
    return 1;
  }

  if (m_batch_eof) return 0;

  for (ColumnChunk &chunk : m_chunks) chunk.clear();
  size_t rows{0};
  const int err = m_batch_source->ReadSelectedBatch(m_chunks, m_batch_capacity, rows, m_input_selection);
  if (err == HA_ERR_END_OF_FILE)
    m_batch_eof = true;
  else if (err != 0)
    return -1;

  if (rows == 0) return 0;

  if (EncodeBatchKeys(rows)) return -1;

  if (m_examined_rows != nullptr) *m_examined_rows += rows;
  return static_cast<long>(rows);
}

// Payload of block row `row`: the packed row on the row path, a fixed image of
// [NULL byte][record bytes] per read column on the batch path.
const uchar *VectorizedSortIterator::BlockPayload(size_t row, size_t *length) {
  if (m_batch_source == nullptr) {
    if (pack_rows::ComputeRowSizeUpperBound(m_tables) > m_memory_budget / 4) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort row exceeds its input memory budget");
      return nullptr;
    }

    if (!PrepareBudgetedString(&m_row_buffer, &m_row_storage, pack_rows::ComputeRowSizeUpperBound(m_tables)))
      return nullptr;

    if (pack_rows::StoreFromTableBuffers(m_tables, &m_row_buffer)) return nullptr;

    *length = m_row_buffer.length();
    return pointer_cast<const uchar *>(m_row_buffer.ptr());
  }

  m_row_image.resize(m_row_width);
  WriteBatchPayload(row, m_row_image.data());

  *length = m_row_width;
  return m_row_image.data();
}

void VectorizedSortIterator::WriteBatchPayload(size_t row, uchar *dst) const {
  const size_t physical = m_input_selection.empty() ? row : m_input_selection[row];
  for (const PayloadField &pf : m_payload_fields) {
    const ColumnChunk &chunk = m_chunks[pf.chunk_index];
    uchar *to = dst + pf.offset;
    to[0] = chunk.nullable_fast(physical) ? 1 : 0;
    if (to[0] == 0) memcpy(to + 1, chunk.data_fast(physical), pf.width);
  }
}

bool VectorizedSortIterator::LoadRow(const uchar *row, size_t batch_row) {
  if (row != nullptr && m_batch_source == nullptr) {
    pack_rows::LoadIntoTableBuffers(m_tables, row);
    return false;
  }

  const bool from_image = row != nullptr;
  const size_t physical = from_image ? 0 : (m_input_selection.empty() ? batch_row : m_input_selection[batch_row]);
  auto load_fields = [&](auto &&cell_at) -> bool {
    for (const PayloadField &pf : m_payload_fields) {
      const uchar *from{nullptr};
      if (!cell_at(pf, &from)) {
        pf.field->set_null();
        continue;
      }

      if (Utils::Util::is_string(pf.field->type())) {
        uint32_t code;
        memcpy(&code, from, sizeof(code));
        if (RestoreDictionaryField(pf.field, code)) return true;
      } else {
        pf.field->set_notnull();
        memcpy(pf.field->field_ptr(), from, pf.width);
      }
    }
    return false;
  };

  if (from_image) {
    return load_fields([&](const PayloadField &pf, const uchar **out) {
      const uchar *from = row + pf.offset;
      if (from[0] != 0) return false;
      *out = from + 1;
      return true;
    });
  }

  return load_fields([&](const PayloadField &pf, const uchar **out) {
    const ColumnChunk &chunk = m_chunks[pf.chunk_index];
    if (chunk.nullable_fast(physical)) return false;
    *out = chunk.data_fast(physical);
    return true;
  });
}

bool VectorizedSortIterator::Sink() {
  size_t total{0};
  for (;;) {
    const long rows = FetchBlock();
    if (rows < 0) return true;

    if (rows == 0) break;

    total += rows;
    for (long row = 0; row < rows; ++row) {
      if (m_payload_offsets.size() > UINT32_MAX && SpillRun()) return true;

      size_t length{m_row_width};
      const uchar *payload{nullptr};
      if (m_batch_source == nullptr) {
        payload = BlockPayload(row, &length);
        if (!payload) return true;
      }

      const uchar *key = m_block_keys.data() + row * m_key_width;
      // Reserve every replacement buffer before changing any logical row.
      // If the bounded allocator refuses growth, the existing run remains
      // complete and can be spilled before retrying this same input row.
      auto reserve_row = [&]() -> bool {
        auto grow = [](auto &buffer, size_t required) -> bool {
          if (required <= buffer.capacity()) return true;

          size_t capacity = buffer.capacity();
          if (capacity <= SIZE_MAX / 2) capacity *= 2;
          return ShannonBase::Utils::Reserve(buffer, std::max(required, capacity));
        };

        if (m_keys.size() > SIZE_MAX - m_key_width || m_payload.size() > SIZE_MAX - length ||
            m_payload_offsets.size() == SIZE_MAX)
          return false;

        return grow(m_keys, m_keys.size() + m_key_width) && grow(m_payload, m_payload.size() + length) &&
               grow(m_payload_offsets, m_payload_offsets.size() + 1) && grow(m_order, m_payload_offsets.size());
      };
      bool reserved = reserve_row();
      if (!reserved && m_sort_memory.last_failure() != ResMgmt::AllocationFailure::kPoolExhausted) {
        // Grow only on actual demand. Keep the input and merge workspace
        // intact and spill the complete run if the pool cannot grow it.
        const size_t current = m_memory_reservation.bytes();
        if (current <= SIZE_MAX / 2) {
          Utils::Allocation([&] {
            ResMgmt::grow_query_memory(m_memory_reservation, ResMgmt::QueryMemoryOperator::kSort, current * 2);
          });
          if (m_memory_reservation.bytes() > current) {
            m_sort_memory.set_limit(m_memory_reservation.bytes() - m_aux_memory.limit());
            reserved = reserve_row();
          }
        }
      }
      if (!reserved) {
        if (m_sort_memory.last_failure() == ResMgmt::AllocationFailure::kPoolExhausted)
          return AllocationError("Rapid sort memory pool exhausted");

        if (m_payload_offsets.size() <= 1) {
          my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort row exceeds its memory budget");
          return true;
        }

        if (SpillRun()) return true;

        if (!reserve_row()) {
          my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort row exceeds its memory budget");
          return true;
        }
      }

      m_keys.insert(m_keys.end(), key, key + m_key_width);
      if (payload != nullptr) {
        m_payload.insert(m_payload.end(), payload, payload + length);
      } else {
        const size_t payload_start = m_payload.size();
        m_payload.resize(payload_start + length);
        WriteBatchPayload(row, m_payload.data() + payload_start);
      }
      m_payload_offsets.push_back(m_payload.size());
    }
  }

  RapidMonitor::rapid_counter_vectorized_sort_rows(total);
  if (m_spool_run_count != 0) return (m_payload_offsets.size() > 1 && SpillRun()) || StartMerge();

  if (SortBuffered()) return true;

  return false;
}

// Keeps the m_limit best rows in a max-heap of slots; a row that cannot enter
// is never copied.
bool VectorizedSortIterator::SinkTopN() {
  const size_t limit = static_cast<size_t>(m_limit);
  const size_t width = m_key_width;
  std::pmr::vector<uint32_t> heap(&m_sort_memory);
  if (!ShannonBase::Utils::Reserve(heap, limit) || !ShannonBase::Utils::Reserve(m_keys, limit * width) ||
      !ShannonBase::Utils::Reserve(m_topn_payload, limit) || !ShannonBase::Utils::Reserve(m_order, limit))
    return AllocationError("Rapid sort top-N slots allocation failed");

  auto slot_key = [this, width](uint32_t slot) { return m_keys.data() + size_t{slot} * width; };
  auto worse = [&](uint32_t a, uint32_t b) {
    const int c = memcmp(slot_key(a), slot_key(b), width);
    return c < 0 || (c == 0 && a < b);
  };

  size_t total{0};
  for (;;) {
    const long rows = FetchBlock();
    if (rows < 0) return true;

    if (rows == 0) break;

    total += rows;
    if (limit == 0) continue;

    for (long r = 0; r < rows; ++r) {
      const uchar *key = m_block_keys.data() + r * width;
      uint32_t slot;
      if (heap.size() < limit) {
        slot = static_cast<uint32_t>(heap.size());
        m_keys.resize(m_keys.size() + width);
        m_topn_payload.emplace_back();
      } else {
        if (memcmp(key, slot_key(heap.front()), width) >= 0) continue;

        std::pop_heap(heap.begin(), heap.end(), worse);
        slot = heap.back();
        heap.pop_back();
      }

      size_t length{m_row_width};
      const uchar *payload{nullptr};
      if (m_batch_source == nullptr) {
        payload = BlockPayload(r, &length);
        if (payload == nullptr) return true;
      }

      memcpy(m_keys.data() + size_t{slot} * width, key, width);
      if (!ShannonBase::Utils::Reserve(m_topn_payload[slot], length))
        return AllocationError("Rapid sort top-N payload allocation failed");

      auto &slot_payload = m_topn_payload[slot];
      if (payload != nullptr) {
        slot_payload.assign(pointer_cast<const char *>(payload), length);
      } else {
        slot_payload.resize(length);
        WriteBatchPayload(r, reinterpret_cast<uchar *>(slot_payload.data()));
      }
      heap.push_back(slot);
      std::push_heap(heap.begin(), heap.end(), worse);
    }
  }

  RapidMonitor::rapid_counter_vectorized_sort_rows(total);
  std::sort(heap.begin(), heap.end(), worse);
  m_order.assign(heap.begin(), heap.end());
  return false;
}

VectorizedSortIterator::SpillStream VectorizedSortIterator::OpenSpill(const char *prefix) {
  const size_t buffer_bytes = ResMgmt::TempFile::BufferBytesFor(m_aux_memory.limit(), m_aux_memory.used());
  if (buffer_bytes == 0) {
    AllocationError("Rapid sort spill workspace is exhausted");
    return {};
  }

  struct Owner {
    ResMgmt::BoundedMemoryResource::Reservation file_memory;
    ResMgmt::TempFile file;

    Owner(ResMgmt::BoundedMemoryResource *memory, const char *name, THD *query, size_t buffer)
        : file_memory(memory, buffer), file(name, query, buffer) {}
  };

  std::shared_ptr<Owner> owner;
  if (!ShannonBase::Utils::Allocation([&] {
        owner = std::allocate_shared<Owner>(std::pmr::polymorphic_allocator<Owner>(&m_aux_memory), &m_aux_memory,
                                            prefix, thd(), buffer_bytes);
      })) {
    AllocationError("Rapid sort spill descriptor allocation failed");
    return {};
  }
  if (!owner->file) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort could not create a spill file");
    return {};
  }

  return SpillStream(owner, &owner->file);
}

bool VectorizedSortIterator::WriteRunRecord(Run *run, const uchar *key, const uchar *payload, size_t length) {
  DBUG_EXECUTE_IF("rapid_sort_spill_write_error", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Injected Rapid sort spill write failure");
    return true;
  });

  if (thd()->killed) {
    thd()->send_kill_message();
    return true;
  }
  // Leave room for input buffers, vector/string growth and stdio buffers.
  const size_t head_limit = m_memory_budget / (4 * kMaxOpenRuns);
  if (length > UINT32_MAX || m_key_width > head_limit || length > head_limit - m_key_width) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort row exceeds the bounded merge memory budget");
    return true;
  }

  const uint64_t bytes = m_key_width + sizeof(uint32_t) + length;
  const uint32_t packed_length = static_cast<uint32_t>(length);
  m_max_record_bytes = std::max(m_max_record_bytes, static_cast<size_t>(bytes));
  // A run is written and read in separate phases. Reuse its read-ahead
  // buffer to amortize spill admission and space accounting over many rows.
  if (bytes > run->read_buffer.size() - run->read_size && FlushRun(*run)) return true;

  if (bytes <= run->read_buffer.size()) {
    uchar *to = run->read_buffer.data() + run->read_size;
    std::memcpy(to, key, m_key_width);
    std::memcpy(to + m_key_width, &packed_length, sizeof(packed_length));
    if (length) std::memcpy(to + m_key_width + sizeof(packed_length), payload, length);
    run->read_size += bytes;
  } else {
    ResMgmt::SpillIoScope io(thd(), run->file->fd());
    if (!io) return true;

    if (!run->file->append({{key, m_key_width}, {&packed_length, sizeof(packed_length)}, {payload, length}})) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort could not write its spill file");
      return true;
    }
  }

  run->bytes += bytes;
  ++run->remaining;
  return false;
}

bool VectorizedSortIterator::FlushRun(Run &run) {
  if (!run.read_size) return false;

  ResMgmt::SpillIoScope io(thd(), run.file->fd());
  if (!io) return true;

  if (!run.file->append(run.read_buffer.data(), run.read_size)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort could not write its spill file");
    return true;
  }

  run.read_size = 0;
  return false;
}

bool VectorizedSortIterator::WriteDescriptor(ResMgmt::TempFile &manifest, Run &run) {
  if (FlushRun(run)) return true;

  const uint64_t descriptor[] = {run.offset, run.bytes, run.remaining};
  if (!manifest.append(descriptor, sizeof(descriptor))) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort could not write its run manifest within the spill limit");
    return true;
  }

  return false;
}

bool VectorizedSortIterator::ReadDescriptor(ResMgmt::TempFile &manifest, const SpillStream &file, Run *run) {
  uint64_t descriptor[3];
  if (!manifest.read(descriptor, sizeof(descriptor)) || descriptor[1] > UINT64_MAX - descriptor[0] ||
      descriptor[2] > SIZE_MAX)
    return true;

  run->file = file;
  run->offset = run->read_offset = descriptor[0];
  run->bytes = descriptor[1];
  run->end_offset = descriptor[0] + descriptor[1];
  run->remaining = static_cast<size_t>(descriptor[2]);
  return false;
}

bool VectorizedSortIterator::SpillRun() {
  if (SortBuffered()) return true;

  if (!m_spool) m_spool = OpenSpill("rapid_sort");
  if (!m_manifest) m_manifest = OpenSpill("rapid_sort_manifest");
  if (!m_spool || !m_manifest) return true;

  Run run(&m_aux_memory);
  run.file = m_spool;
  run.offset = m_spool->tell();
  for (const uint32_t idx : m_order) {
    if (WriteRunRecord(&run, m_keys.data() + size_t{idx} * m_key_width, m_payload.data() + m_payload_offsets[idx],
                       m_payload_offsets[idx + 1] - m_payload_offsets[idx]))
      return true;
  }

  if (WriteDescriptor(*m_manifest, run)) return true;

  ++m_spool_run_count;
  RapidMonitor::rapid_counter_vectorized_sort_spill_rows(m_order.size());
  // clear() retained capacity and triggered another spill immediately.
  std::pmr::vector<uchar>(&m_sort_memory).swap(m_keys);
  std::pmr::vector<uchar>(&m_sort_memory).swap(m_payload);
  std::pmr::vector<size_t>(&m_sort_memory).swap(m_payload_offsets);
  if (!ShannonBase::Utils::Reserve(m_payload_offsets, 1))
    return AllocationError("Rapid sort payload offsets allocation failed");

  m_payload_offsets.push_back(0);
  std::pmr::vector<uint32_t>(&m_sort_memory).swap(m_order);
  return false;
}

bool VectorizedSortIterator::ReadRunBytes(Run *run, void *data, size_t length) {
  auto *out = static_cast<uchar *>(data);
  while (length != 0) {
    if (thd()->killed) {
      thd()->send_kill_message();
      return true;
    }

    if (run->read_pos == run->read_size) {
      if (run->read_offset >= run->end_offset) return true;

      const size_t bytes =
          static_cast<size_t>(std::min<uint64_t>(run->read_buffer.size(), run->end_offset - run->read_offset));
      // Each head has its own read-ahead buffer and offset. pread avoids
      // thrashing a shared stdio buffer as the merge switches between runs.
      ResMgmt::SpillIoScope io(thd(), run->file->fd());
      if (!io) return true;

      if (my_pread(run->file->fd(), run->read_buffer.data(), bytes, run->read_offset, MYF(0)) != bytes) return true;

      run->read_offset += bytes;
      run->read_pos = 0;
      run->read_size = bytes;
    }

    const size_t bytes = std::min(length, run->read_size - run->read_pos);
    std::memcpy(out, run->read_buffer.data() + run->read_pos, bytes);
    out += bytes;
    length -= bytes;
    run->read_pos += bytes;
  }

  return false;
}

bool VectorizedSortIterator::AdvanceRun(Run *run) {
  if (run->remaining == 0) {
    run->file.reset();
    run->key.clear();
    std::pmr::string(&m_aux_memory).swap(run->payload);
    return false;
  }

  uint32_t length{0};
  if (!ShannonBase::Utils::Reserve(run->key, m_key_width))
    return AllocationError("Rapid sort merge key allocation failed");

  run->key.resize(m_key_width);
  if (ReadRunBytes(run, run->key.data(), m_key_width) || ReadRunBytes(run, &length, sizeof(length))) return true;

  const size_t head_limit = m_memory_budget / (4 * kMaxOpenRuns);
  if (m_key_width > head_limit || length > head_limit - m_key_width) return true;

  if (!ShannonBase::Utils::Reserve(run->payload, length))
    return AllocationError("Rapid sort merge payload allocation failed");

  run->payload.resize(length);
  if (ReadRunBytes(run, run->payload.data(), length)) return true;

  --run->remaining;
  return false;
}

bool VectorizedSortIterator::MergePass() {
  auto output = OpenSpill("rapid_sort_merge");
  auto manifest = OpenSpill("rapid_sort_manifest");
  if (!output || !manifest || m_spool->flush() || m_manifest->rewind()) return true;

  uint64_t next_runs{0};
  for (uint64_t first = 0; first < m_spool_run_count; first += MergeFanIn()) {
    const size_t count = static_cast<size_t>(std::min<uint64_t>(MergeFanIn(), m_spool_run_count - first));
    std::pmr::vector<Run> inputs(&m_aux_memory);
    if (!ShannonBase::Utils::Reserve(inputs, count))
      return AllocationError("Rapid sort merge inputs allocation failed");

    for (size_t i = 0; i < count; ++i) inputs.emplace_back(&m_aux_memory);
    for (auto &input : inputs) {
      if (ReadDescriptor(*m_manifest, m_spool, &input) || AdvanceRun(&input)) return true;
    }

    Run merged(&m_aux_memory);
    merged.file = output;
    merged.offset = output->tell();
    for (;;) {
      size_t winner = count;
      for (size_t i = 0; i < count; ++i) {
        if (!inputs[i].key.empty() &&
            (winner == count || std::memcmp(inputs[i].key.data(), inputs[winner].key.data(), m_key_width) < 0))
          winner = i;
      }

      if (winner == count) break;

      Run &input = inputs[winner];
      if (WriteRunRecord(&merged, input.key.data(), pointer_cast<const uchar *>(input.payload.data()),
                         input.payload.size()) ||
          AdvanceRun(&input))
        return true;
    }

    if (WriteDescriptor(*manifest, merged)) return true;

    ++next_runs;
  }
  // Release the previous pass only after every output run and descriptor was
  // written. At most four anonymous files and eight merge heads are live.
  m_spool = std::move(output);
  m_manifest = std::move(manifest);
  m_spool_run_count = next_runs;
  return false;
}

bool VectorizedSortIterator::StartMerge() {
  decltype(m_chunks)(&m_aux_memory).swap(m_chunks);
  decltype(m_block_keys)(&m_aux_memory).swap(m_block_keys);
  decltype(m_row_image)(&m_aux_memory).swap(m_row_image);
  m_row_buffer.set(static_cast<char *>(nullptr), 0, &my_charset_bin);
  decltype(m_row_storage)(&m_aux_memory).swap(m_row_storage);
  // The final heap merge shares one spool across all runs. If every
  // cursor fits, avoid a full intermediate read/write pass. Keep half
  // the remaining grant for allocator growth and output transport.
  const size_t cursor = sizeof(Run) + sizeof(size_t) + m_max_record_bytes;
  const size_t free = m_aux_memory.limit() - m_aux_memory.used();
  const size_t final_fan_in = std::max(MergeFanIn(), free / 2 / cursor);
  while (m_spool_run_count > final_fan_in) {
    if (MergePass()) {
      if (!thd()->is_error()) my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort merge pass failed");
      return true;
    }
  }

  if (m_spool->flush() || m_manifest->rewind()) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort could not prepare its spill files for reading");
    return true;
  }

  m_runs.clear();
  if (!ShannonBase::Utils::Reserve(m_runs, static_cast<size_t>(m_spool_run_count)) ||
      !ShannonBase::Utils::Reserve(m_merge_heap, static_cast<size_t>(m_spool_run_count)))
    return AllocationError("Rapid sort merge heads allocation failed");

  for (size_t i = 0; i < m_spool_run_count; ++i) m_runs.emplace_back(&m_aux_memory);
  for (size_t i = 0; i < m_runs.size(); ++i) {
    if (ReadDescriptor(*m_manifest, m_spool, &m_runs[i]) || AdvanceRun(&m_runs[i])) {
      if (!thd()->is_error()) my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort could not read its spill file");
      return true;
    }

    if (!m_runs[i].key.empty()) m_merge_heap.push_back(i);
  }

  m_manifest.reset();
  m_spool.reset();
  const size_t width = m_key_width;
  std::make_heap(m_merge_heap.begin(), m_merge_heap.end(), [this, width](size_t a, size_t b) {
    const int c = memcmp(m_runs[a].key.data(), m_runs[b].key.data(), width);
    return c > 0 || (c == 0 && a > b);
  });
  return false;
}

// The emitted run is advanced only on the next call: its payload buffer backs
// the fields just loaded, BLOB pointers included.
int VectorizedSortIterator::ReadMerged(const uchar **row) {
  const size_t width = m_key_width;
  auto later = [this, width](size_t a, size_t b) {
    const int c = memcmp(m_runs[a].key.data(), m_runs[b].key.data(), width);
    return c > 0 || (c == 0 && a > b);
  };

  if (m_last_run != SIZE_MAX) {
    Run &run = m_runs[m_last_run];
    if (AdvanceRun(&run)) {
      if (!thd()->is_error()) my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort could not read its spill file");
      return 1;
    }

    if (!run.key.empty()) {
      m_merge_heap.push_back(m_last_run);
      std::push_heap(m_merge_heap.begin(), m_merge_heap.end(), later);
    }

    m_last_run = SIZE_MAX;
  }

  if (m_merge_heap.empty()) return -1;

  std::pop_heap(m_merge_heap.begin(), m_merge_heap.end(), later);
  const size_t top = m_merge_heap.back();
  m_merge_heap.pop_back();
  *row = pointer_cast<const uchar *>(m_runs[top].payload.data());
  m_last_run = top;
  return 0;
}

bool VectorizedSortIterator::Init() { return InitImpl(); }

bool VectorizedSortIterator::InitImpl() {
  if (!m_memory_reservation) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid query memory reservation exhausted");
    return true;
  }

  DBUG_EXECUTE_IF("rapid_iterator_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid iterator allocation failure");
    return true;
  });

  DBUG_EXECUTE_IF("rapid_sort_aux_bad_alloc", {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort auxiliary memory exhausted");
    return true;
  });

  if (ResetState()) return true;

  // Sizing: one key descriptor per sort field, then the input-row image.
  if (m_key_parts.empty()) {
    for (uint i = 0; i < m_filesort->sort_order_length(); ++i) {
      st_sort_field &sf = m_filesort->sortorder[i];
      KeyPart kp;
      Item *item = sf.item->real_item();
      if (item->type() == Item::FIELD_ITEM) {
        kp.field = down_cast<Item_field *>(item)->field;
        kp.width = KeyPartWidth(kp.field);
        kp.reverse = sf.reverse;
        kp.maybe_null = kp.field->is_nullable() || kp.field->table->is_nullable();
      } else {
        kp.expression = &sf;
        kp.width = sortlength(thd(), &sf, 1);
      }
      m_key_width += kp.width + (kp.maybe_null ? 1 : 0);

      if (!ShannonBase::Utils::Grow(m_key_parts, m_key_parts.size() + 1))
        return AllocationError("Rapid sort key descriptors allocation failed");

      m_key_parts.push_back(kp);
    }
  }

  // StoreFromTableBuffers() relies on the caller's reservation unless a BLOB is involved.
  const size_t input_bytes = pack_rows::ComputeRowSizeUpperBound(m_tables);
  if (input_bytes > m_memory_budget / 4) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort row exceeds its input memory budget");
    return true;
  }

  if (!PrepareBudgetedString(&m_row_buffer, &m_row_storage, input_bytes)) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort row exceeds its input memory budget");
    return true;
  }

  if (m_source->Init()) return true;

  // Batch layout, then the retained row image and the DISTINCT key scratch.
  m_batch_eof = false;
  SetupBatch();
  if (thd()->is_error()) return true;

  if (!ShannonBase::Utils::Reserve(m_row_image, m_row_width))
    return AllocationError("Rapid sort row image allocation failed");

  m_limit = m_filesort->limit;
  if (m_filesort->m_remove_duplicates) {
    if (!ShannonBase::Utils::Reserve(m_distinct_key, m_key_width))
      return AllocationError("Rapid sort distinct key allocation failed");

    m_distinct_key.resize(m_key_width);
  }

  // Consume the whole input: top-N keeps only `limit` rows, otherwise full sort.
  const bool top_n = CanUseTopN();
  const bool failed = top_n ? SinkTopN() : Sink();

  if (!failed) {
    Opt_trace_object wrapper(&thd()->opt_trace);
    Opt_trace_object trace(&thd()->opt_trace, "rapid_vectorized_sort");
    trace.add("remove_duplicates", m_filesort->m_remove_duplicates)
        .add("memory_grant_bytes", static_cast<ulonglong>(m_memory_reservation.bytes()))
        .add("key_bytes", static_cast<ulonglong>(m_key_width))
        .add("batch_input", m_batch_source != nullptr)
        .add("top_n", top_n)
        .add("radix_runs", static_cast<ulonglong>(m_radix_runs))
        .add("comparison_runs", static_cast<ulonglong>(m_comparison_runs))
        .add("merge_runs", static_cast<ulonglong>(m_spool_run_count))
        .add("spilled", m_spool_run_count != 0);
  }

  return failed;
}

int VectorizedSortIterator::NextPayload(const uchar **row) {
  if (m_emitted >= m_limit) return -1;

  for (;;) {
    if (m_filesort->m_remove_duplicates && thd()->killed) {
      thd()->send_kill_message();
      return 1;
    }

    const uchar *key;
    if (!m_runs.empty()) {
      const int result = ReadMerged(row);
      if (result != 0) return result;

      key = m_runs[m_last_run].key.data();
    } else {
      if (m_next >= m_order.size()) return -1;

      const uint32_t index = m_order[m_next++];
      key = m_keys.data() + size_t{index} * m_key_width;
      *row = m_topn_payload.empty() ? m_payload.data() + m_payload_offsets[index]
                                    : pointer_cast<const uchar *>(m_topn_payload[index].data());
    }
    // Per-run compaction alone misses duplicates in different spill runs.
    // Keep the previous emitted key across Read/ReadBatch calls and count LIMIT
    // only after deduplication. ReadMerged retains this row until the next call.
    if (m_filesort->m_remove_duplicates) {
      if (m_have_distinct_key && memcmp(key, m_distinct_key.data(), m_key_width) == 0) continue;

      memcpy(m_distinct_key.data(), key, m_key_width);
      m_have_distinct_key = true;
    }

    ++m_emitted;
    return 0;
  }
}

bool VectorizedSortIterator::LoadTailRow() {
  if (!ShannonBase::Utils::Reserve(m_row_image, m_row_width))
    return AllocationError("Rapid sort tail row image allocation failed");

  m_row_image.resize(m_row_width);
  for (const auto &field : m_payload_fields) {
    const ColumnChunk *source{nullptr};
    for (const auto &chunk : m_output_tail) {
      if (chunk.valid() && chunk.source_field() == field.field) source = &chunk;
    }

    if (source == nullptr) return true;

    uchar *to = m_row_image.data() + field.offset;
    to[0] = source->nullable_fast(m_output_tail_start);
    if (to[0] == 0) memcpy(to + 1, source->data_fast(m_output_tail_start), field.width);
  }

  ++m_output_tail_start;
  --m_output_tail_count;
  return LoadRow(m_row_image.data());
}

int VectorizedSortIterator::Read() {
  if (m_output_tail_count != 0) return LoadTailRow() ? 1 : 0;

  const uchar *row{nullptr};
  const int result = NextPayload(&row);
  return result == 0 ? (LoadRow(row) ? 1 : 0) : result;
}

int VectorizedSortIterator::ReadBatch(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  return ReadBatchImpl(chunks, capacity, rows);
}

int VectorizedSortIterator::ReadBatchImpl(std::pmr::vector<ColumnChunk> &chunks, size_t capacity, size_t &rows) {
  rows = 0;
  auto report_batches = create_scope_guard([&] {
    if (rows != 0) RAPID_COUNT(query_vectorized_sort_batch_rows_total, rows);
  });
  if (!SupportsBatchRead()) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort cannot expose packed SQL rows as column chunks");
    return 1;
  }

  capacity = std::min(capacity, m_batch_capacity);
  m_output_columns.clear();
  if (!ShannonBase::Utils::Reserve(m_output_columns, chunks.size())) {
    AllocationError("Rapid sort output schema allocation failed");
    return 1;
  }

  for (const auto &chunk : chunks) {
    const PayloadField *column{nullptr};
    if (chunk.valid()) {
      for (const auto &field : m_payload_fields) {
        if (field.field == chunk.source_field()) column = &field;
      }

      if (column == nullptr || column->width != chunk.width()) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), "Rapid sort batch schema does not match retained columns");
        return 1;
      }
    }

    m_output_columns.push_back(column);
  }

  while (rows < capacity) {
    if (thd()->killed) {
      thd()->send_kill_message();
      return 1;
    }

    if (m_output_tail_count != 0) {
      if (chunks.size() != m_output_tail.size()) return 1;

      for (size_t i = 0; i < chunks.size(); ++i) {
        if (chunks[i].valid() && !chunks[i].append_from(m_output_tail[i], m_output_tail_start)) return 1;
      }

      ++m_output_tail_start;
      --m_output_tail_count;
    } else {
      const uchar *row{nullptr};
      const int result = NextPayload(&row);
      if (result != 0) return result == -1 ? HA_ERR_END_OF_FILE : result;

      for (size_t i = 0; i < chunks.size(); ++i) {
        auto &chunk = chunks[i];
        if (!chunk.valid()) continue;

        const PayloadField *column = m_output_columns[i];
        const uchar *value = row + column->offset;
        if (!chunk.add(value + 1, column->width, value[0] != 0)) return 1;
      }
    }

    ++rows;
  }

  return 0;
}

bool VectorizedSortIterator::PushbackBatchTail(const std::pmr::vector<ColumnChunk> &chunks, size_t from, size_t total) {
  return PushbackBatchTailShared(chunks, from, total, &m_output_tail, &m_output_tail_start, &m_output_tail_count,
                                 nullptr, &m_aux_memory);
}

void VectorizedSortIterator::SetNullRowFlag(bool is_null_row) {
  for (TABLE *table : m_filesort->tables) {
    is_null_row ? table->set_null_row() : table->reset_null_row();
  }
}
}  // namespace Executor
}  // namespace ShannonBase
