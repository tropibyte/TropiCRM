// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "storage/database.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "util/log.hpp"
#include "util/time.hpp"

namespace fs = std::filesystem;

namespace tcrm::storage {
namespace {

/// Forces a file's written data to stable storage.
bool sync_file(std::FILE* f) {
    if (std::fflush(f) != 0) return false;
#ifdef _WIN32
    return _commit(_fileno(f)) == 0;
#else
    return fsync(fileno(f)) == 0;
#endif
}

/// Makes a rename within `dir` durable (POSIX; Windows has no equivalent).
void sync_directory(const std::string& dir) {
#ifndef _WIN32
    const int fd = ::open(dir.c_str(), O_RDONLY);
    if (fd >= 0) {
        fsync(fd);
        ::close(fd);
    }
#else
    (void)dir;
#endif
}

}  // namespace

json::Value value_to_storage(const FieldValue& v) {
    switch (v.kind()) {
        case ValueKind::Null: return json::Value();
        case ValueKind::Bool: return json::Value(v.as_bool());
        case ValueKind::Int: return json::Value(v.as_int());
        case ValueKind::Double: return json::Value(v.as_double());
        case ValueKind::String: return json::Value(v.as_string());
        case ValueKind::Date: {
            json::Value o = json::Value::object();
            o.set("$d", v.as_date());
            return o;
        }
        case ValueKind::DateTime: {
            json::Value o = json::Value::object();
            o.set("$t", v.as_datetime());
            return o;
        }
    }
    return json::Value();
}

FieldValue value_from_storage(const json::Value& v) {
    switch (v.type()) {
        case json::Value::Type::Null: return FieldValue::null();
        case json::Value::Type::Bool: return FieldValue::boolean(v.as_bool());
        case json::Value::Type::Number:
            return v.is_integer() ? FieldValue::integer(v.as_int()) : FieldValue::number(v.as_double());
        case json::Value::Type::String: return FieldValue::string(v.as_string());
        case json::Value::Type::Object:
            if (const json::Value* d = v.find("$d")) return FieldValue::date(d->as_int());
            if (const json::Value* t = v.find("$t")) return FieldValue::datetime(t->as_int());
            return FieldValue::null();
        case json::Value::Type::Array: return FieldValue::null();
    }
    return FieldValue::null();
}

json::Value record_to_json(const Record& r) {
    json::Value o = json::Value::object();
    o.set("id", r.id);
    o.set("object", r.object);
    o.set("version", static_cast<int64_t>(r.version));
    json::Value fields = json::Value::object();
    for (const auto& [name, value] : r.fields) {
        if (!value.is_null()) fields.set(name, value_to_storage(value));
    }
    o.set("fields", std::move(fields));
    return o;
}

Record record_from_json(const json::Value& v) {
    Record r;
    r.id = v.get_string("id");
    r.object = v.get_string("object");
    r.version = static_cast<uint64_t>(v.get_int("version", 0));
    const json::Value& fields = v.at("fields");
    if (fields.is_object()) {
        for (const auto& [name, value] : fields.as_object()) r.fields[name] = value_from_storage(value);
    }
    return r;
}

Database::Database(std::string dir) : dir_(std::move(dir)) {}

Database::~Database() {
    close();
}

std::string Database::snapshot_path() const {
    return (fs::path(dir_) / "snapshot.jsonl").string();
}

std::string Database::wal_path() const {
    return (fs::path(dir_) / "wal.log").string();
}

bool Database::open(std::string* error) {
    if (!persistent()) return true;
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (ec) {
        if (error) *error = "cannot create " + dir_ + ": " + ec.message();
        return false;
    }
    // Left behind if a snapshot was interrupted; the real snapshot and the
    // log are still complete without it.
    fs::remove(snapshot_path() + ".tmp", ec);
    replaying_ = true;
    if (fs::exists(snapshot_path())) {
        // A damaged entry loses that entry, not the org: it used to fail the
        // whole open, and the registry then skipped every record and user.
        std::ifstream in(snapshot_path(), std::ios::binary);
        std::string line;
        size_t n = 0;
        size_t bad = 0;
        std::string first_error;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            json::Value entry;
            std::string perr;
            if (!json::try_parse(line, &entry, &perr) || !apply_checked(entry, &perr)) {
                if (bad++ == 0) first_error = perr;
                continue;
            }
            ++n;
        }
        in.close();
        if (bad > 0) {
            // Keep the original for inspection; the next snapshot replaces it.
            const std::string copy = snapshot_path() + ".corrupt-" + std::to_string(timeutil::now_ms());
            fs::copy_file(snapshot_path(), copy, fs::copy_options::overwrite_existing, ec);
            log::error("storage", dir_, ": skipped ", bad, " damaged snapshot entries (first: ", first_error,
                       "); original kept as ", copy);
        }
        log::debug("storage", dir_, ": loaded ", n, " snapshot entries");
    }
    Wal::ReplayStats stats;
    size_t bad_log_entries = 0;
    auto apply_one = [this, &bad_log_entries](const json::Value& e) {
        std::string perr;
        if (!apply_checked(e, &perr) && bad_log_entries++ == 0) {
            log::error("storage", dir_, ": skipping a damaged log entry: ", perr);
        }
    };
    // Entries between a transaction's begin and commit markers apply only
    // once the commit is seen; an abort, or a log that ends first (a crash
    // mid-transaction), discards them.
    std::vector<json::Value> pending;
    bool in_transaction = false;
    auto replay_one = [&](const json::Value& e) {
        if (e.get_string("op") == "txn") {
            const std::string state = e.get_string("state");
            if (state == "commit" && in_transaction) {
                for (const json::Value& p : pending) apply_one(p);
            }
            pending.clear();
            in_transaction = state == "begin";
            return;
        }
        if (in_transaction) {
            pending.push_back(e);
        } else {
            apply_one(e);
        }
    };
    if (!Wal::replay(wal_path(), replay_one, &stats, error)) {
        replaying_ = false;
        return false;
    }
    replaying_ = false;
    if (in_transaction) {
        log::warn("storage", dir_, ": discarded ", pending.size(), " changes of a transaction that never committed");
    }
    if (stats.applied > 0 || stats.skipped > 0) {
        log::info("storage", dir_, ": replayed ", stats.applied, " log entries (", stats.skipped, " skipped)");
    }
    if (!wal_.open(wal_path(), error)) return false;
    if (wal_.sync()) {
        // Make the log file (and, for a new org, its directory) durable too:
        // fsync on a file doesn't cover the directory entry that names it.
        sync_directory(dir_);
        sync_directory(fs::path(dir_).parent_path().string());
    }
    return true;
}

