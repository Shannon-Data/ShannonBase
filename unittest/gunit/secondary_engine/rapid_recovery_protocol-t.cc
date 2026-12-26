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
#include <chrono>
#include <fstream>
#include <sstream>
#include <thread>
#include "sql/mysqld.h"
#include "storage/rapid_engine/cost/cost.h"
#include "storage/rapid_engine/imcs/table0persistence.h"
#include "storage/rapid_engine/include/rapid_column_info.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/populate/log_change_notification.h"
#include "storage/rapid_engine/include/rapid_types.h"
#include "storage/rapid_engine/populate/log_change_notification.h"
#include "storage/rapid_engine/populate/log_commons.h"
#include "storage/rapid_engine/populate/log_propagation.h"
#include "storage/rapid_engine/recovery/checkpoint_store.h"
#include "storage/rapid_engine/recovery/recovery.h"
#include "storage/rapid_engine/recovery/recovery_load.h"
#include "storage/rapid_engine/recovery/source_validation.h"
#include "storage/rapid_engine/resource_management/io_scheduler.h"
#include "storage/rapid_engine/resource_management/res_mgmt.h"
#include "storage/rapid_engine/trx/transaction.h"
#include "storage/rapid_engine/utils/binlog_position.h"
#include "storage/rapid_engine/utils/crc.h"
using namespace ShannonBase::Recovery;
using ShannonBase::Populate::NotificationTracker;
TEST(NativeColumnStream, CannotReadTheFollowingColumn) {
  std::istringstream source("dataNEXT");
  NativeColumnStream slice(source.rdbuf(), 4);
  std::istream column(&slice);
  char bytes[8]{};
  column.read(bytes, sizeof(bytes));
  EXPECT_TRUE(column.fail());
  EXPECT_EQ(column.gcount(), 4);
  EXPECT_EQ(std::string(bytes, 4), "data");
  EXPECT_EQ(slice.remaining(), 0u);
  EXPECT_EQ(source.peek(), 'N');
}
TEST(NativeColumnStream, PeekAndGetPreserveTheBoundary) {
  std::istringstream source("abNEXT");
  NativeColumnStream slice(source.rdbuf(), 2);
  std::istream column(&slice);
  EXPECT_EQ(column.peek(), 'a');
  EXPECT_EQ(slice.remaining(), 2u);
  EXPECT_EQ(column.get(), 'a');
  EXPECT_EQ(column.get(), 'b');
  EXPECT_EQ(column.peek(), std::char_traits<char>::eof());
  EXPECT_EQ(source.peek(), 'N');
}
TEST(NativeColumnStream, TruncatedInputRetainsUnconsumedLength) {
  std::istringstream source("ab");
  NativeColumnStream slice(source.rdbuf(), 4);
  std::istream column(&slice);
  char bytes[4]{};
  column.read(bytes, sizeof(bytes));
  EXPECT_TRUE(column.fail());
  EXPECT_EQ(column.gcount(), 2);
  EXPECT_EQ(slice.remaining(), 2u);
}
namespace {
class StubSourceValidator : public SourceRecoveryValidator {
 public:
  SourceValidationResult result{SourceValidationResult::VERIFIED};
  unsigned calls{0};
  bool expires{false};
  const SourceValidationContext *seen{nullptr};
  SourceValidationResult validate(const SourceValidationContext &context) override {
    ++calls;
    seen = &context;
    if (expires) std::this_thread::sleep_until(context.deadline);
    return result;
  }
};
SourceValidationContext validation_context() {
  return {nullptr, nullptr, nullptr, nullptr, std::chrono::steady_clock::now() + std::chrono::minutes(1)};
}
}  // namespace
TEST(RapidSourceValidation, FastNeverCallsRegisteredValidator) {
  auto validator = std::make_shared<StubSourceValidator>();
  validator->result = SourceValidationResult::UNAVAILABLE;
  SourceValidationPolicy policy{SourceValidationMode::FAST, validator};
  EXPECT_EQ(policy.validate(validation_context()), SourceValidationResult::SKIPPED);
  EXPECT_EQ(validator->calls, 0u);
}
TEST(RapidSourceValidation, FullWithoutValidatorIsUnavailable) {
  SourceValidationPolicy policy{SourceValidationMode::FULL, nullptr};
  EXPECT_EQ(policy.validate(validation_context()), SourceValidationResult::UNAVAILABLE);
}
TEST(RapidSourceValidation, FullVerifiedPassesCompleteContext) {
  auto validator = std::make_shared<StubSourceValidator>();
  SourceValidationPolicy policy{SourceValidationMode::FULL, validator};
  auto context = validation_context();
  EXPECT_EQ(policy.validate(context), SourceValidationResult::VERIFIED);
  EXPECT_EQ(validator->seen, &context);
  EXPECT_EQ(validator->calls, 1u);
}
TEST(RapidSourceValidation, FullMismatchRemainsFailure) {
  auto validator = std::make_shared<StubSourceValidator>();
  validator->result = SourceValidationResult::MISMATCH;
  SourceValidationPolicy policy{SourceValidationMode::FULL, validator};
  EXPECT_EQ(policy.validate(validation_context()), SourceValidationResult::MISMATCH);
}
TEST(RapidSourceValidation, FullCannotSkipVerification) {
  auto validator = std::make_shared<StubSourceValidator>();
  validator->result = SourceValidationResult::SKIPPED;
  SourceValidationPolicy policy{SourceValidationMode::FULL, validator};
  EXPECT_EQ(policy.validate(validation_context()), SourceValidationResult::UNAVAILABLE);
}
TEST(RapidSourceValidation, FullProviderFailureIsUnavailable) {
  auto validator = std::make_shared<StubSourceValidator>();
  validator->result = SourceValidationResult::UNAVAILABLE;
  SourceValidationPolicy policy{SourceValidationMode::FULL, validator};
  EXPECT_EQ(policy.validate(validation_context()), SourceValidationResult::UNAVAILABLE);
}
TEST(RapidSourceValidation, FullExpiredDeadlineDoesNotCallValidator) {
  auto validator = std::make_shared<StubSourceValidator>();
  SourceValidationPolicy policy{SourceValidationMode::FULL, validator};
  auto context = validation_context();
  context.deadline = std::chrono::steady_clock::now();
  EXPECT_EQ(policy.validate(context), SourceValidationResult::UNAVAILABLE);
  EXPECT_EQ(validator->calls, 0u);
}
TEST(RapidSourceValidation, FullOverrunCannotReportVerified) {
  auto validator = std::make_shared<StubSourceValidator>();
  validator->expires = true;
  SourceValidationPolicy policy{SourceValidationMode::FULL, validator};
  auto context = validation_context();
  context.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
  EXPECT_EQ(policy.validate(context), SourceValidationResult::UNAVAILABLE);
}
TEST(RapidSourceValidation, PolicySnapshotRetainsModeAndValidator) {
  auto saved = SourceRecoveryValidation::current();
  auto validator = std::make_shared<StubSourceValidator>();
  SourceRecoveryValidation::install({SourceValidationMode::FULL, validator});
  auto snapshot = SourceRecoveryValidation::current();
  SourceRecoveryValidation::install(saved);
  EXPECT_EQ(snapshot.validate(validation_context()), SourceValidationResult::VERIFIED);
  EXPECT_EQ(validator->calls, 1u);
}
TEST(RapidRecoveryProtocol, CommitBeforeApplyCannotCheckpoint) {
  NotificationTracker tracker;
  const auto seq = tracker.notify(42);
  tracker.committed(42, {"binlog.000001", 100, ""});
  std::lock_guard guard(tracker.mutex());
  EXPECT_FALSE(tracker.quiescent());
  tracker.applied(seq);
  EXPECT_TRUE(tracker.quiescent());
  EXPECT_TRUE(tracker.needs_checkpoint());
}
TEST(RapidRecoveryProtocol, ApplyBeforeCommitCannotCheckpoint) {
  NotificationTracker tracker;
  const auto seq = tracker.notify(42);
  tracker.applied(seq);
  std::lock_guard guard(tracker.mutex());
  EXPECT_FALSE(tracker.quiescent());
  tracker.committed(42, {"binlog.000001", 100, ""});
  EXPECT_TRUE(tracker.quiescent());
}
TEST(RapidRecoveryProtocol, AbortedQueuedRowsMustDrain) {
  NotificationTracker tracker;
  const auto seq = tracker.notify(42);
  tracker.aborted(42);
  std::lock_guard guard(tracker.mutex());
  EXPECT_FALSE(tracker.quiescent());
  tracker.applied(seq);
  EXPECT_TRUE(tracker.quiescent());
  EXPECT_FALSE(tracker.position().valid());
}
TEST(RapidRecoveryProtocol, MissingBinlogCommitDisablesCheckpoint) {
  NotificationTracker tracker;
  auto seq = tracker.notify(42);
  tracker.committed(42, {});
  tracker.applied(seq);
  std::lock_guard guard(tracker.mutex());
  EXPECT_FALSE(tracker.quiescent());
  EXPECT_FALSE(tracker.needs_checkpoint());
}
namespace {
struct RevocationDirectory {
  std::filesystem::path root =
      std::filesystem::temp_directory_path() /
      ("rapid-revoke-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  ~RevocationDirectory() {
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
  }
  std::string snapshots() const { return (root / "rapid_snapshots").string(); }
};
class FailingStore : public CheckpointStore {
 public:
  bool publish(const std::string &, const std::string &, uint64_t, const std::filesystem::path &) override {
    return false;
  }
  bool restore(const std::string &, const std::string &, const std::filesystem::path &) override { return false; }
  bool invalidate(const std::string &, const std::string &) override { return false; }
  bool erase(const std::string &, const std::string &) override { return false; }
};
}  // namespace
TEST(RapidRecoveryProtocol, IncompleteDiscoveryFencesMissedImagesAcrossRestart) {
  RevocationDirectory directory;
  const auto root = std::filesystem::path(directory.snapshots());
  std::filesystem::create_directories(root.parent_path());
  std::ofstream(root) << "blocked";
  {
    RecoveryManager manager(directory.snapshots());
    EXPECT_EQ(0u, manager.scan_pending_recovery());
    std::filesystem::remove(root);
    const auto checkpoints = root / "db" / "orders" / "checkpoints";
    std::filesystem::create_directories(checkpoints);
    std::ofstream(checkpoints / "checkpoint-1.manifest") << "old";
    EXPECT_FALSE(manager.has_durable_checkpoint("db", "orders"));
  }
  RecoveryManager next(directory.snapshots());
  EXPECT_EQ(1u, next.scan_pending_recovery());
  EXPECT_TRUE(next.table_manager("db", "orders")->recovery_tainted());
}

