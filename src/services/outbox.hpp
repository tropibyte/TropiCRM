// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "engine/record_service.hpp"
#include "json/json.hpp"

namespace tcrm::services {

struct OutgoingEmail {
    std::string id;  // also the Message-ID's local part
    std::string org_id;
    std::string to_user_id;
    std::string to_address;
    std::string subject;
    std::string body;
    std::string in_reply_to;  // Message-ID being answered, for threading
    std::string references;   // Message-IDs of the thread, space separated
    int64_t queued_at = 0;
    /// "logged" with no relay configured; "queued", "sent" or "failed" with one.
    std::string status = "logged";
    int attempts = 0;
    std::string last_error;
    /// The body carries a credential (a password-reset code). It is kept
    /// for delivery but never shown through the API or written to the log:
    /// anyone who could read it could take over the recipient's account.
    bool confidential = false;

    /// The API view. Confidential bodies are withheld.
    json::Value to_json() const;
};

/// Where queued mail goes to be delivered (the SMTP relay).
class MailSink {
public:
    virtual ~MailSink() = default;
    virtual void deliver(const OutgoingEmail& m) = 0;
};

/// Collects outgoing email and hands it to the SMTP relay when one is
/// configured (email.smtp_host); otherwise it is only logged.
class Outbox : public engine::RecordHooks {
public:
    /// Keeps up to `capacity` messages per org.
    explicit Outbox(size_t capacity = 1000) : capacity_(capacity) {}

    void email(engine::Org& org, const std::string& to_user_id, const std::string& subject,
               const std::string& body) override;

    /// For callers that know the address (password resets).
    void send(const std::string& org_id, const std::string& to_user_id, const std::string& to_address,
              const std::string& subject, const std::string& body, bool confidential = false);

    /// Queues a message built by the caller (threading headers and all).
    /// Fills in id, queued_at and status; returns the id.
    std::string send(OutgoingEmail m);

    std::vector<OutgoingEmail> recent(const std::string& org_id, size_t limit) const;

    /// Set once at startup, before any mail is sent.
    void set_sink(MailSink* sink) { sink_ = sink; }

    /// The relay reports each delivery attempt here.
    void update_status(const std::string& org_id, const std::string& id, const std::string& status, int attempts,
                       const std::string& error);

private:
    size_t capacity_;
    MailSink* sink_ = nullptr;
    mutable std::mutex mu_;
    // Per org, so one busy org can't push every other org's mail out.
    std::map<std::string, std::deque<OutgoingEmail>> messages_;
};

/// Forwards record events to several hook implementations.
class HookFanout : public engine::RecordHooks {
public:
    void add(engine::RecordHooks* h) { hooks_.push_back(h); }

    void saved(engine::Org& org, const meta::ObjectDef& obj, const Record* before, const Record& after) override {
        for (auto* h : hooks_) h->saved(org, obj, before, after);
    }
    void deleted(engine::Org& org, const meta::ObjectDef& obj, const Record& r) override {
        for (auto* h : hooks_) h->deleted(org, obj, r);
    }
    void undeleted(engine::Org& org, const meta::ObjectDef& obj, const Record& r) override {
        for (auto* h : hooks_) h->undeleted(org, obj, r);
    }
    void webhook(engine::Org& org, const std::string& webhook_id, const json::Value& payload) override {
        for (auto* h : hooks_) h->webhook(org, webhook_id, payload);
    }
    void email(engine::Org& org, const std::string& to_user_id, const std::string& subject,
               const std::string& body) override {
        for (auto* h : hooks_) h->email(org, to_user_id, subject, body);
    }

private:
    std::vector<engine::RecordHooks*> hooks_;
};

}  // namespace tcrm::services
