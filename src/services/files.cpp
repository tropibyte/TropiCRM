// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "services/files.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

#include "model/errors.hpp"
#include "util/strutil.hpp"

namespace fs = std::filesystem;

namespace tcrm::services {

namespace {

/// A storage key is "<attachment id>/<sanitized name>". Anything that could
/// leave the org's files directory is refused, including keys written by
/// older versions whose sanitizer could be bypassed.
bool safe_key(const std::string& key) {
    if (key.empty() || key.find('\0') != std::string::npos) return false;
    const fs::path p(key);
    if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) return false;
    for (const fs::path& part : p) {
        if (part == ".." || part == ".") return false;
    }
    return key.find('\\') == std::string::npos;
}

}  // namespace

std::string FileStore::sanitize(const std::string& name) {
    // The result is used as a single path component, so it must not contain
    // a separator at all. (Stripping "../" instead is bypassable: "....//"
    // collapses to "../".)
    std::string out;
    for (char c : name) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
            c == '|' || static_cast<unsigned char>(c) < 0x20) {
            out += '_';
        } else {
            out += c;
        }
    }
    if (str::trim(out).empty() || out == "." || out == "..") out = "file";
    return out;
}

std::string FileStore::guess_content_type(const std::string& file_name) {
    const std::string n = str::to_lower(file_name);
    if (str::iends_with(n, ".pdf")) return "application/pdf";
    if (str::iends_with(n, ".png")) return "image/png";
    if (str::iends_with(n, ".jpg") || str::iends_with(n, ".jpeg")) return "image/jpeg";
    if (str::iends_with(n, ".gif")) return "image/gif";
    if (str::iends_with(n, ".txt")) return "text/plain";
    if (str::iends_with(n, ".csv")) return "text/csv";
    if (str::iends_with(n, ".json")) return "application/json";
    if (str::iends_with(n, ".docx")) return "application/vnd.openxmlformats-officedocument.wordprocessingml.document";
    if (str::iends_with(n, ".xlsx")) return "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet";
    return "application/octet-stream";
}

std::string FileStore::path_for(const std::string& org_id, const std::string& key) const {
    return (fs::path(root_) / "orgs" / org_id / "files" / key).string();
}

std::string FileStore::save(const std::string& org_id, const std::string& attachment_id, const std::string& file_name,
                            const std::string& bytes) {
    const std::string key = attachment_id + "/" + sanitize(file_name);
    if (!safe_key(key)) throw errors::bad_request("INVALID_FILE_NAME", "Invalid attachment file name");
    if (root_.empty()) {
        std::lock_guard<std::mutex> lock(mu_);
        memory_[org_id + "/" + key] = bytes;
        return key;
    }
    const fs::path path = path_for(org_id, key);
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) throw errors::internal("cannot create attachment directory: " + ec.message());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw errors::internal("cannot write attachment");
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out) throw errors::internal("short write storing attachment");
    return key;
}

bool FileStore::load(const std::string& org_id, const std::string& key, std::string* bytes) const {
    if (!safe_key(key)) return false;
    if (root_.empty()) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = memory_.find(org_id + "/" + key);
        if (it == memory_.end()) return false;
        *bytes = it->second;
        return true;
    }
    std::ifstream in(path_for(org_id, key), std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    *bytes = ss.str();
    return true;
}

void FileStore::remove(const std::string& org_id, const std::string& key) {
    if (!safe_key(key)) return;
    if (root_.empty()) {
        std::lock_guard<std::mutex> lock(mu_);
        memory_.erase(org_id + "/" + key);
        return;
    }
    std::error_code ec;
    fs::remove(path_for(org_id, key), ec);
}

}  // namespace tcrm::services
