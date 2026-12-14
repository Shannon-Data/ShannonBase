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
#ifndef __SHANNONBASE_RAPID_TABLE_META_H__
#define __SHANNONBASE_RAPID_TABLE_META_H__
#include <atomic>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include "include/field_types.h"  // enum_field_types
#include "include/my_base.h"      // ha_rows
#include "my_inttypes.h"

#include "storage/rapid_engine/compress/algorithms.h"
#include "storage/rapid_engine/compress/dictionary/dictionary.h"
#include "storage/rapid_engine/include/rapid_const.h"
#include "storage/rapid_engine/include/rapid_table_info.h"

class Field;

namespace ShannonBase {
namespace Imcs {
class ColumnStatistics;

struct SHANNON_ALIGNAS TableConfig {
  std::string tenant_name{SHANNON_DATA_AREA_NAME};
  uint64 max_table_mem_size{SHANNON_DEFAULT_MEMORY_SIZE};
  uint64 rows_per_imcu{SHANNON_ROWS_IN_CHUNK};
};

struct FieldMetadata {
  Field *source_fld{nullptr};
  uint32 field_id{0};
  std::string field_name;
  enum_field_types type{MYSQL_TYPE_NULL};
  size_t pack_length{0};
  size_t normalized_length{0};
  bool nullable{false};
  bool is_key{false};
  bool is_secondary_field{false};

  Compress::COMPRESS_LEVEL compression_level{Compress::COMPRESS_LEVEL::DEFAULT};
  Compress::ENCODING_TYPE encoding{};
  const CHARSET_INFO *charset{nullptr};
  std::shared_ptr<Compress::Dictionary> dictionary;

  double global_min{0.0}, global_max{0.0f};
  size_t distinct_count{0};
  double null_ratio{0.0};

  std::unique_ptr<ColumnStatistics> statistics{nullptr};

  // Defined out of line (table.cpp), where col0stats.h is complete. Without
  // this, every translation unit that destroys a FieldMetadata -- e.g. through
  // TableMetadata's vector -- would need the complete ColumnStatistics type.
  FieldMetadata() = default;
  ~FieldMetadata();
  FieldMetadata(FieldMetadata &&) noexcept;
  FieldMetadata &operator=(FieldMetadata &&) noexcept;
};

struct KeyPart {
  uint8 null_bit{0};
  uint key_field_ind{0};
  uint16 key_part_flag{0}; /* 0 or HA_REVERSE_SORT */
  uint16 length{0};
};

struct Key {
  std::string key_name;
  uint key_length{0};

  // ART compares encoded bytes lexicographically. When the byte encoding does
  // not preserve MySQL sort-key ordering (CHAR/DECIMAL/collated keys), the ART
  // index is still usable for exact-match point lookups (locate_row), but range
  // scans must not be advertised. Default false (opt-in): a code path that
  // forgets to set it must not advertise range scans over an encoding whose byte
  // order it never verified.
  bool art_ordering_preserving{false};

  std::vector<KeyPart> key_parts;
};

struct SHANNON_ALIGNAS TableMetadata {
  // Basic information
  size_t table_size{0};
  std::string db_name;
  std::string table_name;
  table_id_t table_id{0};

  bool db_low_byte_first{false}; /* Portable row format */
  // Column information
  uint32 num_columns{0};
  std::vector<FieldMetadata> fields;
  std::vector<Key> keys;  // key name <-->key part info.
  std::vector<ulong> col_offsets;
  std::vector<ulong> null_byte_offsets;
  std::vector<ulong> null_bitmasks;

  // IMCU configuration
  size_t rows_per_imcu{SHANNON_ROWS_IN_CHUNK};  // Default 81920

  // Global statistics
  std::atomic<uint64> total_imcus{0};
  std::atomic<uint64> total_rows{0};
  std::atomic<uint64> deleted_rows{0};
  std::atomic<uint64> version_count{0};

  std::atomic<uint64> mysql_access_count{0};                 // MySQL access counts.
  std::atomic<uint64> heatwave_access_count{0};              // Rapid access counts.
  double importance{0.0};                                    // importance score.
  std::atomic<time_t> last_accessed{std::time(nullptr)};     // the laste access time.
  load_type_t load_type{load_type_t::USER};                  // load type.
  load_status_t status{load_status_t::AVAIL_RPDGSTABSTATE};  // loaded status

  std::atomic<ha_rows> stat_n_rows{0};
  std::atomic<time_t> stat_last_updated{0};

  inline ha_rows active_rows() const noexcept {
    uint64 t = total_rows.load(std::memory_order_acquire);
    uint64 d = deleted_rows.load(std::memory_order_acquire);
    return static_cast<ha_rows>(t > d ? t - d : 0);
  }

  void update_stat_n_rows() noexcept {
    stat_n_rows.store(active_rows(), std::memory_order_release);
    stat_last_updated.store(std::time(nullptr), std::memory_order_relaxed);
  }
};
}  // namespace Imcs
}  // namespace ShannonBase
#endif  //__SHANNONBASE_RAPID_TABLE_META_H__