void Database::close() {
    wal_.close();
}

Table& Database::table(const std::string& object) {
    auto it = tables_.find(object);
    if (it == tables_.end()) it = tables_.emplace(object, Table(object)).first;
    return it->second;
}

const Table* Database::find_table(const std::string& object) const {
    auto it = tables_.find(object);
    return it == tables_.end() ? nullptr : &it->second;
}

std::vector<std::string> Database::table_names() const {
    std::vector<std::string> out;
    for (const auto& [name, t] : tables_) out.push_back(name);
    return out;
}

// ---- transactions ---------------------------------------------------------

void Database::begin() {
    if (txn_) throw std::logic_error("a transaction is already open");
    txn_ = true;
    txn_logged_ = false;
    undo_.clear();
}

void Database::commit() {
    if (!txn_) return;
    // Forces everything logged since begin to disk. Nothing logged, nothing
    // to commit.
    if (txn_logged_) log_marker("commit", true);
    txn_ = false;
    txn_logged_ = false;
    undo_.clear();
}

void Database::rollback() {
    if (!txn_) return;
    // Straight to the tables and metadata: nothing is logged, because replay
    // discards the transaction's entries once it sees the abort marker (or,
    // if a crash loses the marker, when the log ends or the next transaction
    // begins; so the marker needn't be forced to disk).
    undo_to(0, false);
    if (txn_logged_) log_marker("abort", false);
    txn_ = false;
    txn_logged_ = false;
    undo_.clear();
}

void Database::rollback_to(size_t savepoint) {
    if (!txn_ || savepoint >= undo_.size()) return;
    undo_to(savepoint, true);
}

std::set<std::string> Database::config_changed_since(size_t savepoint) const {
    std::set<std::string> keys;
    for (size_t i = savepoint; i < undo_.size(); ++i) {
        if (undo_[i].is_meta) keys.insert(undo_[i].id);
    }
    return keys;
}

void Database::undo_to(size_t savepoint, bool log_changes) {
    while (undo_.size() > savepoint) {
        Undo u = std::move(undo_.back());
        undo_.pop_back();
        json::Value e = json::Value::object();
        if (u.is_meta) {
            if (u.meta) {
                e.set("op", "meta");
                e.set("key", u.id);
                e.set("value", *u.meta);
                meta_[u.id] = std::move(*u.meta);
            } else {
                e.set("op", "unmeta");
                e.set("key", u.id);
                meta_.erase(u.id);
            }
        } else if (u.record) {
            e.set("op", "put");
            e.set("record", record_to_json(*u.record));
            store(std::move(*u.record));
        } else {
            e.set("op", "erase");
            e.set("object", u.object);
            e.set("id", u.id);
            remove(u.object, u.id);
        }
        if (log_changes) log_entry(e);
    }
}

void Database::remember_record(const std::string& object, const std::string& id) {
    if (!txn_) return;
    Undo u;
    u.object = object;
    u.id = id;
    if (const Table* t = find_table(object)) {
        if (const Record* r = t->get(id)) u.record = *r;
    }
    undo_.push_back(std::move(u));
}

void Database::remember_meta(const std::string& key) {
    if (!txn_) return;
    Undo u;
    u.is_meta = true;
    u.id = key;
    if (const json::Value* v = meta(key)) u.meta = *v;
    undo_.push_back(std::move(u));
}

void Database::log_begin_if_needed() {
    if (!txn_ || txn_logged_) return;
    txn_logged_ = true;
    log_marker("begin", false);
}

