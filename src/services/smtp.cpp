// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "services/smtp.hpp"

#include <algorithm>
#include <chrono>

#include "http/socket.hpp"
#include "util/crypto.hpp"
#include "util/log.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"

namespace tcrm::services {
namespace {

constexpr size_t kMaxReplyBytes = 64 * 1024;

std::string header_safe(std::string_view v) {
    std::string out;
    out.reserve(v.size());
    for (char c : v) {
        if (c == '\r' || c == '\n') out += ' ';
        else out += c;
    }
    return out;
}

bool is_ascii(std::string_view v) {
    return std::all_of(v.begin(), v.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
}

/// RFC 2047 encoded-word(s) for a header value that isn't plain ASCII.
std::string encode_header(std::string_view v) {
    const std::string clean = header_safe(v);
    if (is_ascii(clean)) return clean;
    // Encoded words are limited to 75 characters; split on whole UTF-8
    // sequences so no character straddles two words.
    std::string out;
    size_t i = 0;
    while (i < clean.size()) {
        size_t end = std::min(clean.size(), i + 45);
        while (end < clean.size() && (static_cast<unsigned char>(clean[end]) & 0xC0) == 0x80) --end;
        if (end == i) end = std::min(clean.size(), i + 45);
        if (!out.empty()) out += "\r\n ";
        out += "=?UTF-8?B?" + crypto::base64_encode(clean.substr(i, end - i)) + "?=";
        i = end;
    }
    return out;
}

std::string format_rfc5322_date(int64_t ms) {
    static const char* kDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const int64_t days = ms >= 0 ? ms / timeutil::kMsPerDay : (ms - timeutil::kMsPerDay + 1) / timeutil::kMsPerDay;
    const int64_t in_day = (ms - days * timeutil::kMsPerDay) / 1000;
    const timeutil::Civil c = timeutil::civil_from_days(days);
    return std::string(kDays[timeutil::day_of_week(days)]) + ", " + std::to_string(c.day) + " " +
           kMonths[c.month - 1] + " " + std::to_string(c.year) + " " + str::zero_pad(in_day / 3600, 2) + ":" +
           str::zero_pad(in_day / 60 % 60, 2) + ":" + str::zero_pad(in_day % 60, 2) + " +0000";
}

std::string domain_of(const std::string& address) {
    const size_t at = address.rfind('@');
    return at == std::string::npos ? std::string("tropicrm.localdomain") : address.substr(at + 1);
}

/// One SMTP connection with reply parsing.
class Session {
public:
    Session(net::Socket sock) : sock_(std::move(sock)) {}

    /// Reads one (possibly multi-line) reply; the code, or -1.
    int reply(std::string* text) {
        text->clear();
        for (;;) {
            const size_t nl = buf_.find('\n');
            if (nl == std::string::npos) {
                if (buf_.size() > kMaxReplyBytes) return -1;
                char chunk[1024];
                const long n = sock_.recv(chunk, sizeof chunk);
                if (n <= 0) return -1;
                buf_.append(chunk, static_cast<size_t>(n));
                continue;
            }
            std::string line = buf_.substr(0, nl);
            buf_.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.size() < 3) return -1;
            int64_t code = 0;
            if (!str::parse_int64(std::string_view(line).substr(0, 3), &code)) return -1;
            if (!text->empty()) *text += " ";
            *text += line.size() > 4 ? line.substr(4) : std::string();
            if (line.size() == 3 || line[3] == ' ') return static_cast<int>(code);
        }
    }

    bool command(const std::string& line) { return sock_.send_all(line + "\r\n"); }
    bool raw(std::string_view data) { return sock_.send_all(data); }

private:
    net::Socket sock_;
    std::string buf_;
};

bool is_loopback(const std::string& host) {
    return host == "localhost" || host == "::1" || str::istarts_with(host, "127.");
}

}  // namespace

std::string smtp_message_id(const std::string& id, const std::string& from_address) {
    return "<" + id + "@" + domain_of(from_address) + ">";
}

bool valid_mail_address(const std::string& address) {
    if (address.empty() || address.size() > 254) return false;
    const size_t at = address.rfind('@');
    if (at == 0 || at == std::string::npos || at + 1 >= address.size()) return false;
    for (char c : address) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 0x20 || u == 0x7F || c == '<' || c == '>' || c == '(' || c == ')' || c == ',' || c == ';' ||
            c == ':' || c == '"' || c == '\\' || c == '[' || c == ']') {
            return false;
        }
    }
    return true;
}

