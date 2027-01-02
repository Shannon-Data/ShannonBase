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

   Copyright (c) 2023 - 2026, Shannon Data AI and/or its affiliates.
*/
#ifndef __SHANNONBASE_DECIMAL_NATIVE_H__
#define __SHANNONBASE_DECIMAL_NATIVE_H__

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

#include "include/field_types.h"
#include "include/my_inttypes.h"
#include "sql-common/my_decimal.h"
#include "sql/field.h"
#include "storage/rapid_engine/include/rapid_arch_inf.h"
#include "storage/rapid_engine/include/rapid_const.h"

namespace ShannonBase {
namespace Utils {
namespace Decimal {
// Native DECIMAL slots hold the exact scaled integer (value * 10^scale) in a
// little-endian two's-complement slot. The width mirrors DuckDB's integer
// tiers; columns wider than 38 digits keep MySQL's packed image.
inline uint8_t WidthForPrecision(unsigned precision) {
  if (precision == 0 || precision > 38) return 0;

  if (precision <= 4) return 2;
  if (precision <= 9) return 4;
  if (precision <= 18) return 8;
  return 16;
}

inline uint8_t WidthForField(const Field *field) {
  if (field == nullptr || field->type() != MYSQL_TYPE_NEWDECIMAL) return 0;

  const auto *decimal = down_cast<const Field_new_decimal *>(field);
  return WidthForPrecision(decimal->precision);
}

inline uint8_t WidthFor(const Field_new_decimal *field) {
  return field == nullptr ? 0 : WidthForPrecision(field->precision);
}

// Load one native scaled integer. `width` is 2, 4, 8 or 16.
inline bool Load(const uchar *slot, uint8_t width, int128_t *out) {
  if (slot == nullptr || out == nullptr) return false;

  switch (width) {
    case 2: {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      int16_t raw;
      std::memcpy(&raw, slot, sizeof(raw));
      *out = raw;
#else
      const uint16_t raw = static_cast<uint16_t>(slot[0]) | (static_cast<uint16_t>(slot[1]) << 8);
      *out = static_cast<int16_t>(raw);
#endif
      return true;
    }
    case 4: {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      int32_t raw;
      std::memcpy(&raw, slot, sizeof(raw));
      *out = raw;
#else
      uint32_t raw{0};
      for (unsigned i = 0; i < 4; ++i) raw |= static_cast<uint32_t>(slot[i]) << (8 * i);
      *out = static_cast<int32_t>(raw);
#endif
      return true;
    }
    case 8: {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      int64_t raw;
      std::memcpy(&raw, slot, sizeof(raw));
      *out = raw;
#else
      uint64_t raw{0};
      for (unsigned i = 0; i < 8; ++i) raw |= static_cast<uint64_t>(slot[i]) << (8 * i);
      *out = static_cast<int64_t>(raw);
#endif
      return true;
    }
    case 16: {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      int128_t raw;
      std::memcpy(&raw, slot, sizeof(raw));
      *out = raw;
#else
      uint128_t raw{0};
      for (unsigned i = 0; i < 16; ++i) raw |= static_cast<uint128_t>(slot[i]) << (8 * i);
      *out = static_cast<int128_t>(raw);
#endif
      return true;
    }
    default:
      return false;
  }
}

inline bool Load64(const uchar *slot, uint8_t width, int64_t *out) {
  if (out == nullptr || (width != 2 && width != 4 && width != 8)) return false;

  int128_t value{0};
  if (!Load(slot, width, &value)) return false;

  *out = static_cast<int64_t>(value);
  return true;
}

// Store one native scaled integer. `width` is 2, 4, 8 or 16.
inline void Store(int128_t value, uint8_t width, uchar *slot) {
  if (slot == nullptr) return;

  const uint128_t bits = static_cast<uint128_t>(value);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  if (width <= sizeof(bits)) {
    std::memcpy(slot, &bits, width);
    return;
  }
#endif
  for (uint8_t i = 0; i < width; ++i) slot[i] = static_cast<uchar>(bits >> (8 * i));
}

// Fast decode for the three-group DECIMAL(15,2) layout (2+4+1 bytes).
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

// Decode MySQL's packed DECIMAL(p,s) image into its exact scaled integer for
// precision <= 18. Wider columns use DecodePackedToScaled() instead.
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

// Decode MySQL's packed NEWDECIMAL directly to an exact scaled integer. Up to
// 18 digits use the 64-bit layout; wider values (through precision 38, and
// beyond for fallback columns) use int128 with overflow checks.
inline bool DecodePackedToScaled(const uint8_t *data, size_t bytes, unsigned precision, unsigned scale, int128_t *out) {
  if (data == nullptr || out == nullptr || precision == 0 || precision > DECIMAL_MAX_PRECISION || scale > precision ||
      scale > DECIMAL_MAX_SCALE)
    return false;

  if (precision <= 18) {
    int64_t value{0};
    if (!DecodePackedDecimal64(data, bytes, precision, scale, &value)) return false;

    *out = value;
    return true;
  }

  static constexpr unsigned kDigitBytes[] = {0, 1, 1, 2, 2, 3, 3, 4, 4, 4};
  static constexpr uint32_t kPowers[] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};

