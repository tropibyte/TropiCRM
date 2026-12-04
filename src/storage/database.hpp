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

    /// With an archive directory, every snapshot first copies the log it is
    /// about to empty into the archive, followed by the new snapshot as a
    /// base: together they hold every committed change, so the org can be
    /// rebuilt as it was at any moment since archiving began
    /// (restore_point_in_time). Set before open().
    void set_archive_dir(std::string dir) { archive_dir_ = std::move(dir); }
    const std::string& archive_dir() const { return archive_dir_; }

    /// The log sequence number of the last change (every log entry carries
    /// one, and every snapshot the number it covers).
    uint64_t lsn() const { return lsn_; }

    struct RestoreInfo {
        uint64_t base_seq = 0;      // the archived base the restore started from
        int64_t base_time = 0;      // when that base was taken
        size_t transactions = 0;    // committed transactions (and single changes) replayed
        int64_t last_change = 0;    // commit time of the last one applied
        bool used_live_log = false;
    };

    /// Rebuilds, into this (empty, in-memory) database, the state as of
    /// `to_ms` from the archive in `archive_dir`, continuing with the live
    /// log in `live_dir` (the org's data directory; may be empty) for
    /// changes not archived yet. A transaction belongs to the moment it
    /// committed. False if no base is older than `to_ms`.
    bool restore_point_in_time(const std::string& archive_dir, const std::string& live_dir, int64_t to_ms,
                               RestoreInfo* info, std::string* error);

    /// Writes this database's state as a snapshot into `dir` (creating it),
    /// with an empty log beside it: a data directory for the org that the
    /// server can open.
    bool write_to(const std::string& dir, std::string* error) const;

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

    /// Writes every entry of the current state, as snapshot lines, to `f`.
    bool write_state(std::FILE* f) const;
    /// Copies the log into the archive and returns the base number the new
    /// snapshot will get (see snapshot()).
    bool archive_log(uint64_t* next_base, std::string* error);
    bool archive_base(uint64_t seq, std::string* error);

    std::string dir_;
    std::string archive_dir_;
    uint64_t lsn_ = 0;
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
    void log_entry(json::Value e);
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
