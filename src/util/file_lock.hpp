// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#pragma once

#include <string>

namespace tcrm {

/// An exclusive, advisory lock on a file, held until release() or
/// destruction. Used to keep two processes (say the server and
/// tropicrm-admin) from opening the same data directory: both would append
/// to and snapshot the same files. The operating system drops the lock if
/// the process dies, so a crash doesn't leave it stuck.
class FileLock {
public:
    FileLock() = default;
    ~FileLock() { release(); }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

    /// Creates `path` if needed and locks it without waiting. Returns false
    /// with a message if another process (or another FileLock) holds it.
    bool acquire(const std::string& path, std::string* error);
    void release();
    bool held() const;

private:
#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};

}  // namespace tcrm