TEST(RapidRecoveryProtocol, PendingScanKeepsCaseDistinctTables) {
  RevocationDirectory directory;
  const auto schema = std::filesystem::path(directory.snapshots()) / "db";
  std::filesystem::create_directories(schema / "orders" / "checkpoints");
  if (lower_case_table_names != 0 || std::filesystem::exists(schema / "Orders")) GTEST_SKIP();
  std::filesystem::create_directories(schema / "Orders" / "checkpoints");

  RecoveryManager manager(directory.snapshots());
  EXPECT_EQ(2u, manager.scan_pending_recovery());
  manager.clear_recovery_pending("db", "orders");
  manager.note_unregistered_change("db", "Orders");
  EXPECT_TRUE(manager.table_manager("db", "Orders")->recovery_tainted());
  EXPECT_FALSE(manager.table_manager("db", "orders")->recovery_tainted());
}
TEST(RapidRecoveryProtocol, AlternateMarkerFencesWhenTableDirectoryIsBlocked) {
  RevocationDirectory directory;
  const auto table_path = std::filesystem::path(directory.snapshots()) / "db" / "table";
  std::filesystem::create_directories(table_path.parent_path());
  std::ofstream(table_path) << "not a directory";
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  EXPECT_TRUE(manager.revoke_fast_recovery());
  EXPECT_TRUE(manager.recovery_required());
  EXPECT_FALSE(std::filesystem::exists(manager.recovery_taint_path()));
  EXPECT_TRUE(std::filesystem::exists(manager.recovery_taint_alt_path()));
  EXPECT_TRUE(manager.recovery_tainted());
}
TEST(RapidRecoveryProtocol, InvalidGenerationNamesAreIgnored) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  const auto checkpoints = directory.root / "rapid_snapshots" / "db" / "table" / "checkpoints";
  std::filesystem::create_directories(checkpoints);
  for (const auto *name : {"checkpoint-7.manifest", "checkpoint-.manifest", "checkpoint-9junk.manifest",
                           "checkpoint--1.manifest", "checkpoint-18446744073709551616.manifest"}) {
    std::ofstream file(checkpoints / name);
    ASSERT_TRUE(file.good());
  }
  EXPECT_EQ(manager.latest_generation(), 7u);
}
TEST(RapidRecoveryProtocol, RevokeProviderFailureFencesRecovery) {
  RevocationDirectory directory;
  CheckpointStores::install(std::make_shared<FailingStore>());
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  CheckpointStores::install(nullptr);
  EXPECT_FALSE(manager.revoke_fast_recovery());
  EXPECT_TRUE(manager.recovery_required());
  EXPECT_TRUE(std::filesystem::exists(manager.recovery_taint_path()));
  ShannonBase::Imcs::TablePersistenceManager reopened(directory.snapshots(), "db", "table");
  EXPECT_TRUE(reopened.open());
  EXPECT_TRUE(reopened.recovery_required());
  std::lock_guard guard(manager.notifications()->mutex());
  EXPECT_TRUE(manager.notifications()->disabled());
}
TEST(RapidRecoveryProtocol, ProviderLifetimeSurvivesRegistryChange) {
  auto remote = std::make_shared<FailingStore>();
  CheckpointStores::install(remote);
  auto held = CheckpointStores::current();
  CheckpointStores::install(nullptr);
  EXPECT_EQ(remote, held);
  EXPECT_FALSE(held->restore("db", "table", "/tmp"));
  EXPECT_TRUE(CheckpointStores::current()->restore("db", "table", "/tmp"));
}

