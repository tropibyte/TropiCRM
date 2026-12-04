// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "services/change_events.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>

#include "engine/org.hpp"
#include "meta/codec.hpp"
#include "util/log.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"

namespace fs = std::filesystem;

namespace tcrm::services {
namespace {

constexpr const char* kMetaKey = "changeDataCapture";

json::Value field_value(const meta::ObjectDef& obj, const std::string& name, const FieldValue& v) {
    const meta::FieldDef* f = obj.field(name);
    return f ? meta::value_to_json(*f, v) : json::Value(v.to_text());
}

bool internal_field(const std::string& name) {
    return !name.empty() && name.front() == '_';  // bookkeeping such as _DeleteBatch
}

}  // namespace

std::vector<std::string> captured_entities(const engine::Org& org) {
    std::vector<std::string> out;
    if (const json::Value* v = org.db.meta(kMetaKey); v && v->is_object()) {
        if (const json::Value* e = v->find("entities"); e && e->is_array()) {
            for (const json::Value& n : e->as_array()) {
                if (n.is_string()) out.push_back(n.as_string());
            }
        }
    }
    return out;
}

void set_captured_entities(engine::Org& org, const std::vector<std::string>& entities) {
    json::Value v = json::Value::object();
    json::Value list = json::Value::array();
    for (const std::string& e : entities) list.push_back(e);
    v.set("entities", std::move(list));
    org.db.put_meta(kMetaKey, v);
}

ChangeEventService::~ChangeEventService() {
    stop();
}

void ChangeEventService::stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopping_ = true;
    }
    cv_.notify_all();
}

ChangeEventService::Stream& ChangeEventService::stream_for(const engine::Org& org) {
    auto it = streams_.find(org.id());
    if (it != streams_.end()) return it->second;
    Stream& s = streams_[org.id()];
    if (org.db.persistent()) {
        s.path = (fs::path(org.db.dir()) / "changes.log").string();
        s.log = std::make_unique<storage::Wal>();
        s.log->set_sync(false);  // a crash may lose the last events, never the data
        std::string err;
        if (!s.log->open(s.path, &err)) {
            log::error("cdc", org.id(), ": ", err);
            s.log.reset();
        }
    }
    return s;
}

void ChangeEventService::load(const engine::Org& org) {
    if (!org.db.persistent()) return;
    const std::string path = (fs::path(org.db.dir()) / "changes.log").string();
    std::error_code ec;
    if (!fs::exists(path, ec)) return;  // never captured anything: opened on the first event
    std::deque<json::Value> events;
    uint64_t max_id = 0;
    uint64_t logged = 0;
    std::string err;
    storage::Wal::ReplayStats stats;
    storage::Wal::replay(
        path,
        [&](const json::Value& e) {
            ++logged;
            const auto id = static_cast<uint64_t>(std::max<int64_t>(0, e.get_int("replayId")));
            if (id <= max_id) return;
            max_id = id;
            events.push_back(e);
            if (events.size() > settings_.max_events) events.pop_front();
        },
        &stats, &err);
    std::lock_guard<std::mutex> lock(mu_);
    Stream& s = stream_for(org);
    s.events = std::move(events);
    s.next_id = max_id + 1;
    s.logged = logged;
    trim(s, timeutil::now_ms());
}

void ChangeEventService::trim(Stream& s, int64_t now_ms) {
    const int64_t cutoff = now_ms - settings_.retention_hours * timeutil::kMsPerHour;
    // The newest event always stays: it carries the replay id forward.
    while (s.events.size() > 1 &&
           (s.events.size() > settings_.max_events || s.events.front().get_int("commitTimestampMs") < cutoff)) {
        s.events.pop_front();
    }
    if (s.log && s.logged > 2 * settings_.max_events + 100) compact(s);
}

void ChangeEventService::compact(Stream& s) {
    // Rewrite the file with what's kept, then swap it in.
    const std::string tmp = s.path + ".tmp";
    {
        storage::Wal out;
        out.set_sync(false);
        std::error_code ec;
        fs::remove(tmp, ec);
        std::string err;
        if (!out.open(tmp, &err)) {
            log::error("cdc", "compaction failed: ", err);
            return;
        }
        for (const json::Value& e : s.events) out.append(e, false);
    }
    s.log->close();
    std::error_code ec;
    fs::rename(tmp, s.path, ec);
    std::string err;
    if (ec) log::error("cdc", "compaction failed: ", ec.message());
    if (!s.log->open(s.path, &err)) log::error("cdc", err);
    s.logged = ec ? s.logged : s.events.size();
}