std::string build_mime_message(const SmtpSettings& s, const OutgoingEmail& m, int64_t now_ms) {
    std::string msg;
    msg += "Date: " + format_rfc5322_date(now_ms) + "\r\n";
    msg += "From: " + encode_header(s.from_name) + " <" + header_safe(s.from_address) + ">\r\n";
    if (valid_mail_address(s.reply_to)) msg += "Reply-To: <" + s.reply_to + ">\r\n";
    msg += "To: <" + header_safe(m.to_address) + ">\r\n";
    msg += "Subject: " + encode_header(m.subject) + "\r\n";
    msg += "Message-ID: " + smtp_message_id(m.id, s.from_address) + "\r\n";
    if (!m.in_reply_to.empty()) msg += "In-Reply-To: " + header_safe(m.in_reply_to) + "\r\n";
    if (!m.references.empty()) msg += "References: " + header_safe(m.references) + "\r\n";
    msg += "MIME-Version: 1.0\r\n";
    msg += "Content-Type: text/plain; charset=UTF-8\r\n";
    msg += "Content-Transfer-Encoding: base64\r\n";
    msg += "Auto-Submitted: auto-generated\r\n";
    msg += "\r\n";
    // base64 never puts a '.' at the start of a line, so the body needs no
    // dot-stuffing, and 8-bit text survives any relay.
    const std::string b64 = crypto::base64_encode(m.body);
    for (size_t i = 0; i < b64.size(); i += 76) msg += b64.substr(i, 76) + "\r\n";
    return msg;
}

bool smtp_deliver(const SmtpSettings& s, const OutgoingEmail& m, std::string* error, bool* permanent) {
    *permanent = false;
    if (!valid_mail_address(m.to_address)) {
        *error = "invalid recipient address";
        *permanent = true;
        return false;
    }
    if (!valid_mail_address(s.from_address)) {
        *error = "email.from_address is not a valid address";
        *permanent = true;
        return false;
    }
    if (!s.username.empty() && !s.allow_plaintext_auth && !is_loopback(s.host)) {
        *error = "AUTH over an unencrypted connection to " + s.host +
                 " refused (set email.smtp_allow_plaintext_auth to allow it)";
        *permanent = true;
        return false;
    }
    std::string err;
    net::Socket sock = net::connect_tcp(s.host, s.port, s.timeout_ms, &err, /*public_only=*/false);
    if (!sock.valid()) {
        *error = "connect to " + s.host + ":" + std::to_string(s.port) + " failed: " + err;
        return false;
    }
    sock.set_recv_timeout(s.timeout_ms);
    sock.set_send_timeout(s.timeout_ms);
    Session smtp(std::move(sock));
    std::string text;
    // Each step: send, then expect a reply in [lo, hi].
    auto step = [&](const std::string& line, int lo, int hi, const char* what) {
        if (!line.empty() && !smtp.command(line)) {
            *error = std::string(what) + ": connection lost";
            return false;
        }
        const int code = smtp.reply(&text);
        if (code < lo || code > hi) {
            *error = std::string(what) + ": " + (code < 0 ? std::string("no reply") : std::to_string(code) + " " + text);
            *permanent = code >= 500 && code < 600;
            return false;
        }
        return true;
    };
    if (!step("", 220, 220, "greeting")) return false;
    if (!step("EHLO " + header_safe(s.helo), 250, 250, "EHLO")) {
        if (!step("HELO " + header_safe(s.helo), 250, 250, "HELO")) return false;
    }
    if (!s.username.empty()) {
        const std::string token = crypto::base64_encode(std::string(1, '\0') + s.username + '\0' + s.password);
        if (!step("AUTH PLAIN " + token, 235, 235, "AUTH")) return false;
    }
    if (!step("MAIL FROM:<" + s.from_address + ">", 250, 250, "MAIL FROM")) return false;
    if (!step("RCPT TO:<" + m.to_address + ">", 250, 251, "RCPT TO")) return false;
    if (!step("DATA", 354, 354, "DATA")) return false;
    const std::string body = build_mime_message(s, m, timeutil::now_ms());
    if (!smtp.raw(body) || !step(".", 250, 250, "message")) return false;
    smtp.command("QUIT");
    return true;
}