TEST(RapidRecoveryProtocol, NewCommitDuringUploadNeedsAnotherCheckpoint) {
  NotificationTracker tracker;
  auto first = tracker.notify(42);
  tracker.committed(42, {"binlog.000001", 100, ""});
  tracker.applied(first);
  auto second = tracker.notify(43);
  tracker.committed(43, {"binlog.000001", 200, ""});
  tracker.applied(second);
  tracker.checkpoint_published(first);
  EXPECT_TRUE(tracker.needs_checkpoint());
  tracker.checkpoint_published(second);
  EXPECT_FALSE(tracker.needs_checkpoint());
}
TEST(RapidRecoveryProtocol, FreshSourceLoadCanPublishInitialCheckpoint) {
  NotificationTracker tracker;
  tracker.initialize({"binlog.000001", 100, ""});
  EXPECT_TRUE(tracker.needs_checkpoint());
  tracker.checkpoint_published(0);
  EXPECT_FALSE(tracker.needs_checkpoint());
}
TEST(RapidRecoveryProtocol, AnotherLongWriterBlocksCheckpoint) {
  NotificationTracker tracker;
  auto first = tracker.notify(42);
  auto second = tracker.notify(43);
  tracker.applied(first);
  tracker.applied(second);
  tracker.committed(42, {"binlog.000001", 100, ""});
  std::lock_guard lock(tracker.mutex());
  EXPECT_FALSE(tracker.quiescent());
  tracker.aborted(43);
  EXPECT_TRUE(tracker.quiescent());
}

TEST(RapidRecoveryProtocol, MarkerInspectionErrorRejectsRecovery) {
  RevocationDirectory directory;
  auto table_path = std::filesystem::path(directory.snapshots()) / "db" / "table";
  std::filesystem::create_directories(table_path.parent_path());
  std::ofstream(table_path) << "not a directory";
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  EXPECT_TRUE(manager.recovery_tainted());
}

