# Copyright (c) 2010, 2026, Oracle and/or its affiliates.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License, version 2.0,
# as published by the Free Software Foundation.
#
# This program is designed to work with certain software (including
# but not limited to OpenSSL) that is licensed under separate terms,
# as designated in a particular file or component or in included license
# documentation.  The authors of MySQL hereby grant you an additional
# permission to link the program and your derivative works with the
# separately licensed software that they have either included with
# the program or referenced in the documentation.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License, version 2.0, for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

IF(NOT WITH_UNIT_TESTS)
  RETURN()
ENDIF()

MSVC_CPPCHECK_DISABLE()

IF(NOT WITH_DEBUG)
  # the innodb parts are documented assuming WITH_DEBUG (UNIV_DEBUG)
  DISABLE_DOCUMENTATION_WARNINGS()
ENDIF()

INCLUDE_DIRECTORIES(SYSTEM ${GMOCK_INCLUDE_DIRS})

# TODO(sgunders): Remove when all GMock tests use MOCK_METHOD().
STRING(REPLACE "-Wsuggest-override" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")

MY_CHECK_CXX_COMPILER_FLAG("-fno-builtin-memcmp" HAVE_NO_BUILTIN_MEMCMP)

SET(DISABLE_PSI_DEFINITIONS
  "DISABLE_PSI_COND"
  "DISABLE_PSI_FILE"
  "DISABLE_PSI_MEMORY"
  "DISABLE_PSI_METADATA"
  "DISABLE_PSI_MUTEX"
  "DISABLE_PSI_RWLOCK"
  "DISABLE_PSI_STAGE"
  )

# Set these in the cache to make them available globally
SET(DISABLE_PSI_DEFINITIONS ${DISABLE_PSI_DEFINITIONS} CACHE INTERNAL "")

# Set up valgrind options to use with ctest.
# Use `ctest (...) -D ExperimentalMemCheck` to run.
IF(LINUX OR FREEBSD)
  FIND_PROGRAM(MEMORYCHECK_COMMAND valgrind)
  SET(MEMORYCHECK_COMMAND_OPTIONS
    "--leak-check=full --errors-for-leak-kinds=definite,indirect --error-exitcode=42"
    CACHE INTERNAL "")
  SET(MEMORYCHECK_SUPPRESSIONS_FILE "${PROJECT_SOURCE_DIR}/mysql-test/valgrind.supp"
    CACHE INTERNAL "")
ENDIF()

# main-wrapper libraries (with tap-compatible option).
ADD_LIBRARY(gunit_small STATIC
  benchmark.cc
  fake_costmodel.cc
  gunit_test_main.cc
  skip_trailing.cc
  strnxfrm.cc
  thread_utils.cc
  fake_table.cc
)
SET_TARGET_PROPERTIES(gunit_small
  PROPERTIES COMPILE_DEFINITIONS "${DISABLE_PSI_DEFINITIONS}"
)

ADD_STATIC_LIBRARY(gunit_large
  benchmark.cc
  gunit_test_main_server.cc
  test_utils.cc
  thread_utils.cc
  LINK_LIBRARIES ext::icu ext::zlib extra::unordered_dense
)

# Add a library for enable_win_jemalloc.cc
# and link it with both gunit_small and gunit_large below.
UNSET(UNITTEST_JEMALLOC_LIB)
IF(WIN32)
  ADD_LIBRARY(unittest_jemalloc STATIC ../../sql/enable_win_jemalloc.cc)
  SET(UNITTEST_JEMALLOC_LIB unittest_jemalloc)
ENDIF()

ADD_DEPENDENCIES(gunit_small GenError)
ADD_DEPENDENCIES(gunit_large GenError)
TARGET_LINK_LIBRARIES(gunit_small
  mysys strings ${GTEST_LIBRARIES} ${UNITTEST_JEMALLOC_LIB} extra::rapidjson)
TARGET_LINK_LIBRARIES(gunit_large
  ${GTEST_LIBRARIES} ${UNITTEST_JEMALLOC_LIB} extra::rapidjson)

# Add some defines.
ADD_DEFINITIONS(-DMYSQL_SERVER -DEXTRA_CODE_FOR_UNIT_TESTING)
ADD_DEFINITIONS(-DERRMSG_DIR="${PROJECT_BINARY_DIR}/share")
ADD_DEFINITIONS(-DDATA_DIR="${CMAKE_CURRENT_BINARY_DIR}")

# Add tests (link them with gunit/gmock libraries)
SET(TESTS
  alignment
  bitmap
  bounds_checked_array
  byteorder
  calloc
  charset_bug28956360
  charset_bug32788301
  collation_loader
  cost_estimate
  dbug
  decimal
  dns_srv_data
  dphyp
  dynarray
  filesort_buffer
  filesort_compare
  filesort_mergechunk
  inplace_vector
  integer_digits
  intrusive_list_iterator
  key
  like_range
  m_string
  mdl
  mem_root_deque
  mutex_lock
  my_alloc
  my_bitmap
  my_error
  my_fileutils
  my_gcvt
  my_murmur3
  my_rcu_lock
  my_thread
  my_timer
  mysys_base64
  mysys_lf
  mysys_my_b_vprintf
  mysys_my_checksum
  mysys_my_getopt
  mysys_my_getpw
  mysys_my_loadpath
  mysys_my_malloc
  mysys_my_pwrite
  mysys_my_rdtsc
  mysys_my_read
  mysys_my_symlink
  mysys_my_time
  mysys_my_write
  mysys_pathfuncs
  opt_recperkey
  overflow_bitset
  partitioned_rwlock
  pattern_matcher
  prealloced_array
  priority_queue
  record_buffer
  sql_class_header
  sql_list
  sql_plist
  sql_string
  stl_alloc
  stream_cipher
  strings_misc
  strings_skip_trailing
  strings_strnxfrm
  strings_utf8
  strings_valid_check
  strtod
  strtoll
  template_utils
  thread_utils
  timespec
  unhex
  val_int_compare
  )

LIST(TRANSFORM TESTS APPEND "-t.cc" OUTPUT_VARIABLE ALL_SMALL_TESTS)

# Add tests (link them with gunit/gmock libraries and the server libraries)
SET(SERVER_TESTS
  authentication_policy
  bgc_ticket_manager
  character_set_deprecation
  compare_access_paths
  connect_joins
  copy_info
  create_field
  dd_cache
  dd_column_statistics
  imcs_column_statistics
  imcs_cu
  imcs_imcu
  imcs_table
  dd_info_schema_native_func
  dd_pfs
  dd_properties
  dd_schema
  dd_sdi
  dd_string_type
  dd_table
  debug_sync
  decoy_user
  explain_filename
  field
  get_diagnostics
  gis_algos
  gis_area
  gis_buffer
  gis_difference
  gis_distance
  gis_frechet_distance
  gis_geometries
  gis_hausdorff_distance
  gis_intersection
  gis_is_simple
  gis_isvalid
  gis_line_interpolate_point
  gis_relops
  gis_rtree_support
  gis_setops
  gis_srs
  gis_symdifference
  gis_transform
  gis_union
  gis_wkb_parser
  gis_wkb_writer
  graph_simplification
  gtid_specification_parsing
  handler
  hash_join
  histograms
  histogram_selectivity
  hypergraph_optimizer
  initialize_password
  insert_delayed
  interesting_orders
  into_syntax
  item
  item_filter
  item_func_case
  item_func_now_local
  item_func_regexp
  item_json_func
  item_like
  item_timefunc
  join_syntax
  join_tab_sort
  json_binary
  json_dom
  json_path
  locking_clause_syntax
  locking_service
  log_throttle
  log_timestamp
  make_sortkey
  mdl_sync
  my_decimal
  mysqld_funcs
  opt_costconstants
  opt_costmodel
  opt_guessrecperkey
  opt_range
  opt_ref
  opt_trace
  persisted_variables
  protocol_classic
  publish_frontier
  rapid_recovery_protocol
  rapid_art
  rapid_ringbuffer
  rapid_resources
  rapid_columnar_join_work
  rapid_nested_loop
  rapid_predicate_pushdown
  rapid_aggregate_order
  rapid_bloom_filter
  rapid_ml
  rapid_storage_index
  rapid_fixed_key_sort
  autopilot_helpers
  bitpack
  regexp_engine
  regexp_facade
  security_context
  segfault
  select_lex_visitor
  sha2_password
  simd_kernels
  sql_table
  subquery_syntax
  table_cache
  table_factor_syntax
  table_histograms
  table_list
  tc_log_mmap
  temptable_allocator
  temptable_storage
  thd_manager
  transaction_journal_purge
  union_syntax
  unique
  value_map
  walk_access_paths
  wild_case_compare
  ha_info_iterator
  xid_extract
  log_event_status_size
)
# Hangs forever.
IF(LINUX_ARM AND CMAKE_BUILD_TYPE_UPPER STREQUAL "RELWITHDEBINFO")
  LIST(REMOVE_ITEM SERVER_TESTS bgc_ticket_manager)
ENDIF()
# Endless loop in FatalSignalDeathTest
IF(LINUX_ALPINE)
  LIST(REMOVE_ITEM SERVER_TESTS segfault)
ENDIF()

IF(MY_COMPILER_IS_GNU AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 12)
  ADD_COMPILE_FLAGS(regexp_engine-t.cc COMPILE_FLAGS "-Wno-restrict")
ENDIF()

# GCC's optimized speculative devirtualization can take the address of DD
# thunks supplied by server_unittest_library. On Linux, -fPIE emits direct
# relocations that cannot bind to those shared-library symbols. Compile this
# source with -fPIC in both the merged and standalone tests; keep PIE linking.
IF(LINUX AND MY_COMPILER_IS_GNU)
  ADD_COMPILE_FLAGS(dd_sdi-t.cc COMPILE_FLAGS "-fPIC")
ENDIF()

IF(WIN32)
  LIST(APPEND SERVER_TESTS win_tests)
ENDIF()

# Suppress -Wformat-overflow= for my_safe_snprintf(" %s ", nullptr)
MY_CHECK_CXX_COMPILER_WARNING("format-overflow" HAS_WARN_FLAG)
IF(HAS_WARN_FLAG)
  ADD_COMPILE_FLAGS(segfault-t.cc COMPILE_FLAGS ${HAS_WARN_FLAG})
ENDIF()

# Warnings about missing PGO profile data are not useful for unit tests.
DISABLE_MISSING_PROFILE_WARNING()

# Rapid Engine gunit tests live under secondary_engine/ (mirrors
# mysql-test/suite/secondary_engine). They are still SERVER_TESTS, but their
# sources are in a subdirectory, so every place that turns a test name into a
# source path has to honour it: ALL_LARGE_TESTS just below, which merges every
# server test into merge_large_tests-t, and the per-test loop further down.
SET(RAPID_TESTS
  autopilot_helpers
  bitpack
  imcs_column_statistics
  imcs_cu
  imcs_imcu
  imcs_table
  hash_join
  publish_frontier
  rapid_recovery_protocol
  rapid_art
  rapid_ringbuffer
  rapid_resources
  rapid_columnar_join_work
  rapid_nested_loop
  rapid_predicate_pushdown
  rapid_aggregate_order
  rapid_bloom_filter
  rapid_ml
  rapid_storage_index
  rapid_fixed_key_sort
  simd_kernels
  transaction_journal_purge
)

# Those sources reach InnoDB's ut0mutex.h (imcu.h -> cu.h -> rapid_context.h ->
# trx0types.h), which types ib_mutex_t from a MUTEX_* define. innodb.cmake makes
# that choice with ADD_DEFINITIONS, so it only lands in the directories that
# include it -- storage/innobase and storage/rapid_engine, not here. Mirror the
# same selection for the Rapid sources alone: it has to agree with innodb.cmake,
# or ib_mutex_t would differ between these objects and the server library they
# link against. CONFIGURE_PLUGINS() runs before unittest/, so both variables
# read below already hold the values InnoDB itself used.
IF(MUTEXTYPE MATCHES "event")
  SET(RAPID_MUTEX_DEFINITION MUTEX_EVENT)
ELSEIF(MUTEXTYPE MATCHES "futex" AND DEFINED HAVE_IB_LINUX_FUTEX)
  SET(RAPID_MUTEX_DEFINITION MUTEX_FUTEX)
ELSE()
  SET(RAPID_MUTEX_DEFINITION MUTEX_SYS)
ENDIF()

# The same headers also trip -Wcast-qual, which maintainer.cmake turns on and
# innodb.cmake switches back off (together with -Wunused-parameter) wherever
# InnoDB is compiled. Mirror that pair here for the same reason.
IF(MY_COMPILER_IS_GNU_OR_CLANG)
  SET(RAPID_INNODB_HEADER_WARNING_FLAGS -Wno-unused-parameter -Wno-cast-qual)
ENDIF()

FOREACH(test ${RAPID_TESTS})
  SET_SOURCE_FILES_PROPERTIES(secondary_engine/${test}-t.cc PROPERTIES
    COMPILE_DEFINITIONS ${RAPID_MUTEX_DEFINITION}
    COMPILE_OPTIONS "${RAPID_INNODB_HEADER_WARNING_FLAGS}")
ENDFOREACH()

SET(ALL_LARGE_TESTS)
FOREACH(test ${SERVER_TESTS})
  IF(test IN_LIST RAPID_TESTS)
    LIST(APPEND ALL_LARGE_TESTS secondary_engine/${test}-t.cc)
  ELSE()
    LIST(APPEND ALL_LARGE_TESTS ${test}-t.cc)
  ENDIF()
ENDFOREACH()

SET(SQL_GUNIT_LIB_SOURCE
  ${CMAKE_SOURCE_DIR}/sql/filesort_utils.cc
  ${CMAKE_SOURCE_DIR}/sql/mdl.cc
  ${CMAKE_SOURCE_DIR}/sql/stream_cipher.cc
  ${CMAKE_SOURCE_DIR}/sql/sql_list.cc
  ${CMAKE_SOURCE_DIR}/sql/stateless_allocator.cc
  ${CMAKE_SOURCE_DIR}/sql-common/sql_string.cc
  ${CMAKE_SOURCE_DIR}/sql/thr_malloc.cc
  ${CMAKE_SOURCE_DIR}/sql/join_optimizer/hypergraph.cc
  ${CMAKE_SOURCE_DIR}/sql/join_optimizer/online_cycle_finder.cc
  ${CMAKE_SOURCE_DIR}/sql/join_optimizer/overflow_bitset.cc
  ${CMAKE_SOURCE_DIR}/sql/locks/shared_spin_lock.cc
  )

ADD_LIBRARY(sqlgunitlib STATIC ${SQL_GUNIT_LIB_SOURCE})
ADD_DEPENDENCIES(sqlgunitlib GenError)
SET_TARGET_PROPERTIES(sqlgunitlib
  PROPERTIES COMPILE_DEFINITIONS "${DISABLE_PSI_DEFINITIONS}"
)

MYSQL_ADD_EXECUTABLE(merge_small_tests-t ${ALL_SMALL_TESTS}
  ADD_TEST merge_small_tests
  COMPILE_DEFINITIONS ${DISABLE_PSI_DEFINITIONS}
  ENABLE_EXPORTS
  EXCLUDE_FROM_GCOV
  LINK_LIBRARIES sqlgunitlib gunit_small extra::rapidjson extra::boost
  )
IF(TARGET merge_small_tests-t)
  DOWNGRADE_STRINGOP_WARNINGS(merge_small_tests-t)
ENDIF()

LIST(APPEND ALL_LARGE_TESTS ../../storage/example/ha_example.cc)

MYSQL_ADD_EXECUTABLE(merge_large_tests-t ${ALL_LARGE_TESTS}
  ADD_TEST merge_large_tests
  ENABLE_EXPORTS
  EXCLUDE_FROM_GCOV
  LINK_LIBRARIES gunit_large server_unittest_library
)
IF(TARGET merge_large_tests-t)
  IF(MY_COMPILER_IS_GNU)
    TARGET_LINK_OPTIONS(merge_large_tests-t PRIVATE -Wno-alloc-size-larger-than)
  ENDIF()
  DOWNGRADE_STRINGOP_WARNINGS(merge_large_tests-t)
ENDIF()

FOREACH(test ${TESTS})
  MYSQL_ADD_EXECUTABLE(${test}-t ${test}-t.cc
    COMPILE_DEFINITIONS ${DISABLE_PSI_DEFINITIONS}
    ENABLE_EXPORTS
    EXCLUDE_FROM_ALL
    LINK_LIBRARIES sqlgunitlib gunit_small extra::boost
    SKIP_INSTALL
    ADD_GCOV_TEST ${test}
  )
ENDFOREACH()

# Disable by default, since it dumps a stack trace.
# We don't want ppl to think there was a segfault or something.
# See also the mtr test main.print_stacktrace
MYSQL_ADD_EXECUTABLE(mysys_stacktrace-t mysys_stacktrace-t.cc
  COMPILE_DEFINITIONS ${DISABLE_PSI_DEFINITIONS}
  ENABLE_EXPORTS
  EXCLUDE_FROM_ALL
  LINK_LIBRARIES sqlgunitlib gunit_small extra::boost
  SKIP_INSTALL
)

# See comments about __builtin_memcmp in the source file.
IF(HAVE_NO_BUILTIN_MEMCMP)
  ADD_COMPILE_FLAGS(
    filesort_compare-t.cc
    COMPILE_FLAGS "-fno-builtin-memcmp"
    )
ENDIF()

FOREACH(test ${SERVER_TESTS})
  SET(SRC_FILES ${test}-t.cc)
  IF(test IN_LIST RAPID_TESTS)
    SET(SRC_FILES secondary_engine/${test}-t.cc)
  ENDIF()
  IF(test MATCHES "table_cache")
    LIST(APPEND SRC_FILES ../../storage/example/ha_example.cc)
  ENDIF()
  MYSQL_ADD_EXECUTABLE(${test}-t ${SRC_FILES}
    ENABLE_EXPORTS
    EXCLUDE_FROM_ALL
    LINK_LIBRARIES gunit_large server_unittest_library
    SKIP_INSTALL
    ADD_GCOV_TEST ${test}
  )
ENDFOREACH()

# Device discovery and CPU fallback run without CUDA or the server library.
MYSQL_ADD_EXECUTABLE(rapid_dpu-t
  secondary_engine/rapid_dpu-t.cc
  ../../storage/rapid_engine/dpu/dispatch.cpp
  ../../storage/rapid_engine/dpu/host/host_backend.cpp
  ../../storage/rapid_engine/dpu/host/cost_calibration.cpp
  ENABLE_EXPORTS
  EXCLUDE_FROM_ALL
  LINK_LIBRARIES gunit_small
  SKIP_INSTALL
  ADD_TEST rapid_dpu
)

IF(TARGET rapid_dpu_cuda)
  TARGET_LINK_LIBRARIES(rapid_dpu-t rapid_dpu_cuda)
  TARGET_COMPILE_DEFINITIONS(rapid_dpu-t PRIVATE SHANNONBASE_RAPID_DPU_CUDA)
ENDIF()

# Classifier regression uses real, small ONNX models through the public API.
FIND_PACKAGE(ONNXRuntime REQUIRED)
SET_PROPERTY(SOURCE secondary_engine/rapid_ml-t.cc APPEND PROPERTY
  COMPILE_DEFINITIONS RAPID_ML_TEST_MODEL_DIR="${CMAKE_CURRENT_SOURCE_DIR}/secondary_engine/fixtures/ml")
FOREACH(test_target rapid_ml-t merge_large_tests-t)
  TARGET_INCLUDE_DIRECTORIES(${test_target} SYSTEM PRIVATE ${ONNXRUNTIME_INCLUDE_DIRS})
  TARGET_LINK_LIBRARIES(${test_target} ${ONNXRUNTIME_LIBRARIES})
ENDFOREACH()

# Dynamic KV Concat graphs exercise the same ping-pong storage used by the
# local ONNX generator, without requiring a downloaded model or tokenizer.
MYSQL_ADD_EXECUTABLE(llm_kv_cache-t secondary_engine/llm_kv_cache-t.cc
  ENABLE_EXPORTS
  EXCLUDE_FROM_ALL
  LINK_LIBRARIES gunit_small ${ONNXRUNTIME_LIBRARIES}
  SKIP_INSTALL
  ADD_TEST llm_kv_cache
)
TARGET_INCLUDE_DIRECTORIES(llm_kv_cache-t SYSTEM PRIVATE ${ONNXRUNTIME_INCLUDE_DIRS})
TARGET_COMPILE_DEFINITIONS(llm_kv_cache-t PRIVATE
  LLM_KV_TEST_MODEL_DIR="${CMAKE_CURRENT_SOURCE_DIR}/secondary_engine/fixtures/llm_kv")

# Header-only streaming text helpers; no model, tokenizer or server library.
MYSQL_ADD_EXECUTABLE(ml_stream_text-t ml_stream_text-t.cc
  ENABLE_EXPORTS
  EXCLUDE_FROM_ALL
  LINK_LIBRARIES gunit_small
  SKIP_INSTALL
  ADD_TEST ml_stream_text
)

ADD_LIBRARY(rpl_channel_credentials_lib STATIC
  ${CMAKE_SOURCE_DIR}/sql/rpl_channel_credentials.cc
)

MYSQL_ADD_EXECUTABLE(rpl_channel_credentials-t rpl_channel_credentials-t.cc
  ENABLE_EXPORTS
  ADD_TEST rpl_channel_credentials
  LINK_LIBRARIES rpl_channel_credentials_lib gunit_small
)

ADD_LIBRARY(rpl_commit_order_queue_lib STATIC
  ${CMAKE_SOURCE_DIR}/sql/changestreams/apply/commit_order_queue.cc
)

MYSQL_ADD_EXECUTABLE(rpl_commit_order_queue-t rpl_commit_order_queue-t.cc
  ENABLE_EXPORTS
  ADD_TEST rpl_commit_order_queue
  LINK_LIBRARIES rpl_commit_order_queue_lib gunit_small sqlgunitlib
)

IF(MY_COMPILER_IS_GNU AND FPROFILE_USE)
  ADD_COMPILE_FLAGS(dd_string_type-t.cc COMPILE_FLAGS
    "-Wno-alloc-size-larger-than"
    )
ENDIF()

ADD_SUBDIRECTORY(ddl_rewriter)
ADD_SUBDIRECTORY(innodb)
ADD_SUBDIRECTORY(components/mysql_server)
ADD_SUBDIRECTORY(components/keyring_common)
ADD_SUBDIRECTORY(xplugin)
ADD_SUBDIRECTORY(group_replication)
ADD_SUBDIRECTORY(libmysqlgcs)
ADD_SUBDIRECTORY(temptable)
ADD_SUBDIRECTORY(binlogevents)
ADD_SUBDIRECTORY(memory)
ADD_SUBDIRECTORY(containers)
ADD_SUBDIRECTORY(locks)
ADD_SUBDIRECTORY(changestreams)
ADD_SUBDIRECTORY(libs/utils)
ADD_SUBDIRECTORY(libs/serialization)
