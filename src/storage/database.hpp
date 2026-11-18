// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#pragma once

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "json/json.hpp"
#include "model/record.hpp"
#include "storage/table.hpp"
#include "storage/wal.hpp"

namespace tcrm::storage {

/// JSON encoding of records that keeps value kinds: dates are {"$d": days},
/// date-times {"$t": ms}; everything else is plain JSON.
json::Value record_to_json(const Record& r);
Record record_from_json(const json::Value& v);
json::Value value_to_storage(const FieldValue& v);
FieldValue value_from_storage(const json::Value& v);

/// The persistent state of one org: record tables plus named metadata
/// documents (schema, users, settings, ...). Every change is appended to a
/// write-ahead log; snapshot() folds the log into a snapshot file.
///
/// Not thread-safe. The owning Org serializes access.
class Database {
public:
    /// `dir` empty means purely in memory (tests, the admin CLI's dry runs).
    explicit Database(std::string dir = {});
    ~Database();

    /// Loads the snapshot and replays the log.
    bool open(std::string* error);
    void close();

    bool persistent() const { return !dir_.empty(); }

    /// Whether each logged change is forced to disk before it returns (see
    /// Wal::set_sync). On by default.
    void set_sync_writes(bool on) { wal_.set_sync(on); }
    const Wal& wal() const { return wal_; }
    const std::string& dir() const { return dir_; }

    Table& table(const std::string& object);
    const Table* find_table(const std::string& object) const;
    std::vector<std::string> table_names() const;

    /// Logged mutations.
    void put(const Record& r);
    void erase(const std::string& object, const std::string& id);
    void put_meta(const std::string& key, const json::Value& value);
    void erase_meta(const std::string& key);

    const json::Value* meta(const std::string& key) const;

    /// Writes a snapshot of everything and empties the log. Not during a
    /// transaction.
    bool snapshot(std::string* error);

    /// Transactions (one at a time). Until commit(), every change records
    /// a before-image; rollback() restores them. In the log, the changes sit
    /// between begin and commit/abort markers and replay applies them only
    /// after a commit marker, so a crash mid-transaction loses the whole
    /// transaction rather than part of it. The markers are written lazily: a
    /// transaction that changes nothing leaves nothing in the log. The caller
    /// serializes access, as for everything else here (OrgTransaction holds
    /// the org lock).
    void begin();
    void commit();
    void rollback();
    bool in_transaction() const { return txn_; }
    /// Whether metadata (configuration) changed since begin().
    bool config_changed_in_transaction() const { return !config_changed_since(0).empty(); }

    /// Savepoints inside a transaction: savepoint() marks the current
    /// position and rollback_to() undoes every change made after it, leaving
    /// the earlier ones (and the transaction) in place. The undone changes
    /// are already in the log, so rollback_to() logs the restoring changes
    /// after them; replay of the committed transaction ends in the same state.
    size_t savepoint() const { return undo_.size(); }
    void rollback_to(size_t savepoint);
    /// The metadata keys changed after `savepoint`.
    std::set<std::string> config_changed_since(size_t savepoint) const;

    uint64_t log_entries() const { return wal_.entries(); }
    /// Roughly how much record data is stored. Kept up to date on every put
    /// and erase, so it's cheap enough to check on every write.
    uint64_t approximate_bytes() const { return bytes_; }

private:
    void apply(const json::Value& entry);
    /// Change a table and the byte count together (everything goes through these).
    void store(Record r);
    void remove(const std::string& object, const std::string& id);
    static uint64_t record_bytes(const Record& r);
    /// apply(), reporting an entry that doesn't have the expected shape
    /// instead of throwing.
    bool apply_checked(const json::Value& entry, std::string* error);
    std::string snapshot_path() const;
    std::string wal_path() const;

    std::string dir_;
    std::map<std::string, Table> tables_;
    std::map<std::string, json::Value> meta_;
    Wal wal_;
    bool replaying_ = false;
    uint64_t bytes_ = 0;

    void remember_record(const std::string& object, const std::string& id);
    void remember_meta(const std::string& key);
    /// Writes the begin marker before the transaction's first logged change.
    void log_begin_if_needed();
    void log_marker(const char* state, bool force_to_disk);
    /// Appends a change to the log (inside a transaction, after its begin
    /// marker and without forcing it to disk).
    void log_entry(const json::Value& e);
    /// Restores undo_ entries after `savepoint`, newest first. With
    /// `log_changes`, also logs each restoring change.
    void undo_to(size_t savepoint, bool log_changes);
    bool txn_ = false;
    bool txn_logged_ = false;  // the begin marker has been written
    /// Before-images, oldest first: one per change made in the transaction.
    struct Undo {
        bool is_meta = false;
        std::string object;  // record changes
        std::string id;      // record id, or the metadata key
        std::optional<Record> record;
        std::optional<json::Value> meta;
    };
    std::vector<Undo> undo_;
};

}  // namespace tcrm::storage
