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

   Streaming text safety helpers for LLM generation.
   Copyright (c) 2023 - , Shannon Data AI and/or its affiliates.
*/

#ifndef __SHANNONBASE_RAPID_LLM_STREAM_TEXT_H__
#define __SHANNONBASE_RAPID_LLM_STREAM_TEXT_H__

#include <algorithm>
#include <cstddef>
#include <string>

namespace ShannonBase {
namespace ML {
namespace LLM_Generate {
namespace StreamText {

// Decoders may rewrite an incomplete trailing sequence, so the tail is held back.

// Largest index <= end at which text[0..index) ends on a UTF-8 code point boundary.
inline size_t Utf8BoundaryFloor(const std::string &text, size_t end) {
  if (end == 0) return 0;

  size_t lead = end;
  size_t continuation = 0;
  while (lead > 0 && continuation < 4 && (static_cast<unsigned char>(text[lead - 1]) & 0xC0) == 0x80) {
    --lead;
    ++continuation;
  }
  if (lead == 0) return 0;

  const unsigned char first = static_cast<unsigned char>(text[lead - 1]);
  size_t width = 0;
  if ((first & 0x80) == 0)
    width = 1;
  else if ((first & 0xE0) == 0xC0)
    width = 2;
  else if ((first & 0xF0) == 0xE0)
    width = 3;
  else if ((first & 0xF8) == 0xF0)
    width = 4;
  else
    return lead - 1;
  return (lead - 1 + width <= end) ? end : lead - 1;
}

// True when the delivered text is still a prefix of `text`.
inline bool IsAppendOnly(const std::string &text, const std::string &emitted) {
  return text.size() >= emitted.size() && text.compare(0, emitted.size(), emitted) == 0;
}

// Bytes of `text` safe to deliver now; `final` releases the pending tail.
inline size_t StablePrefix(const std::string &text, size_t emitted, size_t holdback, bool final) {
  if (final) return text.size();

  // A decoder that saw an incomplete sequence usually ends the text with U+FFFD.
  static constexpr char kReplacement[] = "\xEF\xBF\xBD";
  size_t end = Utf8BoundaryFloor(text, text.size());
  if (end >= 3 && text.compare(end - 3, 3, kReplacement) == 0) end -= 3;
  if (holdback > 0) end = std::min(end, Utf8BoundaryFloor(text, text.size() > holdback ? text.size() - holdback : 0));
  return end > emitted ? end : emitted;
}

}  // namespace StreamText
}  // namespace LLM_Generate
}  // namespace ML
}  // namespace ShannonBase

#endif  // __SHANNONBASE_RAPID_LLM_STREAM_TEXT_H__
