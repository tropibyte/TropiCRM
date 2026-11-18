// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "services/outbox.hpp"

#include "util/log.hpp"
#include "util/time.hpp"

namespace tcrm::services {

json::Value OutgoingEmail::to_json() const {
    json::Value v = json::Value::object();
    v.set("toUserId", to_user_id);
    v.set("toAddress", to_address);
    v.set("subject", subject);
    v.set("body", confidential ? std::string("[withheld: contains a password reset code]") : body);
    v.set("confidential", confidential);
    v.set("queuedAt", timeutil::format_datetime(queued_at));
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
    m.queued_at = timeutil::now_ms();
    m.confidential = confidential;
    // Not the body: it can hold a password-reset code or record data. It
    // stays available to administrators through the outbox API.
    log::info("outbox", org_id, ": to=", to_address.empty() ? to_user_id : to_address, " subject=\"", subject,
              "\" (", body.size(), " bytes)");
    std::lock_guard<std::mutex> lock(mu_);
    std::deque<OutgoingEmail>& q = messages_[org_id];
    q.push_back(std::move(m));
    while (q.size() > capacity_) q.pop_front();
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
