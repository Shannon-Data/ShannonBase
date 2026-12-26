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

   The fundmental code for imcs. for transaction.
   Now that, we use innodb trx as rapid's. But, in future, we will impl
   our own trx implementation, because we use innodb trx id in rapid
   for our visibility check.
*/
#include "storage/rapid_engine/trx/transaction.h"

#include <new>
#include "include/my_dbug.h"
#include "include/scope_guard.h"
#include "sql/mysqld.h"  // innodb_hton
#include "sql/sql_class.h"
#include "sql/transaction.h"

#include "storage/innobase/handler/ha_innodb.h"      // innobase_register_trx, isolation mapping
#include "storage/innobase/include/ha_prototypes.h"  // check_trx_exists
#include "storage/innobase/include/read0read.h"
#include "storage/innobase/include/trx0sys.h"

#include "storage/rapid_engine/handler/ha_shannon_rapid.h"
#include "storage/rapid_engine/imcs/imcu.h"
#include "storage/rapid_engine/imcs/table.h"
#include "storage/rapid_engine/include/rapid_config.h"
#include "storage/rapid_engine/populate/log_binlog.h"
#include "storage/rapid_engine/populate/log_commons.h"
#include "storage/rapid_engine/populate/log_propagation.h"

namespace ShannonBase {
namespace {
/**
  Register the exact THD-owned InnoDB transaction with MySQL/InnoDB.

  Rapid may be the only executor touching user data for a statement, so simply
  borrowing thd_to_trx()/check_trx_exists() is not enough: InnoDB still has to
  receive its normal statement/transaction callbacks in order to own ReadView
  rotation (READ COMMITTED) and transaction finalization (COMMIT/ROLLBACK).
  innobase_register_trx() is explicitly idempotent for the same transaction.
*/
bool register_innodb_trx(THD *thd, trx_t *trx) {
  if (thd == nullptr || trx == nullptr || innodb_hton == nullptr) return false;

  innobase_register_trx(innodb_hton, thd, trx);
  return true;
}

Transaction::ISOLATION_LEVEL isolation_level_from_thd(THD *thd) {
  switch (thd_tx_isolation(thd)) {
    case ISO_READ_UNCOMMITTED:
      return Transaction::ISOLATION_LEVEL::READ_UNCOMMITTED;
    case ISO_READ_COMMITTED:
      return Transaction::ISOLATION_LEVEL::READ_COMMITTED;
    case ISO_REPEATABLE_READ:
      return Transaction::ISOLATION_LEVEL::READ_REPEATABLE;
    case ISO_SERIALIZABLE:
    default:
      return Transaction::ISOLATION_LEVEL::SERIALIZABLE;
  }
}

std::shared_mutex g_trx_subscribers_mutex;
std::vector<TransactionSubscriber *> g_trx_subscribers;

template <typename Callback, typename... Args>
void notify_transaction_subscribers(THD *thd, Callback callback, Args... args) {
  if (thd == nullptr) return;

  // Shared lock lets independent statement/transaction callbacks proceed in
  // parallel; unsubscribe() takes the exclusive lock, preserving the lifetime
  // boundary: once it returns, no callback can still hold the raw pointer.
  std::shared_lock<std::shared_mutex> lock(g_trx_subscribers_mutex);
  for (auto *subscriber : g_trx_subscribers) {
    if (subscriber != nullptr) (subscriber->*callback)(thd, args...);
  }
}
}  // namespace

static ShannonBase::Rapid_ha_data *&get_ha_data_or_null(THD *const thd) {
  ShannonBase::Rapid_ha_data **ha_data =
      reinterpret_cast<ShannonBase::Rapid_ha_data **>(thd_ha_data(thd, ShannonBase::shannon_rapid_hton()));
  return *ha_data;
}

static ShannonBase::Rapid_ha_data *&get_ha_data(THD *const thd) {
  auto *&ha_data = get_ha_data_or_null(thd);
  if (ha_data == nullptr) {
    ha_data = new (std::nothrow) ShannonBase::Rapid_ha_data();
  }
  return ha_data;
}

Transaction::Transaction(THD *thd) : m_thd(thd) {
  // check_trx_exists() creates the THD's *InnoDB-owned* transaction object if
  // needed and returns that same primary transaction. Rapid merely keeps a
  // borrowed pointer; there is no second trx_allocate_for_mysql() universe.
  if (m_thd != nullptr) {
    m_primary_trx = check_trx_exists(m_thd);
    m_iso_level = isolation_level_from_thd(m_thd);
  }
}

Transaction::~Transaction() {
  release_snapshot();

  // A still-active Rapid physical transaction means Rapid-local versions were
  // left unfinished. Clean those up, but never touch the borrowed InnoDB trx.
  if (has_physical_transaction()) {
    TransactionCoordinator::instance().unregister_transaction(this);
  }

  reset_physical_state(0);

  notify_transaction_subscribers(m_thd, &TransactionSubscriber::on_transaction_detach);

  m_primary_trx = nullptr;
}

Transaction *Transaction::find_trx(THD *const thd) {
  if (thd == nullptr || shannon_rapid_hton() == nullptr) return nullptr;

  auto *ha_data = get_ha_data_or_null(thd);
  return ha_data != nullptr ? ha_data->get_trx() : nullptr;
}

Transaction *Transaction::get_or_create_trx(THD *thd) {
  if (thd == nullptr || shannon_rapid_hton() == nullptr) return nullptr;

  auto *trx = find_trx(thd);
  if (trx != nullptr) return trx;

  auto *ha_data = get_ha_data(thd);
  if (ha_data == nullptr) return nullptr;

  trx = new (std::nothrow) Transaction(thd);
  if (trx == nullptr) return nullptr;

  if (trx->m_primary_trx == nullptr) {
    delete trx;
    return nullptr;
  }

  ha_data->set_trx(trx);
  return trx;
}

void Transaction::free_trx_from_thd(THD *const thd) {
  if (thd == nullptr || shannon_rapid_hton() == nullptr) return;

  auto *&ha_data = get_ha_data_or_null(thd);
  if (ha_data == nullptr) return;

  Transaction *trx = ha_data->get_trx();
  ha_data->set_trx(nullptr);
  delete trx;
  delete ha_data;
  ha_data = nullptr;
}

void Transaction::subscribe(TransactionSubscriber *subscriber) {
  if (subscriber == nullptr) return;

  std::unique_lock<std::shared_mutex> lock(g_trx_subscribers_mutex);
  if (std::find(g_trx_subscribers.begin(), g_trx_subscribers.end(), subscriber) == g_trx_subscribers.end()) {
    g_trx_subscribers.push_back(subscriber);
  }
}

void Transaction::unsubscribe(TransactionSubscriber *subscriber) {
  if (subscriber == nullptr) return;

  std::unique_lock<std::shared_mutex> lock(g_trx_subscribers_mutex);
  g_trx_subscribers.erase(std::remove(g_trx_subscribers.begin(), g_trx_subscribers.end(), subscriber),
                          g_trx_subscribers.end());
}

int Transaction::begin() {
  if (m_thd == nullptr) return HA_ERR_GENERIC;

  // The facade can survive multiple SQL transactions on the same THD. Refresh
  // both pieces of primary SQL state at each begin instead of accepting a
  // caller-supplied isolation value that can drift from the THD.
  m_primary_trx = check_trx_exists(m_thd);
  if (m_primary_trx == nullptr) return HA_ERR_GENERIC;

  m_iso_level = isolation_level_from_thd(m_thd);

  // Scan and COUNT paths can bypass begin_stmt(). Rotate a borrowed RC view
  // here once per SQL statement, never once per table or cursor rescan.
  // Nested statements share the enclosing statement's snapshot lifetime.
  const auto statement_id = static_cast<uint64_t>(m_thd->query_id);
  if (!m_thd->in_sub_stmt && m_read_statement_id != statement_id) {
    if (m_iso_level <= ISOLATION_LEVEL::READ_COMMITTED && MVCC::is_view_active(m_primary_trx->read_view)) {
      // InnoDB keeps the view open while primary tables are still in use.
      innobase_end_secondary_read_statement(m_thd);
      if (!has_snapshot()) release_snapshot();
    }

    m_read_statement_id = statement_id;
  }

  // Vectorized scans can bypass handler::start_stmt(). Register Rapid here as
  // well, so SQL statement/transaction completion releases its retention fence.
  // Leaving a read-only facade unregistered pins GC at zero until disconnect.
  if (shannon_rapid_hton()) {
    trans_register_ha(m_thd, false, shannon_rapid_hton(), nullptr);
    if (thd_test_options(m_thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
      trans_register_ha(m_thd, true, shannon_rapid_hton(), nullptr);
  }

  // Even when the statement is executed entirely by Rapid, register the exact
  // primary transaction with InnoDB/MySQL.  This keeps statement-end ReadView
  // rotation and transaction-end commit/rollback under InnoDB ownership.
  if (!register_innodb_trx(m_thd, m_primary_trx)) return HA_ERR_GENERIC;

  // If Rapid is the first engine that needs a transaction for this statement,
  // initialize/start the *primary* InnoDB transaction as a read-only snapshot
  // owner.  Do not create a second transaction and do not change isolation on
  // an already-started transaction.
  if (!trx_is_started(m_primary_trx)) {
    m_primary_trx->isolation_level =
        innobase_trx_map_isolation_level(static_cast<enum_tx_isolation>(thd_tx_isolation(m_thd)));
    trx_start_if_not_started(m_primary_trx, false, UT_LOCATION_HERE);
  }

  if (!has_physical_transaction()) m_start_scn = TransactionCoordinator::instance().get_current_scn();
  return SHANNON_SUCCESS;
}

int Transaction::begin_stmt() {
  // Registering Rapid is per-table, not per-statement: a multi-table statement
  // (LOCK TABLES, multi-table DML) registers once per table. Only the first
  // registration opens the statement; treating the others as a new statement
  // fired a spurious statement rollback -- and with it a fail-closed
  // quarantine -- for a statement that was healthy.
  if (m_stmt_active) return SHANNON_SUCCESS;

  // Re-register on every SQL statement. InnoDB explicitly permits registering
  // the same transaction repeatedly and uses this to track statement borders.
  const int ret = begin();
  if (ret != SHANNON_SUCCESS) return ret;

  // InnoDB/server owns statement savepoints and undo. Rapid's statement flag
  // only tracks its own callback boundary.
  m_stmt_active = true;
  return SHANNON_SUCCESS;
}

int Transaction::rollback() {
  const int ret = rollback_internal();
  notify_transaction_subscribers(m_thd, &TransactionSubscriber::on_transaction_rollback);
  return ret;
}

void Transaction::reset_physical_state(uint64_t commit_scn) {
  m_start_scn = 0;
  m_commit_scn = commit_scn;
  m_stmt_active = false;
}

void Transaction::finish_transaction(uint64_t commit_scn) {
  release_snapshot();
  reset_physical_state(commit_scn);
}

int Transaction::commit() {
  // Never call trx_commit_for_mysql() here. m_primary_trx is owned and
  // committed by InnoDB/server transaction coordination. This commit only
  // finalizes legacy/internal Rapid physical MVCC state if any was registered.
  if (has_physical_transaction() && !TransactionCoordinator::instance().commit_transaction(this)) {
    reconcile_on_external_abort();
    return HA_ERR_GENERIC;
  }

  finish_transaction(m_commit_scn);
  return SHANNON_SUCCESS;
}

int Transaction::rollback_internal() {
  // Never call trx_rollback_for_mysql() on the borrowed primary transaction.
  // Roll back only Rapid-local physical versions, if this compatibility path
  // was used by an internal mutation.
  auto &coordinator = TransactionCoordinator::instance();
  if (has_physical_transaction() && !coordinator.rollback_transaction(this)) {
    const Transaction::ID txn_id = m_physical_txn_id.load(std::memory_order_acquire);
    // Keep the coordinator entry and facade intact for a retry after failed undo.
    if (txn_id != 0 && coordinator.is_transaction_active(txn_id)) return HA_ERR_GENERIC;
    coordinator.unregister_transaction(this);
  }

  finish_transaction();
  return SHANNON_SUCCESS;
}

int Transaction::commit_stmt() {
  // COPY_INFO can register Rapid only for handlerton callbacks without
  // executing a Rapid iterator, so m_stmt_active is not a precondition for
  // publishing the server statement boundary to subscribers.
  m_stmt_active = false;
  notify_transaction_subscribers(m_thd, &TransactionSubscriber::on_statement_commit);
  return SHANNON_SUCCESS;
}

int Transaction::rollback_stmt() {
  // As with commit_stmt(), publish the server statement boundary even when
  // Rapid did not execute the statement itself. Subscribers own any
  // subsystem-specific response such as COPY_INFO fail-closed quarantine.
  m_stmt_active = false;
  notify_transaction_subscribers(m_thd, &TransactionSubscriber::on_statement_rollback);
  return SHANNON_SUCCESS;
}

int Transaction::rollback_to_savepoint(void *const savepoint) {
  notify_transaction_subscribers(m_thd, &TransactionSubscriber::on_savepoint_rollback,
                                 "ROLLBACK TO SAVEPOINT after DML was already propagated");
  (void)savepoint;

  // Rapid has no per-savepoint undo. Any physical Rapid mutations already made
  // by this transaction cannot be partially undone, so roll back the Rapid
  // physical transaction and quarantine every table it touched instead of
  // letting changes after the savepoint commit or diverge from the primary.
  if (has_physical_transaction()) {
    TransactionCoordinator::instance().quarantine_transaction_tables(this);
    if (!TransactionCoordinator::instance().rollback_transaction(this)) {
      // Keep the physical transaction retryable; the caller/destructor will
      // eventually retire it.
      return HA_ERR_GENERIC;
    }
    // The SQL transaction continues with its existing snapshot.
    reset_physical_state(0);
  }
  return SHANNON_SUCCESS;
}

void Transaction::reconcile_on_external_abort() {
  auto &coordinator = TransactionCoordinator::instance();
  if (has_physical_transaction() && !coordinator.rollback_transaction(this)) {
    coordinator.unregister_transaction(this);
  }

  finish_transaction();
}

::ReadView *Transaction::acquire_snapshot() {
  if (m_primary_trx == nullptr) return nullptr;

  if (m_iso_level == ISOLATION_LEVEL::READ_UNCOMMITTED) return m_primary_trx->read_view;

  // CAPTURE purge uses InnoDB's oldest ReadView. Only COMMITTED_BINLOG
  // selects physical versions by the exact SCN assigned to this query.
  if (!m_snapshot_registered &&
      Populate::configured_change_propagation_mode.load() == Populate::CopyInfoMode::COMMITTED_BINLOG) {
    const uint64_t scn = Populate::CommittedBinlog::query_scn(m_thd);
    if (!TransactionCoordinator::instance().register_snapshot(this, scn)) return nullptr;
    m_snapshot_registered = true;
  }

  // The ReadView is allocated *on the primary InnoDB transaction*. Rapid may
  // request the view because it is the consistent-read executor, but the view
  // remains InnoDB state and is never copied into a Rapid snapshot.
  if (!MVCC::is_view_active(m_primary_trx->read_view)) {
    if (!trx_is_started(m_primary_trx)) {
      trx_start_if_not_started(m_primary_trx, false, UT_LOCATION_HERE);
    }
    trx_assign_read_view(m_primary_trx);
  }

  return m_primary_trx->read_view;
}

int Transaction::release_snapshot() {
  if (m_snapshot_registered) {
    TransactionCoordinator::instance().unregister_snapshot(this);
    m_snapshot_registered = false;
  }

  // Do not view_close() m_primary_trx->read_view here. The SQL ReadView belongs
  // to InnoDB's transaction/statement lifecycle; Rapid only drops its own GC
  // retention fence.
  return SHANNON_SUCCESS;
}

bool Transaction::changes_visible(Transaction::ID trx_id, const char *table_name) {
  // trx_id 0 is transaction-independent (Rapid LOAD / system versions) and also
  // the id InnoDB uses for read-only transactions. Its changes are by
  // definition already committed, so they are visible to every reader. Must be
  // handled here: InnoDB's ReadView::changes_visible() asserts id > 0.
  if (trx_id == 0) return true;

  ::ReadView *view = get_snapshot();
  if (MVCC::is_view_active(view)) {
    // ReadView only uses the name for diagnostics, but it dereferences it.
    static char anonymous_table[] = "";
    table_name_t name;
    name.m_name = table_name != nullptr ? const_cast<char *>(table_name) : anonymous_table;
    return view->changes_visible(trx_id, name);
  }
  return false;
}

bool Transaction::is_version_visible(Transaction *reader, ID reader_id, uint64_t reader_scn, ID creator_id,
                                     uint64_t version_scn, bool committed, const char *table_name) {
  if (reader_id != 0 && reader_id == creator_id) return true;
  if (!reader) return committed && version_scn <= reader_scn;
  if (reader->isolation_level() == ISOLATION_LEVEL::READ_UNCOMMITTED) return true;

  // The primary may have committed before Rapid received its outcome.
  // InnoDB decides visibility for every real creator, even while ACTIVE.
  if (creator_id != 0) return reader->changes_visible(creator_id, table_name);
  if (!committed) return reader->has_snapshot();
  return Populate::configured_change_propagation_mode.load() != Populate::CopyInfoMode::COMMITTED_BINLOG ||
         version_scn <= reader_scn;
}

bool Transaction::has_snapshot() const {
  return m_primary_trx != nullptr && MVCC::is_view_active(m_primary_trx->read_view);
}

::ReadView *Transaction::get_snapshot() const { return m_primary_trx != nullptr ? m_primary_trx->read_view : nullptr; }

bool Transaction::register_imcu_modification(std::shared_ptr<ShannonBase::Imcs::Imcu> imcu) {
  if (!imcu) return true;

  // This method represents a legacy/internal Rapid *physical* mutation, not the
  // notification/COPY_INFO path. Direct notification propagation is owned by
  // the Populate subsystem and bypasses this THD-local coordinator.
  const Transaction::ID txn_id = get_id();
  if (txn_id == 0) {
    // Read-only primary transactions use id 0, which must never become a Rapid
    // coordinator key or masquerade as a source writer transaction.
    ib::error() << "Rapid: refusing to register a physical IMCU mutation with primary trx id 0";
    return false;
  }

  if (!has_physical_transaction()) {
    // Freeze the source writer identity before entering the Rapid physical
    // coordinator. InnoDB may reset trx_t::id before Rapid's commit callback.
    m_physical_txn_id.store(txn_id, std::memory_order_release);
    try {
      m_start_scn = TransactionCoordinator::instance().register_transaction(this);
      if (!has_physical_transaction()) return false;
    } catch (const std::bad_alloc &) {
      m_physical_txn_id.store(0, std::memory_order_release);
      return false;
    }
  } else if (m_physical_txn_id.load(std::memory_order_acquire) != txn_id) {
    ib::error() << "Rapid: primary trx id changed while a physical Rapid transaction is active (captured="
                << m_physical_txn_id.load(std::memory_order_acquire) << ", current=" << txn_id << ")";
    return false;
  }

  return TransactionCoordinator::instance().register_imcu_modification(txn_id, std::move(imcu));
}

uint64_t TransactionCoordinator::register_transaction(Transaction *trx) {
  ut_a(trx != nullptr);
  const Transaction::ID txn_id = trx->m_physical_txn_id.load(std::memory_order_acquire);
  ut_ad(txn_id != 0);
  if (txn_id == 0) return get_current_scn();

  TransactionInfo info;
  info.txn_id = txn_id;
  info.trx = trx;
  info.start_time = std::chrono::system_clock::now();
  info.status = TransactionInfo::ACTIVE;

  std::unique_lock lock(m_txns_mutex);
  // Capture the start SCN under the coordinator lock so GC cannot advance the
  // floor past this transaction between the read and the registration.
  info.start_scn = get_current_scn();
  const uint64_t start_scn = info.start_scn;
  auto [it, inserted] = m_active_txns.try_emplace(txn_id, std::move(info));
  if (!inserted) {
    if (it->second.trx != trx) {
      trx->m_physical_txn_id.store(0, std::memory_order_release);
      return 0;
    }
    return it->second.start_scn;
  }
  auto undo = create_scope_guard([&] { m_active_txns.erase(it); });
  active_scn_lock(start_scn);
  undo.release();
  update_min_active_scn();
  return start_scn;
}

bool TransactionCoordinator::commit_transaction(Transaction *trx) { return finalize_transaction(trx, true); }

bool TransactionCoordinator::rollback_transaction(Transaction *trx) { return finalize_transaction(trx, false); }

bool TransactionCoordinator::finalize_transaction(Transaction *trx, bool commit) {
  ut_a(trx != nullptr);
  const auto txn_id = trx->m_physical_txn_id.load(std::memory_order_acquire);
  if (!txn_id) return false;

  uint64_t scn{0};
  auto abandon = create_scope_guard([&] { abandon_commit_scn(scn); });
  std::vector<std::shared_ptr<Imcs::Imcu>> imcus;
  {
    std::unique_lock lock(m_txns_mutex);
    auto it = m_active_txns.find(txn_id);
    if (it == m_active_txns.end() || it->second.trx != trx) return false;
    auto &info = it->second;
    // Only failed undo can be retried. Never commit a partially undone transaction.
    if (info.status != TransactionInfo::ACTIVE && (commit || info.commit_scn)) return false;
    if (!commit) info.status = TransactionInfo::PREPARING;
    try {
      imcus = info.modified_imcus;
    } catch (const std::bad_alloc &) {
      return false;
    }
    if (commit && !imcus.empty()) {
      scn = allocate_scn();
      if (!scn) return false;
    }
    info.status = TransactionInfo::PREPARING;
    info.commit_scn = scn;
  }

  // Finalize outside the coordinator lock. Failed undo retains all participants.
  bool ok{true};
  for (const auto &imcu : imcus) {
    if (commit) {
      imcu->commit_transaction(txn_id, scn);
    } else if (!imcu->rollback_transaction(txn_id)) {
      ib::error() << "Rapid: failed to rollback IMCU value versions for txn " << txn_id;
      ok = false;
    }
  }
  if (!ok) return false;

  {
    std::unique_lock lock(m_txns_mutex);
    auto it = m_active_txns.find(txn_id);
    if (it == m_active_txns.end() || it->second.trx != trx) return false;
    active_scn_unlock(it->second.start_scn);
    m_active_txns.erase(it);
    update_min_active_scn();
  }
  trx->m_physical_txn_id.store(0, std::memory_order_release);
  if (commit) {
    trx->m_commit_scn = scn;
    m_total_committed.fetch_add(1, std::memory_order_relaxed);
    if (scn) observe_commit_scn(scn);
  } else {
    m_total_aborted.fetch_add(1, std::memory_order_relaxed);
  }
  abandon.release();
  return true;
}

void TransactionCoordinator::quarantine_transaction_tables(Transaction *trx) {
  if (trx == nullptr) return;

  const Transaction::ID txn_id = trx->m_physical_txn_id.load(std::memory_order_acquire);
  if (txn_id == 0) return;

  std::vector<std::shared_ptr<ShannonBase::Imcs::Imcu>> imcus;
  {
    std::shared_lock<std::shared_mutex> lock(m_txns_mutex);
    auto it = m_active_txns.find(txn_id);
    if (it != m_active_txns.end()) imcus = it->second.modified_imcus;
  }

  // Keep the first occurrence order deterministic for diagnostics and avoid
  // quarantining the same table repeatedly.
  std::vector<table_id_t> tables;
  tables.reserve(imcus.size());
  for (const auto &imcu : imcus) {
    if (!imcu || imcu->owner() == nullptr) continue;

    const table_id_t table_id = imcu->owner()->meta().table_id;
    if (std::find(tables.begin(), tables.end(), table_id) == tables.end()) tables.push_back(table_id);
  }
  for (table_id_t table_id : tables) Populate::QuarantinePropagationTable(table_id);
}

void TransactionCoordinator::unregister_transaction(Transaction *trx) {
  ut_a(trx != nullptr);

  const Transaction::ID txn_id = trx->m_physical_txn_id.load(std::memory_order_acquire);
  std::vector<std::shared_ptr<ShannonBase::Imcs::Imcu>> imcus_to_rollback;
  {
    std::unique_lock<std::shared_mutex> lock(m_txns_mutex);
    bool floor_changed = erase_snapshot_locked(trx);
    // Transaction still in active list indicates improper commit/rollback, cleanup required
    auto it = txn_id != 0 ? m_active_txns.find(txn_id) : m_active_txns.end();
    if (it != m_active_txns.end()) {
      imcus_to_rollback = std::move(it->second.modified_imcus);
      active_scn_unlock(it->second.start_scn);
      m_active_txns.erase(it);
      m_total_aborted.fetch_add(1, std::memory_order_relaxed);
      floor_changed = true;
    }
    // Also covers the read-only facade case: dropping its snapshot registration
    // must publish the raised GC floor, even with no physical txn entry.
    if (floor_changed) update_min_active_scn();
  }

  // Roll back outside the coordinator lock: each IMCU takes its own locks, and
  // rollback_transaction() deliberately does the same. A failed defensive undo
  // must fail closed: quarantine the touched tables before retiring the state.
  for (auto &imcu : imcus_to_rollback) {
    if (imcu && !imcu->rollback_transaction(txn_id)) {
      ib::error() << "Rapid: failed to rollback IMCU value versions while unregistering txn " << txn_id;
      if (imcu->owner() != nullptr) Populate::QuarantinePropagationTable(imcu->owner()->meta().table_id);
    }
  }
  trx->m_physical_txn_id.store(0, std::memory_order_release);
}

bool TransactionCoordinator::register_imcu_modification(Transaction::ID txn_id,
                                                        std::shared_ptr<ShannonBase::Imcs::Imcu> imcu) {
  if (txn_id == 0 || !imcu) return false;

  std::unique_lock lock(m_txns_mutex);

  auto it = m_active_txns.find(txn_id);
  if (it == m_active_txns.end()) {
    ib::error() << "Rapid: IMCU modification registered for unknown txn " << txn_id;
    return false;
  }

  if (it->second.status != TransactionInfo::ACTIVE) {
    // The commit/rollback loop has already copied the IMCU list; this entry
    // would never be finalized, so fail loudly instead of dropping it silently.
    ib::error() << "Rapid: IMCU modification registered for txn " << txn_id
                << " after its finalization had already started";
    return false;
  }

  auto &modified = it->second.modified_imcus;
  if (std::find(modified.begin(), modified.end(), imcu) == modified.end()) {
    try {
      modified.push_back(std::move(imcu));
    } catch (const std::bad_alloc &) {
      ib::error() << "Rapid: could not record IMCU modification for txn " << txn_id;
      return false;
    }
  }
  return true;
}

std::shared_ptr<void> TransactionCoordinator::pin_scn(uint64_t scn) {
  struct Pin {
    TransactionCoordinator *owner{nullptr};
    uint64_t scn;
    ~Pin() {
      if (!owner) return;

      std::unique_lock lock(owner->m_txns_mutex);
      owner->active_scn_unlock(scn);
      owner->update_min_active_scn();
    }
  };

  auto pin = std::make_shared<Pin>();
  std::unique_lock lock(m_txns_mutex);
  // Arm the deleter only after insertion. A failed pin must never erase
  // another reader's reservation at the same SCN.
  DBUG_EXECUTE_IF("rapid_pin_scn_bad_alloc", { throw std::bad_alloc(); });

  active_scn_lock(scn);
  pin->scn = scn;
  pin->owner = this;
  update_min_active_scn();
  return pin;
}

uint64_t TransactionCoordinator::register_snapshot(Transaction *trx) {
  if (trx == nullptr) return 0;
  std::unique_lock lock(m_txns_mutex);
  // Capture the current SCN and register the snapshot in one critical section:
  // GC cannot advance the floor between the read and its protection.
  const uint64_t snapshot_scn = get_current_scn();
  set_snapshot_locked(trx, snapshot_scn);
  return snapshot_scn;
}

bool TransactionCoordinator::register_snapshot(Transaction *trx, uint64_t snapshot_scn) {
  if (trx == nullptr) return false;
  std::unique_lock lock(m_txns_mutex);
  // Explicit-SCN callers (COMMITTED_BINLOG) cannot retry with a newer SCN;
  // reject when the GC floor already moved past the requested snapshot.
  const uint64_t floor = get_min_active_scn();
  if (floor != UINT64_MAX && snapshot_scn < floor) return false;
  try {
    set_snapshot_locked(trx, snapshot_scn);
  } catch (const std::bad_alloc &) {
    return false;
  }
  return true;
}

void TransactionCoordinator::set_snapshot_locked(Transaction *trx, uint64_t snapshot_scn) {
  // Insert first so an allocation failure leaves the old fence in place.
  auto position = m_active_snapshot_scns.insert(snapshot_scn);
  auto undo = create_scope_guard([&] { m_active_snapshot_scns.erase(position); });
  auto [it, inserted] = m_active_snapshots.try_emplace(trx, position);
  if (!inserted) {
    m_active_snapshot_scns.erase(it->second);
    it->second = position;
  }
  undo.release();
  update_min_active_scn();
}

bool TransactionCoordinator::erase_snapshot_locked(Transaction *trx) {
  auto it = m_active_snapshots.find(trx);
  if (it == m_active_snapshots.end()) return false;

  m_active_snapshot_scns.erase(it->second);
  m_active_snapshots.erase(it);
  return true;
}

void TransactionCoordinator::unregister_snapshot(Transaction *trx) {
  if (trx == nullptr) return;

  std::unique_lock lock(m_txns_mutex);
  if (erase_snapshot_locked(trx)) update_min_active_scn();
}

std::optional<TransactionCoordinator::TransactionInfo> TransactionCoordinator::get_transaction_info(
    Transaction::ID txn_id) const {
  std::shared_lock lock(m_txns_mutex);
  auto it = m_active_txns.find(txn_id);
  if (it != m_active_txns.end()) return it->second;

  return std::nullopt;
}

std::vector<TransactionCoordinator::TransactionInfo> TransactionCoordinator::get_active_transactions() const {
  std::shared_lock lock(m_txns_mutex);
  std::vector<TransactionInfo> result;
  result.reserve(m_active_txns.size());
  for (const auto &[txn_id, info] : m_active_txns) {
    result.push_back(info);
  }
  return result;
}

bool TransactionCoordinator::is_transaction_active(Transaction::ID txn_id) const {
  std::shared_lock lock(m_txns_mutex);
  return m_active_txns.find(txn_id) != m_active_txns.end();
}

void TransactionCoordinator::update_min_active_scn() {
  // Caller holds m_txns_mutex exclusively.
  //
  // CAPTURE checks the primary ReadView horizon separately at purge time.
  // COMMITTED_BINLOG readers select versions by their exact published SCN.
  const bool committed =
      Populate::configured_change_propagation_mode.load() == Populate::CopyInfoMode::COMMITTED_BINLOG;

  uint64_t min_scn = get_current_scn();
  if (!m_active_scns.empty()) min_scn = std::min(min_scn, *m_active_scns.begin());

  if (committed && !m_active_snapshot_scns.empty()) min_scn = std::min(min_scn, *m_active_snapshot_scns.begin());

  m_min_active_scn.store(min_scn, std::memory_order_release);
}

void TransactionCoordinator::dump_active_transactions(std::ostream &out) const {
  std::shared_lock lock(m_txns_mutex);

  out << "Active Transactions: " << m_active_txns.size() << "\n";
  out << "Current SCN: " << get_current_scn() << "\n";
  out << "Min Active SCN: " << get_min_active_scn() << "\n\n";

  for (const auto &[txn_id, info] : m_active_txns) {
    out << "  TXN " << txn_id << ":\n";
    out << "    Start SCN: " << info.start_scn << "\n";
    out << "    Status: " << static_cast<int>(info.status) << "\n";
    out << "    Modified IMCUs: " << info.modified_imcus.size() << "\n";

    auto duration = std::chrono::system_clock::now() - info.start_time;
    auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
    out << "    Duration: " << seconds << " seconds\n\n";
  }
}

TransactionCoordinator::Statistics TransactionCoordinator::get_statistics() const {
  std::shared_lock lock(m_txns_mutex);

  Statistics stats;
  stats.active_count = m_active_txns.size();
  stats.total_committed = m_total_committed.load();
  stats.total_aborted = m_total_aborted.load();
  stats.current_scn = get_current_scn();
  stats.min_active_scn = get_min_active_scn();

  return stats;
}

uint64_t TransactionCoordinator::get_gc_source_trx_limit() const {
  if (Populate::configured_change_propagation_mode.load() == Populate::CopyInfoMode::COMMITTED_BINLOG)
    return UINT64_MAX;
  return trx_sys && trx_sys->mvcc ? trx_sys->mvcc->oldest_visible_trx_id() : 0;
}

uint64_t TransactionCoordinator::allocate_scn() {
  std::lock_guard lock(m_commit_clock_mutex);
  if (m_next_scn == UINT64_MAX) return 0;

  try {
    DBUG_EXECUTE_IF("rapid_commit_scn_bad_alloc", { throw std::bad_alloc(); });
    m_pending_commit_scns.insert(m_next_scn);
  } catch (const std::bad_alloc &) {
    return 0;
  }
  return m_next_scn++;
}

void TransactionCoordinator::recompute_published_commit_scn_locked() {
  uint64_t published = m_max_observed_commit_scn;
  if (!m_pending_commit_scns.empty()) {
    const uint64_t oldest_pending = *m_pending_commit_scns.begin();
    const uint64_t below_pending = oldest_pending > 0 ? oldest_pending - 1 : 0;
    published = std::min(published, below_pending);
  }
  m_published_commit_scn.store(published, std::memory_order_release);
}

void TransactionCoordinator::observe_commit_scn(uint64_t commit_scn) { advance_commit_clock(commit_scn, true); }

void TransactionCoordinator::observe_recovered_scn(uint64_t scn) { advance_commit_clock(scn, false); }

void TransactionCoordinator::advance_commit_clock(uint64_t commit_scn, bool release_reservation) {
  {
    std::lock_guard<std::mutex> lock(m_commit_clock_mutex);
    // Recovery can observe a frontier beyond this process's allocator.
    if (commit_scn >= m_next_scn) m_next_scn = commit_scn == UINT64_MAX ? UINT64_MAX : commit_scn + 1;
    if (release_reservation) m_pending_commit_scns.erase(commit_scn);
    m_max_observed_commit_scn = std::max(m_max_observed_commit_scn, commit_scn);
    // Publish only below the oldest still-pending commit SCN so a reader can
    // never observe SCN 11 before the still-uncommitted SCN 10 lands.
    recompute_published_commit_scn_locked();
  }

  // Re-evaluate the GC watermark against the newly-published physical clock.
  // update_min_active_scn() requires the transaction mutex exclusively.
  std::unique_lock lock(m_txns_mutex);
  update_min_active_scn();
}

void TransactionCoordinator::abandon_commit_scn(uint64_t commit_scn) {
  if (commit_scn == 0) return;
  {
    std::lock_guard<std::mutex> lock(m_commit_clock_mutex);
    m_pending_commit_scns.erase(commit_scn);
    recompute_published_commit_scn_locked();
  }
  std::unique_lock lock(m_txns_mutex);
  update_min_active_scn();
}

bool TransactionJournal::add_entry(Entry &&entry) {
  row_id_t row_id = entry.row_id;
  Transaction::ID txn_id = entry.txn_id;
  const uint64_t entry_scn = entry.scn;
  auto &shard = m_shards[shard_of(row_id)];
  std::unique_lock lock(shard.mutex);

  try {
    auto node = std::make_unique<Entry>(std::move(entry));
    // Reserve the row slot first. Once the transaction records the pointer,
    // publishing the chain head requires no further allocations.
    auto [row, new_row] = shard.entries.try_emplace(row_id);
    auto undo_row = create_scope_guard([&] {
      if (new_row) shard.entries.erase(row);
    });

    if (node->status == ACTIVE) {
      auto [txn, new_txn] = shard.txn_entries.try_emplace(txn_id);
      auto undo_txn = create_scope_guard([&] {
        if (new_txn) shard.txn_entries.erase(txn);
      });
      DBUG_EXECUTE_IF("rapid_journal_entry_bad_alloc", { throw std::bad_alloc(); });
      txn->second.push_back(node.get());
      undo_txn.release();
      if (new_txn) {
        m_active_txn_total.fetch_add(1, std::memory_order_release);
        shard.txn_entry_count.store(shard.txn_entries.size(), std::memory_order_release);
      }
    }
    if (node->status != COMMITTED) m_uncommitted_count.fetch_add(1, std::memory_order_release);
    node->prev = row->second.release();
    row->second = std::move(node);
    undo_row.release();
  } catch (const std::bad_alloc &) {
    ib::error() << "Rapid: could not add journal entry for row " << row_id << " txn " << txn_id;
    return false;
  }

  // txn_id 0 has no creator horizon in a ReadView, so it is recorded as the
  // highest possible id: that keeps all_entries_visible_to() on the per-row
  // path for journals that hold transaction-independent versions.
  const Transaction::ID raised = (txn_id == 0) ? Transaction::MAX_ID : txn_id;
  Transaction::ID seen = shard.max_entry_txn_id.load(std::memory_order_relaxed);
  while (seen < raised && !shard.max_entry_txn_id.compare_exchange_weak(seen, raised, std::memory_order_release)) {
  }

  uint64_t newest_scn = shard.max_entry_scn.load(std::memory_order_relaxed);
  while (newest_scn < entry_scn &&
         !shard.max_entry_scn.compare_exchange_weak(newest_scn, entry_scn, std::memory_order_release)) {
  }

  // Only this chunk now has a delta the reader may have to resolve per row.
  const size_t chunk = static_cast<size_t>(row_id) / SHANNON_BATCH_NUM;
  if (chunk < m_chunk_max_writer.size()) {
    uint64_t seen_writer = m_chunk_max_writer[chunk].load(std::memory_order_relaxed);
    while (seen_writer < raised &&
           !m_chunk_max_writer[chunk].compare_exchange_weak(seen_writer, raised, std::memory_order_release)) {
    }
  }

  m_entry_count.fetch_add(1);
  return true;
}

bool TransactionJournal::all_entries_visible_to(Transaction *reader_trx) const {
  if (m_entry_count.load(std::memory_order_acquire) == 0) return true;
  if (!is_all_committed()) return false;

  // A writer id below the ReadView low-water mark was already committed when
  // the snapshot was taken, so every entry creator is visible. Without an
  // active ReadView there is no creator horizon and the caller must stay on
  // the per-row path.
  ::ReadView *view = (reader_trx != nullptr && reader_trx->has_snapshot()) ? reader_trx->get_snapshot() : nullptr;
  if (view == nullptr) return false;

  for (size_t i = 0; i < NUM_JOURNAL_SHARDS; ++i) {
    const Transaction::ID writer = m_shards[i].max_entry_txn_id.load(std::memory_order_acquire);
    if (writer != 0 && !view->sees(static_cast<trx_id_t>(writer))) return false;
  }
  return true;
}

bool TransactionJournal::has_transaction(Transaction::ID txn_id) const {
  // Probe the per-shard counters before taking any lock: most IMCUs of a table
  // are untouched by any given source transaction, so this is a short scan of
  // atomics rather than 32 exclusive locks. A non-zero count only means some
  // transaction is in flight in that shard; the shared lock then decides
  // whether it is ours.
  for (size_t i = 0; i < NUM_JOURNAL_SHARDS; ++i) {
    if (m_shards[i].txn_entry_count.load(std::memory_order_acquire) == 0) continue;
    std::shared_lock lock(m_shards[i].mutex);
    if (m_shards[i].txn_entries.contains(txn_id)) return true;
  }
  return false;
}

bool TransactionJournal::has_insert_entries(Transaction::ID txn_id) const {
  // Same cheap pre-filter as has_transaction(): scan the shard counters before
  // taking any lock.
  for (size_t i = 0; i < NUM_JOURNAL_SHARDS; ++i) {
    if (m_shards[i].txn_entry_count.load(std::memory_order_acquire) == 0) continue;

    std::shared_lock lock(m_shards[i].mutex);
    auto it = m_shards[i].txn_entries.find(txn_id);
    if (it == m_shards[i].txn_entries.end()) continue;
    for (const Entry *entry : it->second) {
      if (entry && static_cast<OPER_TYPE>(entry->operation) == OPER_TYPE::OPER_INSERT) return true;
    }
  }
  return false;
}

void TransactionJournal::commit_transaction(Transaction::ID txn_id, uint64_t commit_scn) {
  // A transaction may have entries in multiple shards.
  for (size_t i = 0; i < NUM_JOURNAL_SHARDS; ++i) {
    // Skip shards that hold no in-flight transaction at all without taking
    // their lock. Entries for txn_id were added by this same thread before it
    // got here, so a zero count cannot be hiding work of ours.
    if (m_shards[i].txn_entry_count.load(std::memory_order_acquire) == 0) continue;

    std::unique_lock lock(m_shards[i].mutex);
    auto it = m_shards[i].txn_entries.find(txn_id);
    if (it == m_shards[i].txn_entries.end()) continue;

    for (Entry *entry : it->second) {
      if (!entry) continue;

      entry->scn = commit_scn;
      entry->status = COMMITTED;
    }

    const size_t committed = it->second.size();
    m_active_txn_total.fetch_sub(1, std::memory_order_release);

    m_shards[i].txn_entries.erase(it);
    m_shards[i].txn_entry_count.store(m_shards[i].txn_entries.size(), std::memory_order_release);
    // Entries created before their SCN was known (ACTIVE) only learn it here.
    uint64_t newest_scn = m_shards[i].max_entry_scn.load(std::memory_order_relaxed);
    while (newest_scn < commit_scn &&
           !m_shards[i].max_entry_scn.compare_exchange_weak(newest_scn, commit_scn, std::memory_order_release)) {
    }
    m_uncommitted_count.fetch_sub(committed, std::memory_order_release);
  }
}

size_t TransactionJournal::abort_transaction(Transaction::ID txn_id, ShannonBase::bit_array_t *del_mask) {
  size_t tombstones_created{0};
  for (size_t i = 0; i < NUM_JOURNAL_SHARDS; ++i) {
    if (m_shards[i].txn_entry_count.load(std::memory_order_acquire) == 0) continue;

    std::unique_lock lock(m_shards[i].mutex);
    auto it = m_shards[i].txn_entries.find(txn_id);
    if (it == m_shards[i].txn_entries.end()) continue;

    for (auto entry_it = it->second.rbegin(); entry_it != it->second.rend(); ++entry_it) {
      Entry *entry = *entry_it;
      if (!entry) continue;

      entry->status = ABORTED;

      //   - ABORTED INSERT: row was written to CUs but should not be
      //     visible → SET the delete bit.
      //   - ABORTED DELETE: row was marked deleted but the delete
      //     didn't actually happen → CLEAR the delete bit.
      if (del_mask) {
        if (static_cast<ShannonBase::OPER_TYPE>(entry->operation) == ShannonBase::OPER_TYPE::OPER_INSERT) {
          // Count only 0->1 transitions: the caller folds this into the IMCU's
          // tombstone counter, which must stay consistent with del_mask.
          if (!ShannonBase::Utils::Util::bit_array_get(del_mask, entry->row_id)) ++tombstones_created;
          ShannonBase::Utils::Util::bit_array_set(del_mask, entry->row_id);
        } else if (static_cast<ShannonBase::OPER_TYPE>(entry->operation) == ShannonBase::OPER_TYPE::OPER_DELETE) {
          ShannonBase::Utils::Util::bit_array_reset(del_mask, entry->row_id);
        }
      }
    }

    m_active_txn_total.fetch_sub(1, std::memory_order_release);

    m_shards[i].txn_entries.erase(it);
    m_shards[i].txn_entry_count.store(m_shards[i].txn_entries.size(), std::memory_order_release);
  }
  return tombstones_created;
}

bool TransactionJournal::is_row_visible(row_id_t row_id, Transaction::ID reader_txn_id, uint64_t reader_scn,
                                        bool no_journal_visible, Transaction *reader_trx,
                                        const char *table_name) const {
  if (m_entry_count.load(std::memory_order_acquire) == 0) return no_journal_visible;

  auto &shard = m_shards[shard_of(row_id)];
  std::shared_lock lock(shard.mutex);
  auto it = shard.entries.find(row_id);
  if (it == shard.entries.end()) return no_journal_visible;

  // LOAD rows have a physical base image. An INSERT at the tail means
  // the row did not exist before this chain, even if that INSERT aborted.
  bool base_row_exists{true};
  for (const Entry *entry = it->second.get(); entry; entry = entry->prev) {
    const auto operation = static_cast<OPER_TYPE>(entry->operation);
    if (!entry->prev && operation == OPER_TYPE::OPER_INSERT) base_row_exists = false;
    if (entry->status == ABORTED) continue;
    if (!Transaction::is_version_visible(reader_trx, reader_txn_id, reader_scn, entry->txn_id, entry->scn,
                                         entry->status == COMMITTED, table_name))
      continue;

    switch (operation) {
      case OPER_TYPE::OPER_INSERT:
      case OPER_TYPE::OPER_UPDATE:
        return true;
      case OPER_TYPE::OPER_DELETE:
        return false;
      default:
        break;
    }
  }
  return base_row_exists;
}

ShannonBase::OPER_TYPE TransactionJournal::get_row_state_at_scn(
    row_id_t row_id, uint64_t target_scn, std::bitset<SHANNON_MAX_COLUMNS> *modified_columns) const {
  auto &shard = m_shards[shard_of(row_id)];
  std::shared_lock lock(shard.mutex);
  auto it = shard.entries.find(row_id);
  if (it == shard.entries.end()) return ShannonBase::OPER_TYPE::OPER_NONE;

  Entry *entry = it->second.get();
  while (entry != nullptr) {
    if (entry->status == COMMITTED && entry->scn <= target_scn) {
      if (modified_columns &&
          static_cast<ShannonBase::OPER_TYPE>(entry->operation) == ShannonBase::OPER_TYPE::OPER_UPDATE) {
        *modified_columns = entry->modified_columns;
      }
      return static_cast<ShannonBase::OPER_TYPE>(entry->operation);
    }
    entry = entry->prev;
  }
  return ShannonBase::OPER_TYPE::OPER_NONE;
}

size_t TransactionJournal::purge(uint64_t min_active_scn, size_t limit, uint64_t source_trx_limit) {
  size_t purged{0};
  for (size_t s = 0; s < NUM_JOURNAL_SHARDS && purged < limit; ++s) {
    std::unique_lock lock(m_shards[s].mutex);
    auto &shard = m_shards[s];
    size_t aborted_removed{0};
    for (auto it = shard.entries.begin(); it != shard.entries.end() && purged < limit;) {
      Entry *const original_head = it->second.get();
      Entry *head = original_head;
      Entry *current = head;
      Entry *prev_kept{nullptr};
      bool found_floor{false};

      while (current != nullptr) {
        if (purged < limit && current->status == ABORTED) {
          ++aborted_removed;
          Entry *to_delete = current;
          current = current->prev;
          if (prev_kept)
            prev_kept->prev = current;
          else
            head = current;
          to_delete->prev = nullptr;
          delete to_delete;
          purged++;
          m_entry_count.fetch_sub(1);
          continue;
        }

        const bool visible_to_all =
            current->status == COMMITTED && (current->txn_id == 0 || current->txn_id < source_trx_limit);
        const bool below_floor = visible_to_all && current->scn < min_active_scn;
        if (purged < limit && below_floor && found_floor) {
          // found_floor implies prev_kept != nullptr: it is only set on an
          // entry this loop kept.
          Entry *to_delete = current;
          current = current->prev;
          prev_kept->prev = current;
          to_delete->prev = nullptr;
          delete to_delete;
          purged++;
          m_entry_count.fetch_sub(1);
          continue;
        }

        if (visible_to_all && current->scn <= min_active_scn) found_floor = true;
        prev_kept = current;
        current = current->prev;
      }

      if (head != original_head) {
        it->second.release();
        it->second.reset(head);
      }

      if (head == nullptr ||
          (purged < limit && head->prev == nullptr && head->status == COMMITTED && head->scn < min_active_scn &&
           (head->txn_id == 0 || head->txn_id < source_trx_limit) &&
           (static_cast<ShannonBase::OPER_TYPE>(head->operation) == ShannonBase::OPER_TYPE::OPER_INSERT ||
            static_cast<ShannonBase::OPER_TYPE>(head->operation) == ShannonBase::OPER_TYPE::OPER_DELETE))) {
        if (head) {
          ++purged;
          m_entry_count.fetch_sub(1);
        }
        it = shard.entries.erase(it);
      } else {
        ++it;
      }
    }

    if (aborted_removed) m_uncommitted_count.fetch_sub(aborted_removed, std::memory_order_release);
  }
  return purged;
}

size_t TransactionJournal::purge_aborted() {
  size_t purged{0};
  for (size_t s = 0; s < NUM_JOURNAL_SHARDS; ++s) {
    std::unique_lock lock(m_shards[s].mutex);
    auto &shard = m_shards[s];
    for (auto it = shard.entries.begin(); it != shard.entries.end();) {
      Entry *head = it->second.get();
      if (head->status == ABORTED && head->prev == nullptr) {
        it = shard.entries.erase(it);
        purged++;
        m_entry_count.fetch_sub(1);
        m_uncommitted_count.fetch_sub(1, std::memory_order_release);
      } else {
        ++it;
      }
    }
  }
  return purged;
}

void TransactionJournal::dump(std::ostream &out) const {
  out << "Transaction Journal: " << m_entry_count.load() << " entries\n";
  for (size_t s = 0; s < NUM_JOURNAL_SHARDS; ++s) {
    std::shared_lock lock(m_shards[s].mutex);
    for (const auto &[row_id, entry] : m_shards[s].entries) {
      Entry *current = entry.get();
      out << "  Row " << row_id << ": ";
      while (current != nullptr) {
        out << "[txn=" << current->txn_id << " scn=" << current->scn << " op=" << static_cast<int>(current->operation)
            << " status=" << static_cast<int>(current->status) << "] -> ";
        current = current->prev;
      }
      out << "NULL\n";
    }
  }
}
}  // namespace ShannonBase