namespace {
void write_watermark_manifest(ShannonBase::Imcs::TablePersistenceManager &manager, uint16_t version, uint64_t snapshot,
                              uint64_t persisted,
                              const std::vector<ShannonBase::Imcs::ManifestImcuEntry> &entries = {}) {
  std::string bytes;
  auto pod = [&](auto value) { bytes.append(reinterpret_cast<const char *>(&value), sizeof(value)); };
  auto str = [&](const std::string &value) {
    pod(static_cast<uint32_t>(value.size()));
    bytes.append(value);
  };
  pod(ShannonBase::Imcs::MANIFEST_MAGIC);
  pod(version);
  pod(uint64_t{17});
  pod(uint64_t{1});
  pod(uint64_t{99});
  if (version >= 3) {
    pod(snapshot);
    pod(persisted);
  }
  str("binlog.000001");
  pod(uint64_t{100});
  str("digest");
  pod(static_cast<uint32_t>(entries.size()));
  for (const auto &entry : entries) {
    pod(entry.imcu_id);
    pod(static_cast<uint8_t>(entry.state));
    pod(entry.snapshot_sequence);
    pod(entry.snapshot_size);
    pod(entry.snapshot_crc);
    str(entry.snapshot_file);
  }
  pod(ShannonBase::Utils::crc32c_compute(bytes.data(), bytes.size(), 0));
  const auto path = manager.manifest_path(1);
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  out.write(bytes.data(), bytes.size());
}
}  // namespace
TEST(RapidRecoveryProtocol, ManifestPreservesDistinctSnapshotAndPersistedScn) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  write_watermark_manifest(manager, 3, 100, 150);
  ShannonBase::Imcs::RecoveryManifest manifest;
  ASSERT_EQ(0, manager.load_manifest(1, &manifest));
  EXPECT_EQ(100u, manifest.snapshot_scn);
  EXPECT_EQ(150u, manifest.persisted_scn);
  EXPECT_EQ(100u, manifest.binlog.offset);
}
TEST(RapidRecoveryProtocol, LegacyManifestDoesNotInventScnProgress) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  write_watermark_manifest(manager, 2, 100, 150);
  ShannonBase::Imcs::RecoveryManifest manifest;
  ASSERT_EQ(0, manager.load_manifest(1, &manifest));
  EXPECT_EQ(0u, manifest.snapshot_scn);
  EXPECT_EQ(0u, manifest.persisted_scn);
}
TEST(RapidRecoveryProtocol, TableMetadataPreservesIdentityAndWatermarks) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  ShannonBase::Imcs::RecoveryTableState state{17, 3, 100, 150};
  ASSERT_TRUE(manager.persist_table_state(state));
  ShannonBase::Imcs::RecoveryTableState loaded;
  ASSERT_EQ(0, manager.load_table_state(&loaded));
  EXPECT_EQ(17u, loaded.table_id);
  EXPECT_EQ(3u, loaded.generation);
  EXPECT_EQ(100u, loaded.snapshot_scn);
  EXPECT_EQ(150u, loaded.persisted_scn);
  EXPECT_FALSE(manager.recovery_tainted());
}
TEST(RapidRecoveryProtocol, StaleMetadataSurvivesWithoutRevocationMarkers) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  ShannonBase::Imcs::RecoveryTableState state{17, 3, 100, 150, ShannonBase::Imcs::PersistedLoadState::STALE, 15};
  ASSERT_TRUE(manager.persist_table_state(state));
  EXPECT_FALSE(std::filesystem::exists(manager.recovery_taint_path()));
  EXPECT_FALSE(std::filesystem::exists(manager.recovery_taint_alt_path()));
  ShannonBase::Imcs::TablePersistenceManager reopened(directory.snapshots(), "db", "table");
  ASSERT_TRUE(reopened.open());
  EXPECT_TRUE(reopened.recovery_required());
  ShannonBase::Imcs::RecoveryTableState reopened_state;
  EXPECT_EQ(0, reopened.load_table_state(&reopened_state));
  EXPECT_EQ(state.stale_reason, reopened_state.stale_reason);
}
TEST(RapidRecoveryProtocol, AvailableMetadataCannotClearLiveRevocation) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  manager.require_recovery();
  ASSERT_TRUE(manager.persist_table_state({17, 3, 100, 150}));
  ShannonBase::Imcs::RecoveryTableState state;
  ASSERT_EQ(0, manager.load_table_state(&state));
  EXPECT_EQ(ShannonBase::Imcs::PersistedLoadState::STALE, state.state);
}
TEST(RapidRecoveryProtocol, ExplicitEpochResetRemovesStaleMetadata) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  ASSERT_TRUE(manager.persist_table_state({17, 3, 100, 150, ShannonBase::Imcs::PersistedLoadState::STALE, 15}));
  ASSERT_TRUE(manager.reset_epoch());
  EXPECT_FALSE(manager.recovery_required());
  EXPECT_FALSE(std::filesystem::exists(manager.table_state_path()));
  EXPECT_FALSE(manager.recovery_tainted());
  ASSERT_TRUE(manager.persist_table_state({17, 1, 200, 250}));
  ShannonBase::Imcs::RecoveryTableState state;
  ASSERT_EQ(0, manager.load_table_state(&state));
  EXPECT_EQ(ShannonBase::Imcs::PersistedLoadState::AVAILABLE, state.state);
}
TEST(RapidRecoveryProtocol, CorruptMetadataFailsClosed) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  ASSERT_TRUE(manager.persist_table_state({17, 3, 100, 150}));
  std::fstream file(manager.table_state_path(), std::ios::in | std::ios::out | std::ios::binary);
  file.seekp(6);
  file.put('x');
  file.close();
  ShannonBase::Imcs::RecoveryTableState state;
  EXPECT_NE(0, manager.load_table_state(&state));
  EXPECT_TRUE(manager.recovery_tainted());
}
TEST(RapidRecoveryProtocol, TruncatedMetadataFailsClosed) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  ASSERT_TRUE(manager.persist_table_state({17, 3, 100, 150}));
  std::filesystem::resize_file(manager.table_state_path(), 12);
  ShannonBase::Imcs::RecoveryTableState state;
  EXPECT_NE(0, manager.load_table_state(&state));
  EXPECT_TRUE(manager.recovery_tainted());
}
TEST(RapidRecoveryProtocol, MetadataRejectsInvalidStateAndWatermarks) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  EXPECT_FALSE(manager.persist_table_state({17, 3, 150, 100}));
  EXPECT_FALSE(
      manager.persist_table_state({17, 3, 100, 150, static_cast<ShannonBase::Imcs::PersistedLoadState>(9), 15}));
  EXPECT_FALSE(manager.persist_table_state({17, 3, 100, 150, ShannonBase::Imcs::PersistedLoadState::STALE, 0}));
  EXPECT_FALSE(manager.persist_table_state({17, 3, 100, 150, ShannonBase::Imcs::PersistedLoadState::STALE, 255}));
  EXPECT_FALSE(manager.recovery_tainted());
}
TEST(RapidRecoveryProtocol, ManifestRejectsPersistenceBeforeSnapshot) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  write_watermark_manifest(manager, 3, 150, 100);
  ShannonBase::Imcs::RecoveryManifest manifest;
  EXPECT_NE(0, manager.load_manifest(1, &manifest));
}

