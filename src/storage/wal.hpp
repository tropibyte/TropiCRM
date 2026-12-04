// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>

#include "json/json.hpp"

namespace tcrm::storage {

uint32_t crc32(std::string_view data);

/// An append-only log of JSON entries, one per line:
///   <crc32 hex> <length> <json>\n
class Wal {
public:
    Wal() = default;
    ~Wal() { close(); }
    Wal(const Wal&) = delete;
    Wal& operator=(const Wal&) = delete;

    bool open(const std::string& path, std::string* error);
    void close();
    bool is_open() const { return out_ != nullptr; }

    /// With sync on (the default), append() returns only once the entry is
    /// on stable storage, so acknowledged writes survive power loss, not
    /// just a crash of the process. Off trades that for throughput.
    void set_sync(bool on) { sync_ = on; }
    bool sync() const { return sync_; }
    /// How many times the log has been forced to disk.
    uint64_t syncs() const { return syncs_; }

    /// With `force_to_disk` false the entry is only flushed to the OS; a
    /// later forced append covers it (used inside transactions, where only
    /// the commit marker needs to reach the disk before returning).
    bool append(const json::Value& entry, bool force_to_disk = true);

    /// Empties the log after a snapshot has captured its contents.
    bool reset(std::string* error);

    uint64_t entries() const { return entries_; }

    struct ReplayStats {
        size_t applied = 0;
        size_t skipped = 0;
        bool truncated_tail = false;
    };

    /// Calls `fn` for every intact entry in order. A torn final line (a
    /// crash during append) is ignored.
    static bool replay(const std::string& path, const std::function<void(const json::Value&)>& fn, ReplayStats* stats,
                       std::string* error);

private:
    bool flush_to_disk();

    std::string path_;
    std::FILE* out_ = nullptr;
    uint64_t entries_ = 0;
    bool sync_ = true;
    uint64_t syncs_ = 0;
};

}  // namespace tcrm::storage
