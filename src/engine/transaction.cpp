// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "engine/transaction.hpp"

#include <cstddef>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>
#include <vector>

#include "engine/record_service.hpp"
#include "util/log.hpp"

namespace tcrm::engine {
namespace {

thread_local OrgTransaction* t_current = nullptr;

// Orgs this thread holds through an OrgReadLock/OrgWriteLock outside a
// transaction, to turn an attempt to lock one again (a self-deadlock: the
// org mutex isn't recursive) into an exception.
thread_local std::vector<const Org*> t_plain_locks;

void check_not_plain_locked(const Org& org) {
    for (const Org* o : t_plain_locks) {
        if (o == &org) throw std::logic_error("this thread already holds the org lock");
    }
}

void forget_plain_lock(const Org* org) {
    for (auto it = t_plain_locks.rbegin(); it != t_plain_locks.rend(); ++it) {
        if (*it == org) {
            t_plain_locks.erase(std::next(it).base());
            return;
        }
    }
}

/// True when the current transaction already holds `org`; throws if the
/// thread is in a transaction on a different org.
bool held_by_transaction(const Org& org) {
    if (t_current == nullptr) return false;
    if (&t_current->org() == &org) return true;
    // Holding one org exclusively while waiting for another could deadlock
    // against a transaction doing the reverse.
    throw std::logic_error("a transaction on one org can't lock another");
}

/// Record events queued during a transaction. Each keeps copies of the
/// records and the object's name (the schema may change before commit).
class QueuedHooks : public RecordHooks {
public:
    QueuedHooks(OrgTransaction& txn, RecordHooks* real) : txn_(txn), real_(real) {}

    // Each event is queued, or delivered at once once commit() is flushing.

    void saved(Org& org, const meta::ObjectDef& obj, const Record* before, const Record& after) override {
        if (real_ == nullptr) return;
        std::optional<Record> b;
        if (before != nullptr) b = *before;
        queue([real = real_, &org, name = obj.name, b, after] {
            if (const meta::ObjectDef* o = org.schema.object(name)) real->saved(org, *o, b ? &*b : nullptr, after);
        });
    }
    void deleted(Org& org, const meta::ObjectDef& obj, const Record& r) override {
        if (real_ == nullptr) return;
        queue([real = real_, &org, name = obj.name, r] {
            if (const meta::ObjectDef* o = org.schema.object(name)) real->deleted(org, *o, r);
        });
    }
    void undeleted(Org& org, const meta::ObjectDef& obj, const Record& r) override {
        if (real_ == nullptr) return;
        queue([real = real_, &org, name = obj.name, r] {
            if (const meta::ObjectDef* o = org.schema.object(name)) real->undeleted(org, *o, r);
        });
    }
    void webhook(Org& org, const std::string& webhook_id, const json::Value& payload) override {
        if (real_ == nullptr) return;
        queue([real = real_, &org, webhook_id, payload] { real->webhook(org, webhook_id, payload); });
    }
    void email(Org& org, const std::string& to_user_id, const std::string& subject, const std::string& body) override {
        if (real_ == nullptr) return;
        queue([real = real_, &org, to_user_id, subject, body] { real->email(org, to_user_id, subject, body); });
    }

private:
    void queue(std::function<void()> fn) {
        if (txn_.flushing()) {
            fn();
        } else {
            txn_.defer(std::move(fn));
        }
    }