  const unsigned integers = precision - scale;
  const size_t expected = (integers / 9 + scale / 9) * 4 + kDigitBytes[integers % 9] + kDigitBytes[scale % 9];

  if (bytes != expected) return false;

  const bool negative = (data[0] & 0x80) == 0;
  const uint8_t mask = negative ? 0xff : 0;
  using Unsigned = uint128_t;
  const Unsigned limit = (Unsigned{1} << 127) - (negative ? 0 : 1);
  Unsigned value{0};
  size_t offset{0};
  const auto group = [&](unsigned digits) {
    uint32_t part{0};
    for (unsigned i = 0; i < kDigitBytes[digits]; ++i) {
      const uint8_t sign = offset == 0 ? 0x80 : 0;
      part = (part << 8) | (data[offset++] ^ mask ^ sign);
    }

    if (part >= kPowers[digits]) return false;

    // Valid DECIMAL(38) digits always fit int128. A 64-bit prefix multiplied
    // by at most 10^9 also fits, including leading-zero wide expressions.
    if (precision <= std::numeric_limits<int128_t>::digits10 || (value >> std::numeric_limits<uint64_t>::digits) == 0) {
      value = value * kPowers[digits] + part;
      return true;
    }

    Unsigned product;
    return !SHANNON_MUL_OVERFLOW(value, static_cast<Unsigned>(kPowers[digits]), &product) &&
           !SHANNON_ADD_OVERFLOW(product, static_cast<Unsigned>(part), &value) && value <= limit;
  };

  if (integers % 9 && !group(integers % 9)) return false;

  for (unsigned i = 0; i < integers / 9; ++i) {
    if (!group(9)) return false;
  }
  for (unsigned i = 0; i < scale / 9; ++i) {
    if (!group(9)) return false;
  }

  if (scale % 9 && !group(scale % 9)) return false;

  *out = negative && value != 0 ? -static_cast<int128_t>(value - 1) - 1 : static_cast<int128_t>(value);
  return true;
}

// Inverse of DecodePackedToScaled: encode a scaled integer into MySQL's packed
// binary image. No Field buffer or decimal text round trip.
inline bool EncodeScaledToPacked(int128_t value, unsigned precision, unsigned scale, uchar *output) {
  if (output == nullptr) return false;

  if (!precision || precision > DECIMAL_MAX_PRECISION || scale > precision || scale > DECIMAL_MAX_SCALE) return false;

  constexpr unsigned bytes[] = {0, 1, 1, 2, 2, 3, 3, 4, 4, 4};
  constexpr uint32_t powers[] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};
  const bool negative = value < 0;
  uint128_t magnitude = negative ? static_cast<uint128_t>(-(value + 1)) + 1 : static_cast<uint128_t>(value);
  size_t offset = decimal_bin_size(precision, scale);

  const auto group = [&](unsigned digits) {
    uint32_t part = magnitude % powers[digits];
    magnitude /= powers[digits];
    for (unsigned i = 0; i < bytes[digits]; ++i) {
      output[--offset] = static_cast<uchar>(part) ^ (negative ? 0xff : 0);
      part >>= 8;
    }
  };

  if (scale % 9) group(scale % 9);

  for (unsigned i = 0; i < scale / 9; ++i) group(9);

  const unsigned integers = precision - scale;
  for (unsigned i = 0; i < integers / 9; ++i) group(9);

  if (integers % 9) group(integers % 9);

