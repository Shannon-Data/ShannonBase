/* Copyright (c) 2019, 2026, Oracle and/or its affiliates.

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
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

   Copyright (c) 2023, Shannon Data AI and/or its affiliates.
*/

#include "storage/rapid_engine/imcs/imcu.h"  //PublishFrontier

#include <cstddef>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace shannon_rapid_publish_frontier_unittest {

using ShannonBase::Imcs::PublishFrontier;

TEST(PublishFrontierTest, RestoreShorterPrefixThenAppend) {
  PublishFrontier frontier;
  frontier.restore(8);
  frontier.restore(2);
  frontier.complete(2);
  EXPECT_EQ(3u, frontier.published());
}

TEST(PublishFrontierTest, ReadersSeeInitializedPrefix) {
  constexpr size_t rows = 4096;
  std::vector<size_t> data(rows);
  PublishFrontier frontier;
  std::thread writer([&] {
    for (size_t i = 0; i < rows; ++i) {
      data[i] = i + 1;
      frontier.complete(i);
    }
  });
  size_t checked = 0;
  while (checked < rows) {
    const size_t end = frontier.published();
    for (; checked < end; ++checked) EXPECT_EQ(checked + 1, data[checked]);
    std::this_thread::yield();
  }
  writer.join();
}
}  // namespace shannon_rapid_publish_frontier_unittest