TEST(RapidRecoveryProtocol, ManifestRejectsDuplicateNativeChunks) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  ShannonBase::Imcs::ManifestImcuEntry entry;
  write_watermark_manifest(manager, 3, 100, 150, {entry, entry});
  ShannonBase::Imcs::RecoveryManifest manifest;
  EXPECT_NE(0, manager.load_manifest(1, &manifest));
}
TEST(RapidRecoveryProtocol, ManifestRejectsUnknownChunkState) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  ShannonBase::Imcs::ManifestImcuEntry entry;
  entry.state = static_cast<ShannonBase::Imcs::ManifestImcuState>(255);
  write_watermark_manifest(manager, 3, 100, 150, {entry});
  ShannonBase::Imcs::RecoveryManifest manifest;
  EXPECT_NE(0, manager.load_manifest(1, &manifest));
}
TEST(RapidRecoveryProtocol, NativeObjectMustBelongToItsGeneration) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  ShannonBase::Imcs::ManifestImcuEntry entry;
  entry.state = ShannonBase::Imcs::ManifestImcuState::CHECKPOINTED;
  entry.snapshot_size = 100;
  entry.snapshot_file = "checkpoint-2/imcu_0.snap";
  write_watermark_manifest(manager, 3, 100, 150, {entry});
  ShannonBase::Imcs::RecoveryManifest rejected;
  EXPECT_NE(0, manager.load_manifest(1, &rejected));
  entry.snapshot_file = "checkpoint-1/imcu_0.snap";
  write_watermark_manifest(manager, 3, 100, 150, {entry});
  ShannonBase::Imcs::RecoveryManifest restored;
  ASSERT_EQ(0, manager.load_manifest(1, &restored));
  ASSERT_EQ(restored.imcus.size(), 1u);
  EXPECT_EQ(restored.imcus[0].snapshot_file, entry.snapshot_file);
}
TEST(RapidRecoveryProtocol, NativeObjectMustContainItsHeader) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  ShannonBase::Imcs::ManifestImcuEntry entry;
  entry.state = ShannonBase::Imcs::ManifestImcuState::CHECKPOINTED;
  entry.snapshot_size = 1;
  entry.snapshot_file = "checkpoint-1/imcu_0.snap";
  write_watermark_manifest(manager, 3, 100, 150, {entry});
  ShannonBase::Imcs::RecoveryManifest manifest;
  EXPECT_NE(0, manager.load_manifest(1, &manifest));
}

TEST(RapidRecoveryProtocol, UncheckpointedChunkCannotCertifyNativeRecovery) {
  RevocationDirectory directory;
  ShannonBase::Imcs::TablePersistenceManager manager(directory.snapshots(), "db", "table");
  ShannonBase::Imcs::ManifestImcuEntry entry;
  write_watermark_manifest(manager, 3, 100, 150, {entry});
  // Qualification must fail before any column object is needed: there is no
  // native data or Rapid WAL that could reconstruct this declared chunk.
  EXPECT_NE(0, manager.recover({nullptr}));
}

TEST(RapidRecoveryProtocol, NumericBinlogRolloverAndOutOfOrderCallbacks) {
  NotificationTracker tracker;
  tracker.initialize({"binlog.999999", 400, ""});
  tracker.committed(1, {"/var/log/binlog.1000000", 100, ""});
  tracker.committed(2, {"binlog.999999", 800, ""});
  tracker.committed(3, {"binlog.1000000", 90, ""});
  std::lock_guard lock(tracker.mutex());
  EXPECT_EQ(tracker.position().file, "/var/log/binlog.1000000");
  EXPECT_EQ(tracker.position().offset, 100u);
  EXPECT_FALSE(tracker.disabled());
}
TEST(RapidRecoveryProtocol, BinlogSuffixMustBeAnUnsignedDecimal) {
  using ShannonBase::Populate::split_binlog_file;
  std::string_view prefix;
  uint64_t sequence{0};
  ASSERT_TRUE(split_binlog_file("mysql.bin.000042", prefix, sequence));
  EXPECT_EQ(prefix, "mysql.bin");
  EXPECT_EQ(sequence, 42u);
  for (auto invalid : {"binlog", "binlog.", "binlog.-1", "binlog.12x", "binlog.18446744073709551616"})
    EXPECT_FALSE(split_binlog_file(invalid, prefix, sequence));
}