  output[0] ^= 0x80;
  return magnitude == 0;
}

// Convert a scaled integer to my_decimal, exactly.
inline bool ScaledToMyDecimal(int128_t value, unsigned scale, my_decimal *result) {
  if (result == nullptr || scale > DECIMAL_MAX_SCALE) return false;

  // Ordered aggregation can finish hundreds of thousands of short groups.
  // Move the decimal point directly when the subtotal fits in a signed word.
  // decimal_shift strips trailing zeros. Restore the declared scale in
  // place so whole-valued subtotals need no text formatting or parsing.
  if (value >= std::numeric_limits<int64_t>::min() && value <= std::numeric_limits<int64_t>::max()) {
    my_decimal shifted;
    if (int2my_decimal(E_DEC_OK, static_cast<int64_t>(value), false, &shifted) == E_DEC_OK &&
        decimal_shift(&shifted, -static_cast<int>(scale)) == E_DEC_OK &&
        (shifted.frac == static_cast<int>(scale) ||
         (shifted.frac < static_cast<int>(scale) &&
          decimal_round(&shifted, &shifted, static_cast<int>(scale), TRUNCATE) == E_DEC_OK))) {
      *result = shifted;
      return true;
    }
  }

  char text[DECIMAL_MAX_PRECISION + 4];
  char *end = text + sizeof(text), *cursor = end;
  const bool negative = value < 0;
  uint128_t magnitude = negative ? static_cast<uint128_t>(-(value + 1)) + 1 : static_cast<uint128_t>(value);
  unsigned digits{0};
  do {
    if (scale != 0 && digits == scale) *--cursor = '.';
    *--cursor = static_cast<char>('0' + static_cast<int>(magnitude % 10));
    magnitude /= 10;
    ++digits;
  } while (magnitude != 0 || digits <= scale);
  if (negative) *--cursor = '-';

  return str2my_decimal(E_DEC_FATAL_ERROR, cursor, end - cursor, &my_charset_bin, result) <= 1;
}

// Return-by-value form for callers that treat an unrepresentable value as
// zero instead of propagating a conversion error.
inline my_decimal ScaledToMyDecimalOrZero(int128_t value, unsigned scale) {
  my_decimal result;
  if (!ScaledToMyDecimal(value, scale, &result)) int2my_decimal(E_DEC_OK, 0, false, &result);
  return result;
}

inline double ScaledToDouble(int128_t value, unsigned scale) {
  double result = static_cast<double>(value);
  for (unsigned i = 0; i < scale; ++i) result /= 10.0;
  return result;
}

// Read a value slot for `field`: native scaled integer when the column uses the
// native encoding, otherwise the packed MySQL image (precision > 38).
inline bool DecodeSlot(const Field *field, const uchar *slot, size_t width, int128_t *out) {
  if (field == nullptr || slot == nullptr || out == nullptr || field->type() != MYSQL_TYPE_NEWDECIMAL) return false;

  const auto *decimal = down_cast<const Field_new_decimal *>(field);
  const uint8_t native_width = WidthForPrecision(decimal->precision);
  if (native_width != 0) return width == native_width && Load(slot, native_width, out);

  return DecodePackedToScaled(slot, width, decimal->precision, decimal->decimals(), out);
}

// Decode a MySQL packed-decimal record image into a native slot. Returns false
// when the column is not native or the image cannot be decoded.
inline bool EncodeFieldImageToSlot(const Field *field, const uchar *image, size_t image_len, uchar *slot) {
  if (field == nullptr || image == nullptr || slot == nullptr) return false;

  const uint8_t native_width = WidthForField(field);
  if (native_width == 0) return false;

  const auto *decimal = down_cast<const Field_new_decimal *>(field);
  int128_t scaled{0};
  if (!DecodePackedToScaled(image, image_len, decimal->precision, decimal->decimals(), &scaled)) return false;

  Store(scaled, native_width, slot);
  return true;
}

// Write the MySQL record image of `field` from one slot (native or packed).
// Returns false only when the slot cannot be decoded.
inline bool StoreSlotToField(Field *field, const uchar *slot, size_t width) {
  if (field == nullptr) return false;

  if (field->type() == MYSQL_TYPE_NEWDECIMAL) {
    const uint8_t native_width = WidthForField(field);
    if (native_width != 0) {
      int128_t value{0};
      if (width < native_width || !Load(slot, native_width, &value)) return false;

      const auto *decimal = down_cast<const Field_new_decimal *>(field);
      uchar packed[DECIMAL_MAX_FIELD_SIZE];
      if (!EncodeScaledToPacked(value, decimal->precision, decimal->decimals(), packed)) return false;

      std::memcpy(const_cast<uchar *>(field->data_ptr()), packed, field->pack_length());
      return true;
    }
  }

  field->pack(const_cast<uchar *>(field->data_ptr()), slot, width);
  return true;
}
}  // namespace Decimal
}  // namespace Utils
}  // namespace ShannonBase
#endif  // __SHANNONBASE_DECIMAL_NATIVE_H__
