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
#include "util/strutil.hpp"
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

/// Copies `src` to `dst` so that `dst` is either absent, the old file, or a
/// complete durable copy: through a temporary file, fsynced, then renamed.
bool copy_durably(const std::string& src, const std::string& dst, std::string* error) {
    const std::string tmp = dst + ".tmp";
    std::error_code ec;
    fs::copy_file(src, tmp, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        if (error) *error = "cannot copy " + src + " to " + tmp + ": " + ec.message();
        return false;
    }
    std::FILE* f = std::fopen(tmp.c_str(), "ab");
    const bool synced = f != nullptr && sync_file(f);
    if (f != nullptr) std::fclose(f);
    if (!synced) {
        fs::remove(tmp, ec);
        if (error) *error = "cannot sync " + tmp;
        return false;
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(tmp, ec);
        if (error) *error = "cannot rename " + tmp + ": " + ec.message();
        return false;
    }
    sync_directory(fs::path(dst).parent_path().string());
    return true;
}

std::string archive_name(uint64_t seq, const char* kind) {
    return str::zero_pad(static_cast<int64_t>(seq), 10) + kind;
}

/// The archive's files of one kind by number ("0000000003.base.jsonl" -> 3).
std::map<uint64_t, std::string> archived(const std::string& dir, std::string_view suffix) {
    std::map<uint64_t, std::string> out;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.size() != 10 + suffix.size() || !str::iends_with(name, suffix)) continue;
        int64_t seq = 0;
        if (!str::parse_int64(std::string_view(name).substr(0, 10), &seq) || seq < 0) continue;
        out[static_cast<uint64_t>(seq)] = entry.path().string();
    }
    return out;
}

