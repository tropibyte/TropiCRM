// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Email-to-Case: the org's mail gateway posts each message received at the
// support address; a new thread opens a case, a reply lands on the case it
// answers. Replies sent from a case carry a thread token and a Message-ID
// so the customer's answer finds its way back.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "engine/org.hpp"
#include "engine/record_service.hpp"
#include "json/json.hpp"
#include "services/outbox.hpp"

namespace tcrm::services {

/// What Email-to-Case keeps from a message (RFC 5322 with MIME).
struct ParsedEmail {
    std::string from_address;
    std::string from_name;
    std::string to;
    std::string cc;
    std::string subject;
    std::string text_body;  // the text/plain part, or the HTML part as text
    std::string message_id;  // "<...>"
    std::string in_reply_to;
    std::vector<std::string> references;
    bool auto_generated = false;  // an auto-reply, bounce or bulk mail
};

/// Parses a raw message: unfolds headers, decodes RFC 2047 words, walks
/// multipart bodies, undoes base64 and quoted-printable, and converts the
/// text to UTF-8. False (with `error`) when it isn't a message at all.
bool parse_email(std::string_view raw, ParsedEmail* out, std::string* error);

struct EmailToCaseSettings {
    bool enabled = false;
    std::string token_sha256;   // the gateway's credential, hashed
    std::string thread_secret;  // keys the thread tokens in reply subjects
    bool reopen_closed = true;  // a reply to a closed case reopens it
    std::string default_priority = "Medium";
    std::string default_owner_id;  // else assignment rules, else an admin

    json::Value to_json(bool include_secrets) const;
    static EmailToCaseSettings from_json(const json::Value& v);
};

EmailToCaseSettings load_email_to_case(const engine::Org& org);
void store_email_to_case(engine::Org& org, const EmailToCaseSettings& s);

/// The token put in reply subjects, "ref:<caseId>.<mac>": it names the case
/// and can't be forged for another one without the org's secret.
std::string case_thread_token(const EmailToCaseSettings& s, const std::string& case_id);

struct IntakeResult {
    std::string case_id;
    std::string email_message_id;
    bool created_case = false;
    bool reopened = false;
    bool duplicate = false;  // the gateway sent this Message-ID before
    bool ignored = false;    // an auto-generated message with no thread
};

/// Files one received message: checks the gateway token, then threads it
/// onto its case or opens one. All or nothing. Throws ApiError.
IntakeResult intake_email(engine::RecordService& records, const std::shared_ptr<engine::Org>& org,
                          const std::string& token, const ParsedEmail& m);

/// Sends a reply from a case as `who` (who needs edit access to the case):
/// records an outgoing EmailMessage and queues the mail, threaded onto the
/// last message received. Returns the EmailMessage id. Throws ApiError.
std::string send_case_email(engine::RecordService& records, Outbox& outbox, const engine::Principal& who,
                            const std::string& case_id, const json::Value& body, const std::string& from_address);

}  // namespace tcrm::services