TEST(RapidRecoveryProtocol, DifferentBinlogSourceDisablesCheckpoint) {
  NotificationTracker tracker;
  tracker.initialize({"binlog.000001", 100, ""});
  tracker.committed(1, {"other.000002", 200, ""});
  std::lock_guard lock(tracker.mutex());
  EXPECT_TRUE(tracker.disabled());
  EXPECT_FALSE(tracker.needs_checkpoint());
}
TEST(RapidRecoveryProtocol, ResetFencesExistingTrackersUntilReload) {
  NotificationTracker tracker;
  tracker.initialize({"binlog.000002", 100, ""});
  NotificationTracker::source_reset();
  std::lock_guard lock(tracker.mutex());
  EXPECT_TRUE(tracker.disabled());
  tracker.initialize({"binlog.000001", 100, ""});
  EXPECT_FALSE(tracker.quiescent());
  tracker.reset();
  tracker.initialize({"binlog.000001", 100, ""});
  EXPECT_TRUE(tracker.quiescent());
}
TEST(RapidRecoveryProtocol, OutstandingSourceTransactionHasAgeDiagnostic) {
  NotificationTracker tracker;
  const auto seq = tracker.notify(42);
  tracker.applied(seq);
  EXPECT_NE(tracker.checkpoint_blockers().find("oldest age seconds:"), std::string::npos);
  tracker.aborted(42);
  EXPECT_TRUE(tracker.checkpoint_blockers().empty());
}

TEST(RapidRecoveryProtocol, ExactPinsProtectQueriesAndUnpublishedConsumerWork) {
  using namespace ShannonBase;
  const auto mode = Populate::configured_change_propagation_mode.exchange(Populate::CopyInfoMode::COMMITTED_BINLOG);
  auto &coordinator = TransactionCoordinator::instance();
  coordinator.observe_commit_scn(200);
  auto publication = coordinator.pin_scn(50);
  EXPECT_LE(coordinator.get_gc_safe_scn(), 50u);
  auto query = coordinator.pin_scn(25);
  coordinator.observe_commit_scn(300);  // a concurrent load must not advance the consumer horizon
  EXPECT_LE(coordinator.get_gc_safe_scn(), 25u);
  query.reset();
  EXPECT_LE(coordinator.get_gc_safe_scn(), 50u);
  publication.reset();
  Populate::configured_change_propagation_mode.store(mode);
}

TEST(RapidRecoveryProtocol, ReplacingOneSnapshotPreservesOtherReadersAtTheSameScn) {
  using namespace ShannonBase;
  const auto mode = Populate::configured_change_propagation_mode.exchange(Populate::CopyInfoMode::COMMITTED_BINLOG);
  auto &coordinator = TransactionCoordinator::instance();
  Transaction first(nullptr), second(nullptr);
  const auto original = coordinator.register_snapshot(&first);
  EXPECT_TRUE(coordinator.register_snapshot(&second, original));
  coordinator.observe_commit_scn(original + 1);
  EXPECT_EQ(coordinator.register_snapshot(&first), original + 1);
  EXPECT_EQ(coordinator.get_gc_safe_scn(), original);

  coordinator.unregister_transaction(&second);
  EXPECT_EQ(coordinator.get_gc_safe_scn(), original + 1);
  EXPECT_FALSE(coordinator.register_snapshot(&first, original));
  coordinator.observe_commit_scn(original + 2);
  EXPECT_EQ(coordinator.get_gc_safe_scn(), original + 1);
  coordinator.unregister_snapshot(&first);
  EXPECT_EQ(coordinator.get_gc_safe_scn(), original + 2);
  Populate::configured_change_propagation_mode.store(mode);
}

TEST(RapidRecoveryProtocol, RestoredFrontierAdvancesAllocatorWithoutRewinding) {
  auto &coordinator = ShannonBase::TransactionCoordinator::instance();
  const uint64_t restored = coordinator.get_current_scn() + 10000;
  coordinator.observe_commit_scn(restored);
  const auto first = coordinator.allocate_scn();
  EXPECT_GT(first, restored);
  coordinator.observe_commit_scn(restored - 100);
  const auto second = coordinator.allocate_scn();
  EXPECT_GT(second, first);
  coordinator.abandon_commit_scn(first);
  coordinator.abandon_commit_scn(second);
  EXPECT_GE(coordinator.get_current_scn(), restored);
}

TEST(RapidPropagationState, AccessorReturnsSingleProcessState) {
  auto &state = ShannonBase::Populate::propagation_state();
  EXPECT_EQ(&state, &ShannonBase::Populate::propagation_state());
  EXPECT_GE(state.shards[0].buffers.size(), 0u);
}

TEST(RapidRecoveryProtocol, UnpendingTableChangeDoesNotTaintImage) {
  RevocationDirectory directory;
  RecoveryManager manager(directory.snapshots());
  EXPECT_EQ(0u, manager.scan_pending_recovery());
  manager.note_unregistered_change("db", "not_pending");
  EXPECT_FALSE(manager.table_manager("db", "not_pending")->recovery_tainted());
}

TEST(RapidOffPageCapture, NullTableReportsNoOffPageData) {
  EXPECT_FALSE(ShannonBase::Populate::table_has_off_page_blob_data(nullptr));
}

TEST(RapidOffPageCapture, RowImageReservationLifecycle) {
  using ShannonBase::Populate::change_record_buff_t;
  using ShannonBase::Populate::Source;
  change_record_buff_t record(Source::COPY_INFO, 128);
  EXPECT_TRUE(record.has_row_image());
  EXPECT_TRUE(record.has_buff0());
  EXPECT_TRUE(record.has_buff1());
  EXPECT_EQ(record.m_size, 128u);

  change_record_buff_t empty(Source::COPY_INFO, 0);
  EXPECT_TRUE(empty.has_row_image());
  EXPECT_FALSE(empty.has_buff0());

  change_record_buff_t impossible(Source::COPY_INFO, std::numeric_limits<size_t>::max());
  EXPECT_FALSE(impossible.has_row_image());
}

