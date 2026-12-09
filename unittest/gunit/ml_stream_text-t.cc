/* Copyright (c) 2023, 2026, Shannon Data AI and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is designed to work with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have either included with
   the program or referenced in the documentation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "ml/infra_component/llm_stream_text.h"

namespace {
using namespace ShannonBase::ML::LLM_Generate::StreamText;

// What a byte-level decoder returns for a prefix cut inside a code point.
std::string DecodeLike(const std::string &full, size_t length) {
  const size_t boundary = Utf8BoundaryFloor(full, length);
  std::string text = full.substr(0, boundary);
  if (boundary < length) text += "\xEF\xBF\xBD";
  return text;
}

// Delivers the byte prefixes of `full` and checks the stream rebuilds it.
void ExpectStreamRebuilds(const std::string &full, size_t holdback) {
  std::string emitted;
  for (size_t length = 1; length <= full.size(); ++length) {
    const std::string text = DecodeLike(full, length);
    ASSERT_TRUE(IsAppendOnly(text, emitted)) << "length=" << length;

    const size_t end = StablePrefix(text, emitted.size(), holdback, false);
    ASSERT_LE(end, text.size());
    ASSERT_EQ(end, Utf8BoundaryFloor(text, end)) << "split code point at length=" << length;
    emitted = text.substr(0, end);
  }
  emitted = full.substr(0, StablePrefix(full, emitted.size(), holdback, true));
  EXPECT_EQ(full, emitted);
}
}  // namespace

TEST(MlStreamText, BoundaryFloorDoesNotSplitCodePoints) {
  EXPECT_EQ(3u, Utf8BoundaryFloor("abc", 3));
  EXPECT_EQ(2u, Utf8BoundaryFloor("abc", 2));
  EXPECT_EQ(0u, Utf8BoundaryFloor("\xE4\xBD\xA0", 2));
  EXPECT_EQ(3u, Utf8BoundaryFloor("\xE4\xBD\xA0", 3));
  EXPECT_EQ(0u, Utf8BoundaryFloor("\xF0\x9F\x98\x80", 3));
  EXPECT_EQ(4u, Utf8BoundaryFloor("\xF0\x9F\x98\x80", 4));
  EXPECT_EQ(2u, Utf8BoundaryFloor("ab\xE4\xBD", 4));
}

TEST(MlStreamText, AppendOnlyDetectsRewrites) {
  EXPECT_TRUE(IsAppendOnly("abc", "ab"));
  EXPECT_TRUE(IsAppendOnly("abc", "abc"));
  EXPECT_FALSE(IsAppendOnly("abc", "abd"));
  EXPECT_FALSE(IsAppendOnly("ab", "abc"));
}

TEST(MlStreamText, CompleteTextIsDeliveredImmediately) {
  EXPECT_EQ(5u, StablePrefix("hello", 0, 0, false));
  EXPECT_EQ(5u, StablePrefix("hello", 5, 0, false));
  EXPECT_EQ(5u, StablePrefix("hello", 0, 0, true));
}

TEST(MlStreamText, IncompleteTailIsHeldBack) {
  // A trailing replacement character marks an incomplete code point.
  EXPECT_EQ(2u, StablePrefix("ab\xEF\xBF\xBD", 0, 0, false));
  EXPECT_EQ(5u, StablePrefix("ab\xEF\xBF\xBD", 0, 0, true));
}

TEST(MlStreamText, StopHoldbackKeepsTheTailPending) {
  EXPECT_EQ(3u, StablePrefix("hello world", 0, 8, false));
  EXPECT_EQ(4u, StablePrefix("abcd\xE4\xBD\xA0", 0, 1, false));
}

TEST(MlStreamText, ByteWiseDeliveryRebuildsTheText) {
  ExpectStreamRebuilds("ab\xE4\xBD\xA0\xE5\xA5\xBD" "c", 0);
  ExpectStreamRebuilds("\xF0\x9F\x98\x80" "done", 0);
  ExpectStreamRebuilds("The quick brown fox jumps", 8);
}