void Database::log_marker(const char* state, bool force_to_disk) {
    if (!persistent() || replaying_) return;
    json::Value e = json::Value::object();
    e.set("op", "txn");
    e.set("state", state);
    if (!wal_.append(e, force_to_disk)) log::error("storage", dir_, ": log append failed");
}

void Database::log_entry(const json::Value& e) {
    if (!persistent() || replaying_) return;
    log_begin_if_needed();
    // Inside a transaction the commit marker forces everything to disk.
    if (!wal_.append(e, !txn_)) log::error("storage", dir_, ": log append failed");
}

bool Database::apply_checked(const json::Value& entry, std::string* error) {
    try {
        apply(entry);
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
}

void Database::apply(const json::Value& entry) {
    const std::string op = entry.get_string("op");
    if (op == "put") {
        store(record_from_json(entry.at("record")));
    } else if (op == "erase") {
        remove(entry.get_string("object"), entry.get_string("id"));
    } else if (op == "meta") {
        meta_[entry.get_string("key")] = entry.at("value");
    } else if (op == "unmeta") {
        meta_.erase(entry.get_string("key"));
    }
}

void Database::put(const Record& r) {
    remember_record(r.object, r.id);
    store(r);
    if (!persistent() || replaying_) return;
    json::Value e = json::Value::object();
    e.set("op", "put");
    e.set("record", record_to_json(r));
    log_entry(e);
}

void Database::erase(const std::string& object, const std::string& id) {
    remember_record(object, id);
    remove(object, id);
    if (!persistent() || replaying_) return;
    json::Value e = json::Value::object();
    e.set("op", "erase");
    e.set("object", object);
    e.set("id", id);
    log_entry(e);
}

void Database::put_meta(const std::string& key, const json::Value& value) {
    remember_meta(key);
    meta_[key] = value;
    if (!persistent() || replaying_) return;
    json::Value e = json::Value::object();
    e.set("op", "meta");
    e.set("key", key);
    e.set("value", value);
    log_entry(e);
}

void Database::erase_meta(const std::string& key) {
    remember_meta(key);
    meta_.erase(key);
    if (!persistent() || replaying_) return;
    json::Value e = json::Value::object();
    e.set("op", "unmeta");
    e.set("key", key);
    log_entry(e);
}

const json::Value* Database::meta(const std::string& key) const {
    auto it = meta_.find(key);
    return it == meta_.end() ? nullptr : &it->second;
}

bool Database::snapshot(std::string* error) {
    if (txn_) {
        if (error) *error = "can't snapshot during a transaction";
        return false;
    }
    if (!persistent()) return true;
    // Write the new snapshot beside the old one, make it durable, then
    // rename it into place and only then empty the log. A crash at any
    // point leaves either the old snapshot with the full log, or the new
    // snapshot with a log whose entries it already contains (replaying those
    // is harmless: each sets or deletes a whole value). Rewriting the file
    // in place lost everything but the log if it was cut short.
    const std::string tmp = snapshot_path() + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (f == nullptr) {
        if (error) *error = "cannot write " + tmp;
        return false;
    }
    bool ok = true;
    auto write = [&](const json::Value& e) {
        if (!ok) return;
        const std::string line = e.dump() + "\n";
        ok = std::fwrite(line.data(), 1, line.size(), f) == line.size();
    };
    for (const auto& [key, value] : meta_) {
        json::Value e = json::Value::object();
        e.set("op", "meta");
        e.set("key", key);
        e.set("value", value);
        write(e);
    }
    for (const auto& [name, t] : tables_) {
        for (const auto& [id, r] : t.rows()) {
            json::Value e = json::Value::object();
            e.set("op", "put");
            e.set("record", record_to_json(r));
            write(e);
        }
    }
    ok = sync_file(f) && ok;
    ok = std::fclose(f) == 0 && ok;
    std::error_code ec;
    if (!ok) {
        fs::remove(tmp, ec);
        if (error) *error = "short write to " + tmp;
        return false;
    }
    fs::rename(tmp, snapshot_path(), ec);
    if (ec) {
        fs::remove(tmp, ec);
        if (error) *error = "cannot replace " + snapshot_path() + ": " + ec.message();
        return false;
    }
    sync_directory(dir_);
    return wal_.reset(error);
}

uint64_t Database::record_bytes(const Record& r) {
    uint64_t total = 64;
    for (const auto& [fname, v] : r.fields) {
        total += fname.size() + 16;
        if (v.kind() == ValueKind::String) total += v.as_string().size();
    }
    return total;
}

void Database::store(Record r) {
    Table& t = table(r.object);
    if (const Record* old = t.get(r.id)) bytes_ -= record_bytes(*old);
    bytes_ += record_bytes(r);
    t.put(std::move(r));
}

void Database::remove(const std::string& object, const std::string& id) {
    auto it = tables_.find(object);
    if (it == tables_.end()) return;
    if (const Record* old = it->second.get(id)) bytes_ -= record_bytes(*old);
    it->second.erase(id);
}

}  // namespace tcrm::storage