TEST(RapidThreadLifecycle, DefaultThreadHandleIsInactive) {
  IB_thread thread;
  EXPECT_EQ(thread.state(), IB_thread::State::INVALID);
}

TEST(RapidThreadLifecycle, PropagationCoordinatorStartsStopped) {
  EXPECT_FALSE(ShannonBase::Populate::propagation_state().thread_started.load(std::memory_order_acquire));
}

TEST(NotificationTrackerState, IndependentTransactionsMustAllSettle) {
  NotificationTracker tracker;
  const auto first = tracker.notify(101);
  const auto second = tracker.notify(102);
  tracker.committed(101, {"binlog.000001", 100, ""});
  tracker.applied(first);
  EXPECT_FALSE(tracker.quiescent());
  tracker.committed(102, {"binlog.000001", 200, ""});
  tracker.applied(second);
  EXPECT_TRUE(tracker.quiescent());
  EXPECT_EQ(tracker.position().offset, 200u);
}

TEST(NotificationTrackerState, AbortingOneTransactionKeepsOtherPendingSequence) {
  NotificationTracker tracker;
  const auto first = tracker.notify(201);
  const auto second = tracker.notify(202);
  tracker.aborted(201);
  tracker.committed(202, {"binlog.000001", 100, ""});
  tracker.applied(second);
  EXPECT_FALSE(tracker.quiescent());
  tracker.applied(first);
  EXPECT_TRUE(tracker.quiescent());
}

TEST(NotificationTrackerState, AdvanceQuiescentRequiresNoOutstandingWork) {
  NotificationTracker tracker;
  const auto seq = tracker.notify(301);
  const auto before = tracker.sequence();
  tracker.advance_quiescent({"binlog.000001", 400, ""});
  EXPECT_EQ(tracker.sequence(), before);
  EXPECT_FALSE(tracker.position().valid());

  tracker.committed(301, {"binlog.000001", 400, ""});
  tracker.applied(seq);
  tracker.advance_quiescent({"binlog.000001", 500, ""});
  EXPECT_GT(tracker.sequence(), before);
  EXPECT_EQ(tracker.position().offset, 500u);
}

TEST(NotificationTrackerState, InvalidateDisablesFurtherNotifications) {
  NotificationTracker tracker;
  tracker.initialize({"binlog.000001", 100, ""});
  EXPECT_TRUE(tracker.quiescent());
  tracker.invalidate();
  EXPECT_TRUE(tracker.disabled());
  EXPECT_FALSE(tracker.quiescent());
  EXPECT_EQ(tracker.notify(401), 0u);
  EXPECT_FALSE(tracker.needs_checkpoint());
}

TEST(NotificationTrackerState, CheckpointBoundaryStopsNeedsCheckpoint) {
  NotificationTracker tracker;
  const auto seq = tracker.notify(501);
  tracker.committed(501, {"binlog.000001", 100, ""});
  tracker.applied(seq);
  EXPECT_TRUE(tracker.needs_checkpoint());
  tracker.checkpoint_published(tracker.sequence());
  EXPECT_FALSE(tracker.needs_checkpoint());
}

TEST(BinlogPositionReaderTest, CertifiesOnlyValidBinlogPrefixes) {
  using ShannonBase::Utils::BinlogPositionReader;
  using ShannonBase::Populate::BinlogPosition;
  std::istringstream same_prefix(std::string("\xfe" "binABCD", 8));
  BinlogPosition position{"binlog.000001", 8, {}};
  EXPECT_TRUE(BinlogPositionReader::certify_stream(same_prefix, position));
  EXPECT_FALSE(position.prefix_digest.empty());

  std::istringstream identical(std::string("\xfe" "binABCD", 8));
  BinlogPosition same{"binlog.000001", 8, {}};
  EXPECT_TRUE(BinlogPositionReader::certify_stream(identical, same));
  EXPECT_EQ(position.prefix_digest, same.prefix_digest);

  std::istringstream different_bytes(std::string("\xfe" "binWXYZ", 8));
  BinlogPosition different{"binlog.000001", 8, {}};
  EXPECT_TRUE(BinlogPositionReader::certify_stream(different_bytes, different));
  EXPECT_NE(position.prefix_digest, different.prefix_digest);
}

TEST(BinlogPositionReaderTest, RejectsBadMagicTruncatedInputAndInvalidOffset) {
  using ShannonBase::Utils::BinlogPositionReader;
  using ShannonBase::Populate::BinlogPosition;
  std::istringstream bad_magic("not-a-binlog");
  BinlogPosition bad_magic_position{"binlog.000001", 8, {}};
  EXPECT_FALSE(BinlogPositionReader::certify_stream(bad_magic, bad_magic_position));

  std::istringstream truncated(std::string("\xfe" "bin", 4));
  BinlogPosition truncated_position{"binlog.000001", 8, {}};
  EXPECT_FALSE(BinlogPositionReader::certify_stream(truncated, truncated_position));

  std::istringstream short_offset(std::string("\xfe" "binABCD", 8));
  BinlogPosition invalid_offset{"binlog.000001", 3, {}};
  EXPECT_FALSE(BinlogPositionReader::certify_stream(short_offset, invalid_offset));

  std::istringstream valid(std::string("\xfe" "binABCD", 8));
  BinlogPosition missing_file{"", 8, {}};
  EXPECT_FALSE(BinlogPositionReader::certify_stream(valid, missing_file));
}

