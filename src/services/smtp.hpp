// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Delivers the outbox through an SMTP relay (a local Postfix, or a
// provider's submission endpoint behind a TLS tunnel). Messages are sent
// by a worker thread with retries, so a slow or unreachable relay never
// holds up a request.

#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "services/outbox.hpp"

namespace tcrm::services {

struct SmtpSettings {
    std::string host;  // empty: no relay, mail is only logged
    int port = 25;
    std::string from_address;  // envelope and From: address
    std::string from_name = "TropiCRM";
    std::string reply_to;  // e.g. the Email-to-Case support address
    std::string helo = "tropicrm.localdomain";
    std::string username;  // AUTH PLAIN when set
    std::string password;
    /// The relay speaks plain SMTP (no STARTTLS), so credentials would cross
    /// the network readable unless the relay is on this machine. AUTH is
    /// refused for any other host unless this is set.
    bool allow_plaintext_auth = false;
    int timeout_ms = 10000;
    int max_attempts = 5;
    int retry_base_ms = 30000;  // doubles with each attempt, capped at an hour
};

/// Builds the RFC 5322 message: headers with CR/LF stripped from every
/// value, RFC 2047 encoding for a non-ASCII subject, a base64 UTF-8 body.
std::string build_mime_message(const SmtpSettings& s, const OutgoingEmail& m, int64_t now_ms);

/// The Message-ID header for outbox message `id` ("<id@from-domain>").
std::string smtp_message_id(const std::string& id, const std::string& from_address);

/// True for an address that can go in an SMTP envelope and a header.
bool valid_mail_address(const std::string& address);

/// One delivery attempt: the whole SMTP dialogue. On failure, `error` says
/// what the relay answered and `permanent` is true for a 5xx reply that a
/// retry won't fix.
bool smtp_deliver(const SmtpSettings& s, const OutgoingEmail& m, std::string* error, bool* permanent);

class SmtpRelay : public MailSink {
public:
    SmtpRelay(SmtpSettings settings, Outbox& outbox);
    ~SmtpRelay() override;

    SmtpRelay(const SmtpRelay&) = delete;
    SmtpRelay& operator=(const SmtpRelay&) = delete;

    void start();
    /// Stops the worker. Messages still waiting are logged and dropped.
    void stop();

    void deliver(const OutgoingEmail& m) override;

    /// Waits until nothing is waiting or in flight (tests). False on timeout.
    bool wait_idle(int timeout_ms);

private:
    struct Pending {
        OutgoingEmail message;
        int attempts = 0;
        int64_t next_attempt_at = 0;
    };
    void run();

    SmtpSettings settings_;
    Outbox& outbox_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    std::vector<Pending> pending_;
    bool in_flight_ = false;
    bool stopping_ = false;
    std::thread worker_;
};

}  // namespace tcrm::services