    OrgTransaction& txn_;
    RecordHooks* real_;
};

}  // namespace

OrgReadLock::OrgReadLock(const Org& org) {
    if (held_by_transaction(org)) return;
    check_not_plain_locked(org);
    lock_ = std::shared_lock<std::shared_mutex>(org.mutex());
    t_plain_locks.push_back(&org);
    locked_ = &org;
}

OrgReadLock::~OrgReadLock() {
    if (locked_ != nullptr) forget_plain_lock(locked_);
}

OrgWriteLock::OrgWriteLock(const Org& org) {
    if (held_by_transaction(org)) return;
    check_not_plain_locked(org);
    lock_ = std::unique_lock<std::shared_mutex>(org.mutex());
    t_plain_locks.push_back(&org);
    locked_ = &org;
}

OrgWriteLock::~OrgWriteLock() {
    if (locked_ != nullptr) forget_plain_lock(locked_);
}

OrgTransaction::OrgTransaction(Org& org, RecordHooks* hooks) : org_(org), real_hooks_(hooks) {
    if (t_current != nullptr) throw std::logic_error("transactions can't be nested");
    check_not_plain_locked(org);
    queued_hooks_ = std::make_unique<QueuedHooks>(*this, real_hooks_);
    lock_ = std::unique_lock<std::shared_mutex>(org_.mutex());
    org_.db.begin();
    t_current = this;
}

OrgTransaction::~OrgTransaction() {
    if (!done_) rollback();
}

OrgTransaction* OrgTransaction::current() {
    return t_current;
}

RecordHooks* OrgTransaction::hooks() const {
    return queued_hooks_.get();
}

void OrgTransaction::defer(std::function<void()> fn) {
    on_commit_.push_back(std::move(fn));
}

void OrgTransaction::add_undo(std::function<void()> fn) {
    undo_.push_back(std::move(fn));
}

void OrgTransaction::commit() {
    if (done_) return;
    org_.db.commit();
    // Deferred actions run with the lock still held and the transaction
    // still current (so locking this org is a no-op); anything they defer
    // themselves runs at once.
    flushing_ = true;
    for (size_t i = 0; i < on_commit_.size(); ++i) {
        const std::function<void()> fn = std::move(on_commit_[i]);
        try {
            fn();
        } catch (const std::exception& e) {
            log::error("txn", org_.id(), ": action after commit failed: ", e.what());
        }
    }
    finish();
}

void OrgTransaction::rollback() {
    if (done_) return;
    // Only the parts of the configuration that changed are reloaded: a
    // record save changes the auto-number counters, and a full reload
    // touches every record in the org.
    const std::set<std::string> changed = org_.db.config_changed_since(0);
    org_.db.rollback();
    if (!changed.empty()) org_.reload_config(changed);
    t_current = nullptr;
    for (auto it = undo_.rbegin(); it != undo_.rend(); ++it) {
        try {
            (*it)();
        } catch (const std::exception& e) {
            log::error("txn", org_.id(), ": undo after rollback failed: ", e.what());
        }
    }
    finish();
}

void OrgTransaction::finish() {
    done_ = true;
    t_current = nullptr;
    on_commit_.clear();
    undo_.clear();
    if (lock_.owns_lock()) lock_.unlock();
}

OrgTransaction::Savepoint OrgTransaction::savepoint() const {
    Savepoint sp;
    sp.changes = org_.db.savepoint();
    sp.deferred = on_commit_.size();
    sp.undos = undo_.size();
    return sp;
}

void OrgTransaction::rollback_to(const Savepoint& sp) {
    if (done_ || flushing_) return;
    const std::set<std::string> changed = org_.db.config_changed_since(sp.changes);
    org_.db.rollback_to(sp.changes);
    if (!changed.empty()) org_.reload_config(changed);
    if (on_commit_.size() > sp.deferred) {
        on_commit_.erase(on_commit_.begin() + static_cast<std::ptrdiff_t>(sp.deferred), on_commit_.end());
    }
    while (undo_.size() > sp.undos) {
        const std::function<void()> fn = std::move(undo_.back());
        undo_.pop_back();
        try {
            fn();
        } catch (const std::exception& e) {
            log::error("txn", org_.id(), ": undo after rollback failed: ", e.what());
        }
    }
}

AtomicScope::AtomicScope(Org& org, RecordHooks* hooks) {
    OrgTransaction* cur = t_current;
    if (cur == nullptr) {
        own_.emplace(org, hooks);
        return;
    }
    if (&cur->org() != &org) throw std::logic_error("a transaction on one org can't lock another");
    if (cur->flushing()) {
        done_ = true;  // nothing to commit or undo
        return;
    }
    outer_ = cur;
    savepoint_ = cur->savepoint();
}

AtomicScope::~AtomicScope() {
    if (!done_) rollback();
}

void AtomicScope::commit() {
    if (done_) return;
    done_ = true;
    if (own_) own_->commit();
}

void AtomicScope::rollback() {
    if (done_) return;
    done_ = true;
    if (own_) {
        own_->rollback();
    } else if (outer_ != nullptr) {
        outer_->rollback_to(savepoint_);
    }
}

SavepointGuard::SavepointGuard() {
    if (t_current != nullptr && !t_current->flushing()) {
        txn_ = t_current;
        savepoint_ = txn_->savepoint();
    }
}

SavepointGuard::~SavepointGuard() {
    if (txn_ != nullptr) txn_->rollback_to(savepoint_);
}

void after_commit(std::function<void()> fn) {
    if (t_current != nullptr && !t_current->flushing()) {
        t_current->defer(std::move(fn));
    } else {
        fn();
    }
}

void undo_on_rollback(std::function<void()> fn) {
    if (t_current != nullptr && !t_current->flushing()) t_current->add_undo(std::move(fn));
}

}  // namespace tcrm::engine