TEST(RapidPropagationState, ShardsAndEmptyBufferHelpersAreDeterministic) {
  using namespace ShannonBase::Populate;
  EXPECT_EQ(&get_pop_shard(5), &get_pop_shard(5 + POP_SHARD_COUNT));
  EXPECT_NE(&get_pop_shard(5), &get_pop_shard(6));
  const table_id_t absent = ~table_id_t{0};
  EXPECT_FALSE(pop_buff_contains(absent));
}

TEST(RapidOffPageCapture, RowImagesShareOneAllocationAndAccountOffPageBytes) {
  using ShannonBase::Populate::change_record_buff_t;
  using ShannonBase::Populate::Source;
  change_record_buff_t record(Source::COPY_INFO, 64);
  ASSERT_TRUE(record.has_row_image());
  EXPECT_EQ(record.get_buff1(), record.get_buff0() + 64);
  EXPECT_EQ(record.payload_bytes(), 128u);

  std::shared_ptr<uchar[]> page(new uchar[16]);
  record.m_offpage_data0.emplace(3, std::make_pair(size_t{16}, page));
  EXPECT_EQ(record.payload_bytes(), 144u);

  record.m_accounted_bytes = 200;
  EXPECT_EQ(record.payload_bytes(), 200u);

  change_record_buff_t moved(std::move(record));
  EXPECT_TRUE(moved.has_row_image());
  EXPECT_EQ(moved.m_size, 64u);
}

TEST(RapidRecoveryProtocol, ClearPendingDropsRevocationFence) {
  RevocationDirectory directory;
  const auto schema = std::filesystem::path(directory.snapshots()) / "db";
  std::filesystem::create_directories(schema / "orders" / "checkpoints");
  RecoveryManager manager(directory.snapshots());
  ASSERT_EQ(1u, manager.scan_pending_recovery());
  manager.clear_recovery_pending("db", "orders");
  manager.note_unregistered_change("db", "orders");
  EXPECT_FALSE(manager.table_manager("db", "orders")->recovery_tainted());
}

TEST(RapidColumnRegistryTest, ReservePushEraseAndSnapshotAreConsistent) {
  using namespace ShannonBase;
  auto &registry = RpdColumnRegistry::Instance();
  const size_t before = registry.size();
  ASSERT_EQ(before, rpd_columns_count());

  rpd_column_info_t column{};
  column.table_id = 0x17FFF0001ULL;
  column.column_id = 7;
  std::strncpy(column.schema_name, "test_schema", sizeof(column.schema_name) - 1);
  std::strncpy(column.table_name, "registry_table", sizeof(column.table_name) - 1);

  registry.reserve(1);
  registry.push_back(column);
  EXPECT_EQ(before + 1, registry.size());
  EXPECT_EQ(before + 1, rpd_columns_count());

  auto snapshot = registry.snapshot();
  ASSERT_FALSE(snapshot.empty());
  EXPECT_EQ(0x17FFF0001ULL, snapshot.back().table_id);
  EXPECT_EQ(7u, snapshot.back().column_id);

  EXPECT_EQ(1u, registry.erase_if([](const auto &c) { return c.table_id == 0x17FFF0001ULL; }));
  EXPECT_EQ(before, registry.size());
  EXPECT_EQ(before, rpd_columns_snapshot().size());
}

TEST(RapidGlobalAccessors, CostEstimatorRoundTrips) {
  auto *saved = ShannonBase::rapid_cost_estimator();
  ShannonBase::set_rapid_cost_estimator(nullptr);
  EXPECT_EQ(nullptr, ShannonBase::rapid_cost_estimator());
  ShannonBase::set_rapid_cost_estimator(saved);
  EXPECT_EQ(saved, ShannonBase::rapid_cost_estimator());
}

TEST(RapidGlobalAccessors, ResourceGroupNamesRoundTrip) {
  auto &names = ShannonBase::ResMgmt::resource_group_names();
  char *saved_tp = names.tp_group;
  char *saved_ap = names.ap_group;
  names.tp_group = const_cast<char *>("rapid_tp_test");
  names.ap_group = const_cast<char *>("rapid_ap_test");
  EXPECT_STREQ("rapid_tp_test", ShannonBase::ResMgmt::resource_group_names().tp_group);
  EXPECT_STREQ("rapid_ap_test", ShannonBase::ResMgmt::resource_group_names().ap_group);
  names.tp_group = saved_tp;
  names.ap_group = saved_ap;
}

TEST(RapidGlobalAccessors, TempSpaceLimitRoundTrips) {
  auto saved = ShannonBase::ResMgmt::temp_space_limit();
  ShannonBase::ResMgmt::temp_space_limit() = saved + 4096;
  EXPECT_EQ(saved + 4096, ShannonBase::ResMgmt::temp_space_limit());
  ShannonBase::ResMgmt::temp_space_limit() = saved;
}

TEST(RapidGlobalAccessors, SelfLoadManagerRoundTrips) {
  auto *saved = ShannonBase::self_load_manager();
  ShannonBase::set_self_load_manager(nullptr);
  EXPECT_EQ(nullptr, ShannonBase::self_load_manager());
  ShannonBase::set_self_load_manager(saved);
  EXPECT_EQ(saved, ShannonBase::self_load_manager());
}

TEST(RapidGlobalAccessors, MemoryRootAccessorReturnsStableRoot) {
  EXPECT_EQ(&ShannonBase::rapid_mem_root(), &ShannonBase::rapid_mem_root());
}
