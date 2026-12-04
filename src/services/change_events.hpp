// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Change data capture: every committed create, update, delete and undelete
// of the objects an org selects becomes an event with a replay id that only
// grows. Integrations read the stream from the last id they processed, so
// they keep a copy in sync without polling every record, and resume after a
// restart or an outage without losing changes (within the retention).

#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "engine/record_service.hpp"
#include "json/json.hpp"
#include "storage/wal.hpp"

namespace tcrm::services {

struct ChangeEventSettings {
    size_t max_events = 10000;     // kept per org
    int64_t retention_hours = 72;  // older events are dropped
};

/// The objects whose changes an org captures (org metadata
/// "changeDataCapture"). Empty: capture is off.
std::vector<std::string> captured_entities(const engine::Org& org);
void set_captured_entities(engine::Org& org, const std::vector<std::string>& entities);

class ChangeEventService : public engine::RecordHooks {
public:
    explicit ChangeEventService(ChangeEventSettings settings = {}) : settings_(settings) {}
    ~ChangeEventService() override;

    void saved(engine::Org& org, const meta::ObjectDef& obj, const Record* before, const Record& after) override;
    void deleted(engine::Org& org, const meta::ObjectDef& obj, const Record& r) override;
    void undeleted(engine::Org& org, const meta::ObjectDef& obj, const Record& r) override;

    /// Loads an org's kept events from its data directory (startup).
    void load(const engine::Org& org);

    struct Page {
        std::vector<json::Value> events;
        uint64_t earliest = 0;  // oldest replay id kept (0: none)
        uint64_t latest = 0;    // newest replay id issued (0: none yet)
    };

    /// Events after replay id `after` (-1: from now on, so none; -2: from
    /// the oldest kept), at most `limit`, only of `entities` when given.
    /// With nothing new it waits up to `wait_ms` for an event. False when
    /// `after` is older than the oldest kept event: the caller has missed
    /// changes and must resynchronize.
    bool read(const std::string& org_id, int64_t after, size_t limit, const std::set<std::string>& entities,
              int wait_ms, Page* out);

    /// Wakes waiting readers (shutdown).
    void stop();

private:
    struct Stream {
        std::deque<json::Value> events;  // ascending replay ids
        uint64_t next_id = 1;
        std::string path;                // changes.log; empty in memory
        std::unique_ptr<storage::Wal> log;
        uint64_t logged = 0;             // entries in the file
    };

    void publish(engine::Org& org, const meta::ObjectDef& obj, const char* type, const Record& r,
                 const Record* before);
    Stream& stream_for(const engine::Org& org);  // mu_ held
    void trim(Stream& s, int64_t now_ms);         // mu_ held
    void compact(Stream& s);                      // mu_ held

    ChangeEventSettings settings_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::map<std::string, Stream> streams_;
    bool stopping_ = false;
};

}  // namespace tcrm::services
