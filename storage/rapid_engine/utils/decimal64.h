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

   The fundmental code for imcs.

   Copyright (c) 2023, Shannon Data AI and/or its affiliates.
*/
#ifndef __SHANNONBASE_DECIMAL64_H__
#define __SHANNONBASE_DECIMAL64_H__

#include <cstddef>
#include <cstdint>

namespace ShannonBase {
namespace Utils {
// Precomputed packed-decimal group layout: avoids recomputing digit grouping
// and powers for every decoded row.
struct Decimal64Layout {
  uint8_t groups{0};
  uint8_t bytes[4]{};
  uint8_t digits[4]{};
  uint32_t powers[4]{};
  size_t total_bytes{0};
  bool valid{false};
  uint8_t kind{0};
};

inline bool BuildDecimal64Layout(unsigned precision, unsigned scale, Decimal64Layout *layout) {
  if (layout == nullptr || precision == 0 || precision > 18 || scale > precision) return false;

  static constexpr unsigned dig_bytes[] = {0, 1, 1, 2, 2, 3, 3, 4, 4, 4};
  static constexpr uint32_t powers[] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};
  const unsigned integers = precision - scale;

  Decimal64Layout result;
  auto add = [&](unsigned digits) {
    if (result.groups >= 4 || digits == 0) return;
    result.digits[result.groups] = static_cast<uint8_t>(digits);
    result.bytes[result.groups] = static_cast<uint8_t>(dig_bytes[digits]);
    result.powers[result.groups] = powers[digits];
    result.total_bytes += dig_bytes[digits];
    ++result.groups;
  };

  add(integers % 9);
  for (unsigned i = 0; i < integers / 9; ++i) add(9);
  for (unsigned i = 0; i < scale / 9; ++i) add(9);
  add(scale % 9);

  result.valid = result.groups > 0;
  if (precision == 15 && scale == 2 && result.groups == 3) result.kind = 1;
  *layout = result;
  return result.valid;
}

// Decode one packed DECIMAL(15,2) group layout directly.
inline bool DecodePackedDecimal64_15_2(const uint8_t *data, int64_t *out) {
  const bool negative = (data[0] & 0x80) == 0;
  const uint8_t mask = negative ? 0xff : 0;
  const uint32_t part0 = (static_cast<uint32_t>(data[0] ^ mask ^ 0x80) << 8) | static_cast<uint32_t>(data[1] ^ mask);
  const uint32_t part1 = (static_cast<uint32_t>(data[2] ^ mask) << 24) | (static_cast<uint32_t>(data[3] ^ mask) << 16) |
                         (static_cast<uint32_t>(data[4] ^ mask) << 8) | static_cast<uint32_t>(data[5] ^ mask);
  const uint32_t part2 = static_cast<uint32_t>(data[6] ^ mask);
  if (part0 >= 10000 || part1 >= 1000000000u || part2 >= 100) return false;

  const int64_t value =
      static_cast<int64_t>(part0) * 100000000000LL + static_cast<int64_t>(part1) * 100 + static_cast<int64_t>(part2);
  *out = negative ? -value : value;
  return true;
}

// Decode using a layout whose total_bytes must equal the packed column width.
inline bool DecodePackedDecimal64(const uint8_t *data, const Decimal64Layout &layout, int64_t *out) {
  if (data == nullptr || out == nullptr || !layout.valid) return false;
  if (layout.kind == 1) return DecodePackedDecimal64_15_2(data, out);

  const bool negative = (data[0] & 0x80) == 0;
  const uint8_t mask = negative ? 0xff : 0;
  size_t offset{0};
  uint64_t value{0};

  for (uint8_t g = 0; g < layout.groups; ++g) {
    const uint8_t count = layout.bytes[g];
    uint32_t part{0};
    for (uint8_t i = 0; i < count; ++i) {
      uint8_t byte = data[offset++] ^ mask;
      if (offset == 1) byte ^= 0x80;
      part = (part << 8) | byte;
    }
    if (part >= layout.powers[g]) return false;
    value = value * layout.powers[g] + part;
  }

  *out = negative ? -static_cast<int64_t>(value) : static_cast<int64_t>(value);
  return true;
}

// Decode MySQL's packed NEWDECIMAL directly to an exact scaled integer. Up to
// 18 digits fit for both signs. Wider decimals keep the arbitrary-precision path.
// This does not restore a SQL Field or construct a my_decimal for each value.
inline bool DecodePackedDecimal64(const uint8_t *data, size_t bytes, unsigned precision, unsigned scale, int64_t *out) {
  static constexpr unsigned dig_bytes[] = {0, 1, 1, 2, 2, 3, 3, 4, 4, 4};
  static constexpr uint32_t powers[] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};
  if (data == nullptr || out == nullptr || precision == 0 || precision > 18 || scale > precision) return false;

  const unsigned integers = precision - scale;
  const size_t expected = (integers / 9 + scale / 9) * 4 + dig_bytes[integers % 9] + dig_bytes[scale % 9];

  if (bytes != expected) return false;
  if (precision == 15 && scale == 2) return DecodePackedDecimal64_15_2(data, out);

  const bool negative = (data[0] & 0x80) == 0;
  const uint8_t mask = negative ? 0xff : 0;
  size_t offset{0};
  uint64_t value{0};
  const auto group = [&](unsigned digits) {
    uint32_t part{0};
    for (unsigned i = 0; i < dig_bytes[digits]; ++i) {
      const uint8_t sign = offset == 0 ? 0x80 : 0;
      part = (part << 8) | (data[offset++] ^ mask ^ sign);
    }

    if (part >= powers[digits]) return false;

    value = value * powers[digits] + part;
    return true;
  };

  if (integers % 9 && !group(integers % 9)) return false;

  for (unsigned i = 0; i < integers / 9; ++i) {
    if (!group(9)) return false;
  }

  for (unsigned i = 0; i < scale / 9; ++i) {
    if (!group(9)) return false;
  }

  if (scale % 9 && !group(scale % 9)) return false;

  *out = negative ? -static_cast<int64_t>(value) : static_cast<int64_t>(value);
  return true;
}
}  // namespace Utils
}  // namespace ShannonBase
#endif
