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

   Copyright (c) 2026, Shannon Data AI and/or its affiliates.
*/
#ifndef __SHANNON_BINLOG_POSITION_H__
#define __SHANNON_BINLOG_POSITION_H__
#include <iosfwd>
#include "storage/rapid_engine/populate/log_change_record.h"

namespace ShannonBase {
namespace Utils {
// Certifies an immutable local-binlog prefix; never applies row changes.
class BinlogPositionReader {
 public:
  static Populate::BinlogPosition current_position();
  static bool certify(Populate::BinlogPosition &position);
  static bool certify_file(const char *path, Populate::BinlogPosition &position);
  static bool certify_stream(std::istream &stream, Populate::BinlogPosition &position);
};
}  // namespace Utils
}  // namespace ShannonBase
#endif