SmtpRelay::SmtpRelay(SmtpSettings settings, Outbox& outbox) : settings_(std::move(settings)), outbox_(outbox) {}

SmtpRelay::~SmtpRelay() {
    stop();
}

void SmtpRelay::start() {
    std::lock_guard<std::mutex> lock(mu_);
    if (worker_.joinable()) return;
    stopping_ = false;
    worker_ = std::thread([this] { run(); });
}

void SmtpRelay::stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mu_);
    if (!pending_.empty()) log::warn("smtp", "stopping with ", pending_.size(), " messages undelivered");
    pending_.clear();
    idle_cv_.notify_all();
}

void SmtpRelay::deliver(const OutgoingEmail& m) {
    bool full = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        full = pending_.size() >= 10000;
        if (!full) pending_.push_back(Pending{m, 0, 0});
    }
    if (full) {
        // Reported with mu_ released: no service lock is taken under another.
        log::warn("smtp", "relay queue full; dropping mail to ", m.to_address);
        outbox_.update_status(m.org_id, m.id, "failed", 0, "relay queue full");
        return;
    }
    cv_.notify_one();
}

bool SmtpRelay::wait_idle(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mu_);
    return idle_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                             [&] { return (pending_.empty() && !in_flight_) || stopping_; });
}

void SmtpRelay::run() {
    std::unique_lock<std::mutex> lock(mu_);
    while (!stopping_) {
        const int64_t now = timeutil::now_ms();
        auto next = std::min_element(pending_.begin(), pending_.end(), [](const Pending& a, const Pending& b) {
            return a.next_attempt_at < b.next_attempt_at;
        });
        if (next == pending_.end()) {
            idle_cv_.notify_all();
            cv_.wait(lock, [&] { return stopping_ || !pending_.empty(); });
            continue;
        }
        if (next->next_attempt_at > now) {
            cv_.wait_for(lock, std::chrono::milliseconds(next->next_attempt_at - now));
            continue;
        }
        Pending job = std::move(*next);
        pending_.erase(next);
        in_flight_ = true;
        lock.unlock();

        ++job.attempts;
        std::string error;
        bool permanent = false;
        const bool ok = smtp_deliver(settings_, job.message, &error, &permanent);
        if (ok) {
            outbox_.update_status(job.message.org_id, job.message.id, "sent", job.attempts, {});
        } else if (permanent || job.attempts >= settings_.max_attempts) {
            log::warn("smtp", "giving up on mail to ", job.message.to_address, " after ", job.attempts,
                      " attempts: ", error);
            outbox_.update_status(job.message.org_id, job.message.id, "failed", job.attempts, error);
        } else {
            log::info("smtp", "delivery to ", job.message.to_address, " failed (will retry): ", error);
            outbox_.update_status(job.message.org_id, job.message.id, "queued", job.attempts, error);
        }

        lock.lock();
        in_flight_ = false;
        if (!ok && !permanent && job.attempts < settings_.max_attempts) {
            const int64_t backoff = std::min<int64_t>(int64_t{settings_.retry_base_ms} << std::min(job.attempts - 1, 20),
                                                      timeutil::kMsPerHour);
            job.next_attempt_at = timeutil::now_ms() + backoff;
            pending_.push_back(std::move(job));
        }
    }
}

}  // namespace tcrm::services