/// A base's first line says when it was taken; older snapshots don't.
int64_t base_time(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::string line;
    if (!std::getline(in, line)) return 0;
    json::Value v;
    if (!json::try_parse(line, &v) || v.get_string("op") != "lsn") return 0;
    return v.get_int("ts");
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
    // Entries the snapshot already holds (it was written, then the server
    // stopped before emptying the log) are skipped by sequence number.
    const uint64_t snapshot_lsn = lsn_;
    auto replay_one = [&](const json::Value& e) {
        const int64_t entry_lsn = e.get_int("lsn", 0);
        if (entry_lsn > 0) {
            if (static_cast<uint64_t>(entry_lsn) <= snapshot_lsn) return;
            lsn_ = std::max(lsn_, static_cast<uint64_t>(entry_lsn));
        }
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
    // Every entry is numbered and timed: the number lets a replay skip what
    // a snapshot already holds, the time lets a restore stop at a moment.
    e.set("lsn", ++lsn_);
    e.set("ts", timeutil::now_ms());
    if (!wal_.append(e, force_to_disk)) log::error("storage", dir_, ": log append failed");
}

void Database::log_entry(json::Value e) {
    if (!persistent() || replaying_) return;
    log_begin_if_needed();
    e.set("lsn", ++lsn_);
    e.set("ts", timeutil::now_ms());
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
    if (op == "lsn") {
        lsn_ = static_cast<uint64_t>(std::max<int64_t>(0, entry.get_int("value")));
    } else if (op == "put") {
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

bool Database::write_state(std::FILE* f) const {
    bool ok = true;
    auto write = [&](const json::Value& e) {
        if (!ok) return;
        const std::string line = e.dump() + "\n";
        ok = std::fwrite(line.data(), 1, line.size(), f) == line.size();
    };
    // First: the log position and time this state corresponds to.
    json::Value head = json::Value::object();
    head.set("op", "lsn");
    head.set("value", lsn_);
    head.set("ts", timeutil::now_ms());
    write(head);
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
    return ok;
}

bool Database::archive_log(uint64_t* next_base, std::string* error) {
    std::error_code ec;
    fs::create_directories(archive_dir_, ec);
    if (ec) {
        if (error) *error = "cannot create archive " + archive_dir_ + ": " + ec.message();
        return false;
    }
    const std::map<uint64_t, std::string> bases = archived(archive_dir_, ".base.jsonl");
    uint64_t seq = 0;
    if (bases.empty()) {
        // Archiving starts here: the state the current log builds on (the
        // last snapshot, or nothing) is base 0.
        const std::string base0 = (fs::path(archive_dir_) / archive_name(0, ".base.jsonl")).string();
        if (fs::exists(snapshot_path())) {
            if (!copy_durably(snapshot_path(), base0, error)) return false;
        } else {
            std::FILE* f = std::fopen((base0 + ".tmp").c_str(), "wb");
            const std::string line = "{\"op\":\"lsn\",\"value\":0,\"ts\":0}\n";
            const bool ok = f != nullptr && std::fwrite(line.data(), 1, line.size(), f) == line.size() && sync_file(f);
            if (f != nullptr) std::fclose(f);
            fs::rename(base0 + ".tmp", base0, ec);
            if (!ok || ec) {
                if (error) *error = "cannot write " + base0;
                return false;
            }
        }
    } else {
        seq = bases.rbegin()->first;
    }
    // The log since base `seq`. After a crash between archiving and
    // emptying the log this rewrites the same segment with a longer log.
    if (fs::exists(wal_path())) {
        if (!copy_durably(wal_path(), (fs::path(archive_dir_) / archive_name(seq, ".wal.log")).string(), error)) {
            return false;
        }
    }
    *next_base = seq + 1;
    return true;
}

bool Database::archive_base(uint64_t seq, std::string* error) {
    return copy_durably(snapshot_path(), (fs::path(archive_dir_) / archive_name(seq, ".base.jsonl")).string(), error);
}

bool Database::snapshot(std::string* error) {
    if (txn_) {
        if (error) *error = "can't snapshot during a transaction";
        return false;
    }
    if (!persistent()) return true;
    // Nothing logged since the last snapshot: it's already current (and an
    // idle org's shutdown snapshot adds nothing to the archive).
    {
        std::error_code ec;
        if (fs::exists(snapshot_path(), ec) && fs::exists(wal_path(), ec) && fs::file_size(wal_path(), ec) == 0 && !ec) {
            return true;
        }
    }
    // Archive first: if that fails the log is kept, so nothing is lost to
    // the archive, and the next snapshot tries again.
    uint64_t next_base = 0;
    if (!archive_dir_.empty() && !archive_log(&next_base, error)) return false;
    // Write the new snapshot beside the old one, make it durable, then
    // rename it into place and only then empty the log. A crash at any
    // point leaves either the old snapshot with the full log, or the new
    // snapshot with a log whose entries it already contains (open() skips
    // those by sequence number). Rewriting the file in place lost
    // everything but the log if it was cut short.
    const std::string tmp = snapshot_path() + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (f == nullptr) {
        if (error) *error = "cannot write " + tmp;
        return false;
    }
    bool ok = write_state(f);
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
    if (!archive_dir_.empty() && !archive_base(next_base, error)) return false;
    return wal_.reset(error);
}

bool Database::write_to(const std::string& dir, std::string* error) const {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        if (error) *error = "cannot create " + dir + ": " + ec.message();
        return false;
    }
    const std::string path = (fs::path(dir) / "snapshot.jsonl").string();
    std::FILE* f = std::fopen((path + ".tmp").c_str(), "wb");
    if (f == nullptr) {
        if (error) *error = "cannot write " + path;
        return false;
    }
    bool ok = write_state(f);
    ok = sync_file(f) && ok;
    ok = std::fclose(f) == 0 && ok;
    fs::rename(path + ".tmp", path, ec);
    if (!ok || ec) {
        if (error) *error = "cannot write " + path;
        return false;
    }
    std::ofstream((fs::path(dir) / "wal.log").string(), std::ios::binary | std::ios::trunc);
    sync_directory(dir);
    return true;
}

bool Database::restore_point_in_time(const std::string& archive_dir, const std::string& live_dir, int64_t to_ms,
                                     RestoreInfo* info, std::string* error) {
    RestoreInfo local;
    const std::map<uint64_t, std::string> bases = archived(archive_dir, ".base.jsonl");
    // The newest base taken at or before the moment.
    const std::string* base_path = nullptr;
    for (const auto& [seq, path] : bases) {
        const int64_t taken = base_time(path);
        if (taken > to_ms) break;
        base_path = &path;
        local.base_seq = seq;
        local.base_time = taken;
    }
    if (base_path == nullptr) {
        if (error) {
            *error = bases.empty() ? "no archived base in " + archive_dir
                                   : "the archive starts after " + timeutil::format_datetime(to_ms);
        }
        return false;
    }
    replaying_ = true;
    {
        std::ifstream in(*base_path, std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            json::Value entry;
            std::string perr;
            if (!json::try_parse(line, &entry, &perr) || !apply_checked(entry, &perr)) {
                replaying_ = false;
                if (error) *error = "damaged base " + *base_path + ": " + perr;
                return false;
            }
        }
    }
    // Then the logs after it, in order, up to the first commit after the
    // moment. Entries a base or an earlier log already holds are skipped.
    std::vector<std::string> logs;
    for (const auto& [seq, path] : archived(archive_dir, ".wal.log")) {
        if (seq >= local.base_seq) logs.push_back(path);
    }
    if (!live_dir.empty() && fs::exists(fs::path(live_dir) / "wal.log")) {
        logs.push_back((fs::path(live_dir) / "wal.log").string());
        local.used_live_log = true;
    }
    uint64_t seen = lsn_;
    bool stopped = false;
    bool in_transaction = false;
    std::vector<json::Value> pending;
    std::string apply_error;
    auto apply_one = [&](const json::Value& e) {
        std::string perr;
        if (!apply_checked(e, &perr) && apply_error.empty()) apply_error = perr;
    };
    auto replay_one = [&](const json::Value& e) {
        if (stopped) return;
        const int64_t entry_lsn = e.get_int("lsn", 0);
        if (entry_lsn > 0) {
            if (static_cast<uint64_t>(entry_lsn) <= seen) return;
            seen = static_cast<uint64_t>(entry_lsn);
        }
        if (e.get_string("op") == "txn") {
            const std::string state = e.get_string("state");
            if (state == "commit" && in_transaction) {
                if (e.get_int("ts") > to_ms) {
                    stopped = true;
                    return;
                }
                for (const json::Value& p : pending) apply_one(p);
                ++local.transactions;
                local.last_change = std::max(local.last_change, e.get_int("ts"));
            }
            pending.clear();
            in_transaction = state == "begin";
            return;
        }
        if (in_transaction) {
            pending.push_back(e);
            return;
        }
        if (e.get_int("ts") > to_ms) {
            stopped = true;
            return;
        }
        apply_one(e);
        ++local.transactions;
        local.last_change = std::max(local.last_change, e.get_int("ts"));
    };
    for (const std::string& path : logs) {
        Wal::ReplayStats stats;
        if (!Wal::replay(path, replay_one, &stats, error)) {
            replaying_ = false;
            return false;
        }
        if (stopped) break;
    }
    replaying_ = false;
    lsn_ = seen;
    if (!apply_error.empty()) log::warn("storage", "restore skipped a damaged entry: ", apply_error);
    if (info) *info = local;
    return true;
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