void ChangeEventService::publish(engine::Org& org, const meta::ObjectDef& obj, const char* type, const Record& r,
                                 const Record* before) {
    const std::vector<std::string> entities = captured_entities(org);
    if (std::none_of(entities.begin(), entities.end(), [&](const std::string& e) { return str::iequals(e, obj.name); })) {
        return;
    }
    json::Value changed = json::Value::array();
    json::Value fields = json::Value::object();
    if (std::string(type) != "DELETE") {
        for (const auto& [name, value] : r.fields) {
            if (internal_field(name)) continue;
            if (before != nullptr) {
                if (before->get(name) == value) continue;
            } else if (value.is_null()) {
                continue;
            }
            changed.push_back(name);
            fields.set(name, field_value(obj, name, value));
        }
        if (before != nullptr) {
            // Fields that were cleared.
            for (const auto& [name, value] : before->fields) {
                if (internal_field(name) || value.is_null() || !r.get(name).is_null()) continue;
                changed.push_back(name);
                fields.set(name, json::Value());
            }
        }
        if (before != nullptr && changed.size() == 0) return;  // nothing changed
    }
    const int64_t now = timeutil::now_ms();
    json::Value e = json::Value::object();
    e.set("entityName", obj.name);
    e.set("changeType", type);
    e.set("recordId", r.id);
    e.set("changedFields", std::move(changed));
    e.set("fields", std::move(fields));
    e.set("commitTimestamp", timeutil::format_datetime(now));
    e.set("commitTimestampMs", now);
    e.set("commitUser", r.text(sysfield::kLastModifiedById));
    {
        std::lock_guard<std::mutex> lock(mu_);
        Stream& s = stream_for(org);
        e.set("replayId", s.next_id++);
        if (s.log && s.log->append(e, false)) ++s.logged;
        s.events.push_back(std::move(e));
        trim(s, now);
    }
    cv_.notify_all();
}

void ChangeEventService::saved(engine::Org& org, const meta::ObjectDef& obj, const Record* before, const Record& after) {
    publish(org, obj, before == nullptr ? "CREATE" : "UPDATE", after, before);
}

void ChangeEventService::deleted(engine::Org& org, const meta::ObjectDef& obj, const Record& r) {
    publish(org, obj, "DELETE", r, nullptr);
}

void ChangeEventService::undeleted(engine::Org& org, const meta::ObjectDef& obj, const Record& r) {
    publish(org, obj, "UNDELETE", r, nullptr);
}

bool ChangeEventService::read(const std::string& org_id, int64_t after, size_t limit,
                              const std::set<std::string>& entities, int wait_ms, Page* out) {
    std::unique_lock<std::mutex> lock(mu_);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, wait_ms));
    auto stream = [&]() -> const Stream* {
        auto it = streams_.find(org_id);
        return it == streams_.end() ? nullptr : &it->second;
    };
    const Stream* s = stream();
    const uint64_t latest_at_start = s ? s->next_id - 1 : 0;
    // -1 means "from now on".
    const uint64_t from = after == -1 ? latest_at_start : after == -2 ? 0 : static_cast<uint64_t>(std::max<int64_t>(0, after));
    for (;;) {
        s = stream();
        out->events.clear();
        out->earliest = s && !s->events.empty() ? static_cast<uint64_t>(s->events.front().get_int("replayId")) : 0;
        out->latest = s ? s->next_id - 1 : 0;
        // A gap (events dropped since), or an id this server never issued
        // (from before an in-memory server restarted).
        if (after >= 0 && ((out->earliest > 0 && from + 1 < out->earliest) || from > out->latest)) return false;
        if (s != nullptr) {
            for (const json::Value& e : s->events) {
                if (out->events.size() >= limit) break;
                if (static_cast<uint64_t>(e.get_int("replayId")) <= from) continue;
                if (!entities.empty() && entities.count(str::to_lower(e.get_string("entityName"))) == 0) continue;
                out->events.push_back(e);
            }
        }
        if (!out->events.empty() || wait_ms <= 0 || stopping_) return true;
        // Nothing new: wait for the next event in this org (or the deadline).
        const uint64_t seen = out->latest;
        if (!cv_.wait_until(lock, deadline, [&] {
                const Stream* now = stream();
                return stopping_ || (now != nullptr && now->next_id - 1 > seen);
            })) {
            return true;
        }
        if (stopping_) return true;
    }
}

}  // namespace tcrm::services
