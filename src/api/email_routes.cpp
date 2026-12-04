// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Email-to-Case intake, its setup, and replies sent from a case.

#include <mutex>
#include <shared_mutex>

#include "api/context.hpp"
#include "engine/records.hpp"
#include "engine/transaction.hpp"
#include "services/email_to_case.hpp"
#include "util/crypto.hpp"
#include "util/strutil.hpp"

namespace tcrm::api {
namespace {

void require_customize(const engine::Principal& who) {
    require(who.profile.customize_application || who.profile.modify_all_data, "customize the application");
}

/// The gateway's credential: "X-Email-Token: <token>" or a Bearer token.
std::string gateway_token(const http::Request& req) {
    std::string token = req.headers.get("X-Email-Token");
    const std::string auth = req.headers.get("Authorization");
    if (token.empty() && str::istarts_with(auth, "Bearer ")) token = auth.substr(7);
    return std::string(str::trim(token));
}

}  // namespace

void register_email_routes(http::Router& r, ApiContext& ctx) {
    // The mail gateway posts each received message here, raw (RFC 5322).
    r.post("/services/email2case", [&ctx](http::Request& req) {
        const std::string org_id = req.query_param("oid");
        auto org = ctx.registry.find(org_id);
        if (org == nullptr || !org->active()) {
            throw ApiError(401, "INVALID_EMAIL_TOKEN", "Email-to-Case is off for this org, or the token is wrong");
        }
        const std::string token = gateway_token(req);
        {
            // Checked before the body is parsed, so only the gateway gets the
            // parser's time. intake_email() checks again in its transaction.
            engine::OrgReadLock lock(*org);
            const services::EmailToCaseSettings s = services::load_email_to_case(*org);
            if (!s.enabled || s.token_sha256.empty() || token.empty() ||
                !crypto::constant_time_equals(crypto::to_hex(crypto::sha256(token)), s.token_sha256)) {
                throw ApiError(401, "INVALID_EMAIL_TOKEN", "Email-to-Case is off for this org, or the token is wrong");
            }
        }
        services::ParsedEmail parsed;
        std::string error;
        if (!services::parse_email(req.body, &parsed, &error)) throw errors::bad_request("INVALID_EMAIL", error);
        const services::IntakeResult res = services::intake_email(ctx.records, org, token, parsed);
        json::Value v = json::Value::object();
        v.set("success", true);
        if (res.ignored) {
            v.set("ignored", true);
            v.set("reason", "auto-generated message that answers no case");
            return json_response(200, v);
        }
        v.set("caseId", res.case_id);
        v.set("emailMessageId", res.email_message_id);
        v.set("createdCase", res.created_case);
        v.set("reopened", res.reopened);
        v.set("duplicate", res.duplicate);
        return json_response(res.created_case ? 201 : 200, v);
    });

    const std::string tooling = std::string(engine::kApiBase) + "/tooling/emailToCase";
    r.get(tooling, authed(ctx, [](http::Request& req) {
              const engine::Principal& who = principal(req);
              require(who.profile.view_setup || who.profile.customize_application, "view setup");
              engine::OrgReadLock lock(*who.org);
              json::Value v = services::load_email_to_case(*who.org).to_json(/*include_secrets=*/false);
              v.set("endpoint", "/services/email2case?oid=" + who.org->id());
              return json_response(200, v);
          }));

    r.patch(tooling, authed(ctx, [&ctx](http::Request& req) {
                const engine::Principal& who = principal(req);
                require_customize(who);
                const json::Value body = body_object(req);
                engine::Org& org = *who.org;
                engine::OrgWriteLock lock(org);
                services::EmailToCaseSettings s = services::load_email_to_case(org);
                if (body.contains("enabled")) s.enabled = body.get_bool("enabled");
                if (body.contains("reopenClosed")) s.reopen_closed = body.get_bool("reopenClosed");
                if (body.contains("defaultPriority")) {
                    const std::string p = body.get_string("defaultPriority");
                    if (p != "High" && p != "Medium" && p != "Low") {
                        throw errors::invalid_field("defaultPriority", "defaultPriority must be High, Medium or Low");
                    }
                    s.default_priority = p;
                }
                if (body.contains("defaultOwnerId")) {
                    const std::string owner = body.get_string("defaultOwnerId");
                    const auth::User* u = owner.empty() ? nullptr : org.users.find(owner);
                    if (!owner.empty() && (u == nullptr || !u->active)) {
                        throw errors::invalid_field("defaultOwnerId", "No such active user " + owner);
                    }
                    s.default_owner_id = owner;
                }
                if (s.thread_secret.empty()) s.thread_secret = crypto::random_token(32);
                services::store_email_to_case(org, s);
                audit(ctx, who, "Email-to-Case", s.enabled ? "enabled" : "disabled");
                return json_response(200, s.to_json(false));
            }));

    // A new gateway token, shown once; the old one stops working.
    r.post(tooling + "/token", authed(ctx, [&ctx](http::Request& req) {
               const engine::Principal& who = principal(req);
               require_customize(who);
               engine::Org& org = *who.org;
               engine::OrgWriteLock lock(org);
               services::EmailToCaseSettings s = services::load_email_to_case(org);
               const std::string token = crypto::random_token(32);
               s.token_sha256 = crypto::to_hex(crypto::sha256(token));
               if (s.thread_secret.empty()) s.thread_secret = crypto::random_token(32);
               services::store_email_to_case(org, s);
               audit(ctx, who, "Email-to-Case", "generated a new gateway token");
               json::Value v = json::Value::object();
               v.set("token", token);
               v.set("endpoint", "/services/email2case?oid=" + org.id());
               return json_response(201, v);
           }));

    // A reply from a case. Its own transaction, so the mail is queued only
    // once the EmailMessage is committed.
    r.post(std::string(engine::kApiBase) + "/sobjects/Case/{id}/emails",
           authed(
               ctx,
               [&ctx](http::Request& req) {
                   const std::string id = services::send_case_email(ctx.records, ctx.outbox, principal(req),
                                                                    req.path_param("id"), body_object(req),
                                                                    ctx.config.get("email.from_address"));
                   json::Value v = json::Value::object();
                   v.set("success", true);
                   v.set("id", id);
                   return json_response(201, v);
               },
               RequestTxn::Manual));
}

}  // namespace tcrm::api
