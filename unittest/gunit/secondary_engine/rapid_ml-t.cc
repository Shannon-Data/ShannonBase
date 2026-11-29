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

#include <gtest/gtest.h>
#include <string>

#include "sql/sql_lex.h"
#include "storage/rapid_engine/ml/query_arbitrator.h"
#include "unittest/gunit/test_utils.h"

namespace ShannonBase::ML {
class RapidMlTest : public ::testing::Test {
 protected:
  void SetUp() override { m_server.SetUp(); }
  void TearDown() override { m_server.TearDown(); }

  void ExpectPrediction(const char *model, Query_arbitrator::WHERE2GO expected) {
    Query_arbitrator classifier;
    ASSERT_TRUE(classifier.load_model(std::string(RAPID_ML_TEST_MODEL_DIR) + "/" + model + ".onnx"));
    EXPECT_EQ(expected, classifier.predict(m_server.thd(), m_server.thd()->lex->query_block));
    EXPECT_FALSE(m_server.thd()->is_error());
  }

  my_testing::Server_initializer m_server;
};

TEST_F(RapidMlTest, ScalarScoreCanChooseSecondary) {
  ExpectPrediction("scalar", Query_arbitrator::WHERE2GO::TO_SECONDARY);
}

TEST_F(RapidMlTest, ClassScoresCanChooseSecondary) {
  ExpectPrediction("classes", Query_arbitrator::WHERE2GO::TO_SECONDARY);
}

TEST_F(RapidMlTest, WrongOutputTypeFallsBack) {
  ExpectPrediction("wrong_type", Query_arbitrator::WHERE2GO::TO_PRIMARY);
}

TEST_F(RapidMlTest, WrongOutputShapeFallsBack) {
  ExpectPrediction("wrong_shape", Query_arbitrator::WHERE2GO::TO_PRIMARY);
}

TEST_F(RapidMlTest, NaNScoreFallsBack) { ExpectPrediction("nan_score", Query_arbitrator::WHERE2GO::TO_PRIMARY); }

TEST_F(RapidMlTest, InfiniteScoreFallsBack) { ExpectPrediction("inf_score", Query_arbitrator::WHERE2GO::TO_PRIMARY); }

TEST_F(RapidMlTest, RuntimeExceptionFallsBackAndNextPredictionWorks) {
  ExpectPrediction("wrong_input_type", Query_arbitrator::WHERE2GO::TO_PRIMARY);
  ExpectPrediction("scalar", Query_arbitrator::WHERE2GO::TO_SECONDARY);
}

TEST_F(RapidMlTest, UnloadedModelFallsBack) {
  Query_arbitrator classifier;
  EXPECT_EQ(Query_arbitrator::WHERE2GO::TO_PRIMARY,
            classifier.predict(m_server.thd(), m_server.thd()->lex->query_block));
  EXPECT_FALSE(m_server.thd()->is_error());
}
}  // namespace ShannonBase::ML
