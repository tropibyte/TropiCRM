// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "services/outbox.hpp"

#include "util/crypto.hpp"
#include "util/log.hpp"
#include "util/time.hpp"

namespace tcrm::services {

json::Value OutgoingEmail::to_json() const {
    json::Value v = json::Value::object();
    v.set("id", id);
    v.set("toUserId", to_user_id);
    v.set("toAddress", to_address);
    v.set("subject", subject);
    v.set("body", confidential ? std::string("[withheld: contains a password reset code]") : body);
    v.set("confidential", confidential);
    v.set("queuedAt", timeutil::format_datetime(queued_at));
    v.set("status", status);
    if (attempts > 0) v.set("attempts", attempts);
    if (!last_error.empty()) v.set("lastError", last_error);
    return v;
}

void Outbox::email(engine::Org& org, const std::string& to_user_id, const std::string& subject,
                   const std::string& body) {
    const auth::User* u = org.users.find(to_user_id);
    send(org.id(), to_user_id, u ? u->email : std::string(), subject, body);
}

void Outbox::send(const std::string& org_id, const std::string& to_user_id, const std::string& to_address,
                  const std::string& subject, const std::string& body, bool confidential) {
    OutgoingEmail m;
    m.org_id = org_id;
    m.to_user_id = to_user_id;
    m.to_address = to_address;
    m.subject = subject;
    m.body = body;
    m.confidential = confidential;
    send(std::move(m));
}

std::string Outbox::send(OutgoingEmail m) {
    if (m.id.empty()) m.id = crypto::to_hex(crypto::random_bytes(12));
    m.queued_at = timeutil::now_ms();
    // Mail to a user with no address can't be relayed; it stays logged.
    m.status = sink_ != nullptr && !m.to_address.empty() ? "queued" : "logged";
    // Not the body: it can hold a password-reset code or record data. It
    // stays available to administrators through the outbox API.
    log::info("outbox", m.org_id, ": to=", m.to_address.empty() ? m.to_user_id : m.to_address, " subject=\"",
              m.subject, "\" (", m.body.size(), " bytes)");
    const std::string id = m.id;
    const bool relay = m.status == "queued";
    {
        std::lock_guard<std::mutex> lock(mu_);
        std::deque<OutgoingEmail>& q = messages_[m.org_id];
        q.push_back(m);
        while (q.size() > capacity_) q.pop_front();
    }
    // Outside mu_: the relay reports back through update_status().
    if (relay) sink_->deliver(m);
    return id;
}

void Outbox::update_status(const std::string& org_id, const std::string& id, const std::string& status,
                           int attempts, const std::string& error) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = messages_.find(org_id);
    if (it == messages_.end()) return;
    for (OutgoingEmail& m : it->second) {
        if (m.id != id) continue;
        m.status = status;
        m.attempts = attempts;
        m.last_error = error;
        return;
    }
}

std::vector<OutgoingEmail> Outbox::recent(const std::string& org_id, size_t limit) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<OutgoingEmail> out;
    auto it = messages_.find(org_id);
    if (it == messages_.end()) return out;
    for (auto m = it->second.rbegin(); m != it->second.rend() && out.size() < limit; ++m) out.push_back(*m);
    return out;
}

}  // namespace tcrm::services
