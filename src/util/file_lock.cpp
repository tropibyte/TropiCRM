// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "util/file_lock.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <string>

#include "util/strutil.hpp"

namespace tcrm {

#ifdef _WIN32

bool FileLock::acquire(const std::string& path, std::string* error) {
    release();
    // No sharing: a second open of the file fails while this handle exists.
    HANDLE h = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (error) {
            *error = code == ERROR_SHARING_VIOLATION ? path + " is locked by another process"
                                                     : "cannot open " + path + " (error " + std::to_string(code) + ")";
        }
        return false;
    }
    handle_ = h;
    return true;
}

void FileLock::release() {
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
}

bool FileLock::held() const {
    return handle_ != nullptr;
}

#else

bool FileLock::acquire(const std::string& path, std::string* error) {
    release();
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (error) *error = "cannot open " + path + ": " + str::errno_text(errno);
        return false;
    }
    // flock, not fcntl: fcntl locks belong to the process, so a second lock
    // from the same process would silently succeed.
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int e = errno;
        ::close(fd);
        if (error) {
            *error = e == EWOULDBLOCK ? path + " is locked by another process"
                                      : "cannot lock " + path + ": " + str::errno_text(e);
        }
        return false;
    }
    // Record who holds it, for whoever finds the file.
    const std::string pid = std::to_string(::getpid()) + "\n";
    if (::ftruncate(fd, 0) == 0) {
        const ssize_t written = ::write(fd, pid.data(), pid.size());
        (void)written;
    }
    fd_ = fd;
    return true;
}

void FileLock::release() {
    if (fd_ >= 0) {
        ::close(fd_);  // also releases the flock
        fd_ = -1;
    }
}

bool FileLock::held() const {
    return fd_ >= 0;
}

#endif

}  // namespace tcrm
