// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <vector>

#include "engine/org.hpp"

namespace tcrm::engine {

class RecordHooks;
class OrgTransaction;

/// The org lock, taken shared. Use these instead of locking Org::mutex()
/// directly: inside an OrgTransaction the transaction already holds its
/// org exclusively, and these then lock nothing, so the code that runs in a
/// transaction is the same code that runs outside one. Locking a different
/// org from inside a transaction is a lock-order violation and throws.
///
/// Locking an org this thread has already locked this way (outside a
/// transaction) would deadlock, so it throws std::logic_error instead.
class OrgReadLock {
public:
    explicit OrgReadLock(const Org& org);
    ~OrgReadLock();
    OrgReadLock(const OrgReadLock&) = delete;
    OrgReadLock& operator=(const OrgReadLock&) = delete;

private:
    std::shared_lock<std::shared_mutex> lock_;
    const Org* locked_ = nullptr;  // set when this took the lock
};

/// The org lock, taken exclusively (see OrgReadLock). Not a transaction:
/// changes made under it are kept even if the code then fails. Code that
/// makes more than one change should use AtomicScope instead.
class OrgWriteLock {
public:
    explicit OrgWriteLock(const Org& org);
    ~OrgWriteLock();
    OrgWriteLock(const OrgWriteLock&) = delete;
    OrgWriteLock& operator=(const OrgWriteLock&) = delete;

private:
    std::unique_lock<std::shared_mutex> lock_;
    const Org* locked_ = nullptr;
};

/// Makes a series of operations on one org all-or-nothing.
///
/// From construction until commit() or rollback() the transaction holds the
/// org's exclusive lock, so nothing else sees its intermediate state, and
/// it is the thread's current transaction (OrgReadLock/OrgWriteLock on the
/// org then lock nothing). Changes to the org's data go through
/// Database::begin/commit/rollback: a rollback restores every record and
/// configuration entry changed, and reloads the org's in-memory
/// configuration if any changed. Effects outside the org are handled with:
///  - hooks(): record events (search index, webhooks, email) are queued and
///    delivered only on commit;
///  - after_commit(): other actions to run only on commit (audit entries,
///    token revocations, email);
///  - undo_on_rollback(): undoes actions taken immediately (a username
///    reserved in the registry, an attachment body written to disk).
/// Destroying an uncommitted transaction rolls it back. Not nestable, but
/// savepoint()/rollback_to() undo part of one (AtomicScope uses them).
class OrgTransaction {
public:
    /// `hooks` receives the queued record events on commit (may be null).
    OrgTransaction(Org& org, RecordHooks* hooks);
    ~OrgTransaction();
    OrgTransaction(const OrgTransaction&) = delete;
    OrgTransaction& operator=(const OrgTransaction&) = delete;

    void commit();
    void rollback();

    /// The calling thread's transaction, if any.
    static OrgTransaction* current();

    Org& org() const { return org_; }
    /// Hooks that queue events until commit.
    RecordHooks* hooks() const;

    void defer(std::function<void()> fn);
    void add_undo(std::function<void()> fn);

    /// A position in the transaction: database changes, deferred actions
    /// (including queued record events) and undo actions so far.
    struct Savepoint {
        size_t changes = 0;
        size_t deferred = 0;
        size_t undos = 0;
    };
    Savepoint savepoint() const;
    /// Undoes what happened after `sp`: restores the database changes,
    /// drops the deferred actions (so their events are never delivered) and
    /// runs the undo actions. Earlier work stays in the transaction.
    void rollback_to(const Savepoint& sp);
    /// True while commit() runs the deferred actions.
    bool flushing() const { return flushing_; }

private:
    void finish();

    Org& org_;
    RecordHooks* real_hooks_;
    std::unique_ptr<RecordHooks> queued_hooks_;
    std::unique_lock<std::shared_mutex> lock_;
    std::vector<std::function<void()>> on_commit_;
    std::vector<std::function<void()>> undo_;
    bool done_ = false;
    bool flushing_ = false;
};

/// Makes a unit of work on one org all-or-nothing, whatever the caller is
/// doing. Outside a transaction it starts one (an OrgTransaction: the org's
/// exclusive lock, record events queued until commit). Inside a transaction
/// on the same org it marks a savepoint, so a failure undoes only this unit
/// and the caller may carry on (say, with the next record of a batch) --
/// while success leaves the changes to the enclosing transaction's fate.
/// Commit with commit(); destroying the scope uncommitted (an exception)
/// rolls back. While a transaction is delivering its events after commit,
/// a scope does nothing: the work runs as plain, already-locked changes.
///
/// Don't create one while holding an OrgWriteLock/OrgReadLock on the same
/// org outside a transaction (it would have to lock the org again); that
/// throws std::logic_error rather than deadlocking.
class AtomicScope {
public:
    /// `hooks` receives the record events if this scope starts the
    /// transaction (ignored inside one: its queue is used).
    AtomicScope(Org& org, RecordHooks* hooks);
    ~AtomicScope();
    AtomicScope(const AtomicScope&) = delete;
    AtomicScope& operator=(const AtomicScope&) = delete;

    void commit();
    void rollback();

private:
    std::optional<OrgTransaction> own_;
    OrgTransaction* outer_ = nullptr;
    OrgTransaction::Savepoint savepoint_;
    bool done_ = false;
};

/// A savepoint in the thread's current transaction, if there is one (else
/// it does nothing): rolled back on destruction unless release()d. For
/// building blocks (RecordService::create_locked...) that run under a lock
/// the caller took, and that may be inside a transaction or not.
class SavepointGuard {
public:
    SavepointGuard();
    ~SavepointGuard();
    SavepointGuard(const SavepointGuard&) = delete;
    SavepointGuard& operator=(const SavepointGuard&) = delete;
    void release() { txn_ = nullptr; }

private:
    OrgTransaction* txn_ = nullptr;
    OrgTransaction::Savepoint savepoint_;
};

/// Runs `fn` when the current transaction commits, or now if there is none.
void after_commit(std::function<void()> fn);

/// Runs `fn` if the current transaction rolls back; nothing outside one.
void undo_on_rollback(std::function<void()> fn);

}  // namespace tcrm::engine
