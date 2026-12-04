// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Multi-factor authentication: enrolling an authenticator app, recovery
// codes, turning it off, and an administrator's reset.

#include <mutex>
#include <shared_mutex>

#include "api/context.hpp"
#include "auth/totp.hpp"
#include "engine/transaction.hpp"
#include "util/crypto.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"

namespace tcrm::api {
namespace {

std::string code_from(const http::Request& req) {
    const json::Value body = body_object(req);
    std::string code(str::trim(body.get_string("code")));
    if (code.empty()) throw errors::invalid_field("code", "code is required");
    return code;
}

json::Value codes_json(const std::vector<std::string>& codes) {
    json::Value list = json::Value::array();
    for (const std::string& c : codes) list.push_back(c);
    return list;
}

}  // namespace

void register_mfa_routes(http::Router& r, ApiContext& ctx) {
    const std::string base = "/services/auth/mfa";

    // These take a session or the enrollment token a password login gave
    // out, so they authenticate themselves rather than through authed().

    r.get(base, [&ctx](http::Request& req) {
        const MfaCaller c = ctx.auth.mfa_caller(req);
        engine::OrgReadLock lock(*c.org);
        const auth::User* u = c.org->users.find(c.user_id);
        json::Value v = json::Value::object();
        v.set("mfaEnabled", u->mfa_enabled);
        v.set("enrollmentPending", !u->mfa_pending_secret.empty());
        v.set("recoveryCodesLeft", u->mfa_recovery_hashes.size());
        v.set("requiredByOrg", c.org->settings.require_mfa);
        return json_response(200, v);
    });

    // Starts enrollment: a new secret for the user's authenticator app.
    r.post(base + "/enroll", [&ctx](http::Request& req) {
        const MfaCaller c = ctx.auth.mfa_caller(req);
        engine::OrgWriteLock lock(*c.org);
        auth::User* u = c.org->users.find(c.user_id);
        if (u->mfa_enabled) {
            throw errors::conflict("MFA_ALREADY_ENABLED", "Multi-factor authentication is already on; turn it off first");
        }
        u->mfa_pending_secret = auth::new_totp_secret_base32();
        c.org->save_users();
        json::Value v = json::Value::object();
        v.set("secret", u->mfa_pending_secret);
        v.set("otpauthUrl", auth::otpauth_url("TropiCRM", u->username, u->mfa_pending_secret));
        v.set("algorithm", "SHA1");
        v.set("digits", 6);
        v.set("period", 30);
        http::Response resp = json_response(200, v);
        resp.headers.set("Cache-Control", "no-store");
        return resp;
    });

    // Finishes enrollment with a code from the app. Returns recovery codes
    // (shown once); with an enrollment token, also signs the user in.
    r.post(base + "/verify", [&ctx](http::Request& req) {
        const MfaCaller c = ctx.auth.mfa_caller(req);
        const std::string code = code_from(req);
        std::vector<std::string> recovery;
        LoginResult login;
        {
            engine::OrgWriteLock lock(*c.org);
            auth::User* u = c.org->users.find(c.user_id);
            std::string secret;
            if (u->mfa_pending_secret.empty() || !crypto::base32_decode(u->mfa_pending_secret, &secret)) {
                throw errors::bad_request("MFA_NOT_ENROLLING", "Start with POST /services/auth/mfa/enroll");
            }
            const int64_t step = auth::totp_match(secret, code, timeutil::now_ms());
            if (step < 0) throw errors::bad_request("INVALID_CODE", "That code doesn't match; check the app's clock");
            u->mfa_secret = u->mfa_pending_secret;
            u->mfa_pending_secret.clear();
            u->mfa_enabled = true;
            u->mfa_last_step = step;
            recovery = auth::new_recovery_codes(&u->mfa_recovery_hashes);
            if (c.enrolling) {
                u->last_login_at = timeutil::now_ms();
                login = ctx.auth.issue_for(c.org, *u);
            }
            c.org->save_users();
        }
        if (c.enrolling) ctx.tokens.revoke(c.token_id, c.token_expires_at);
        json::Value v = json::Value::object();
        v.set("mfaEnabled", true);
        v.set("recoveryCodes", codes_json(recovery));
        http::Response resp;
        if (c.enrolling) {
            // The sign-in this enrollment was for, completed.
            resp = token_response(login, secure_cookie(ctx, req));
            json::Value body;
            json::try_parse(resp.body, &body);
            body.set("mfaEnabled", true);
            body.set("recoveryCodes", codes_json(recovery));
            resp.body = body.dump();
        } else {
            resp = json_response(200, v);
        }
        resp.headers.set("Cache-Control", "no-store");
        return resp;
    });

    // New recovery codes (the old ones stop working). Needs a current code.
    r.post(base + "/recoveryCodes", authed(ctx, [](http::Request& req) {
               const engine::Principal& who = principal(req);
               const std::string code = code_from(req);
               engine::OrgWriteLock lock(*who.org);
               auth::User* u = who.org->users.find(who.user_id);
               if (!u->mfa_enabled || !auth::consume_second_factor(u, code, timeutil::now_ms())) {
                   throw errors::bad_request("INVALID_CODE", "A current code from your app is needed");
               }
               const std::vector<std::string> recovery = auth::new_recovery_codes(&u->mfa_recovery_hashes);
               who.org->save_users();
               json::Value v = json::Value::object();
               v.set("recoveryCodes", codes_json(recovery));
               http::Response resp = json_response(200, v);
               resp.headers.set("Cache-Control", "no-store");
               return resp;
           }));

    // Turns MFA off for yourself, with a current code.
    r.post(base + "/disable", authed(ctx, [&ctx](http::Request& req) {
               const engine::Principal& who = principal(req);
               const std::string code = code_from(req);
               engine::OrgWriteLock lock(*who.org);
               if (who.org->settings.require_mfa) {
                   throw errors::bad_request("MFA_REQUIRED", "Your organization requires multi-factor authentication");
               }
               auth::User* u = who.org->users.find(who.user_id);
               if (!u->mfa_enabled || !auth::consume_second_factor(u, code, timeutil::now_ms())) {
                   throw errors::bad_request("INVALID_CODE", "A current code from your app is needed");
               }
               u->mfa_enabled = false;
               u->mfa_secret.clear();
               u->mfa_recovery_hashes.clear();
               u->mfa_last_step = -1;
               who.org->save_users();
               audit(ctx, who, "Manage Users", "Turned off multi-factor authentication", u->username);
               return http::Response::no_content();
           }));

    // An administrator clears a user's MFA (a lost phone). The user enrolls
    // again at their next login if the org requires it.
    r.post("/services/data/v1/users/{id}/mfa/reset", authed(ctx, [&ctx](http::Request& req) {
               const engine::Principal& who = principal(req);
               require(who.profile.manage_users, "manage users");
               engine::OrgWriteLock lock(*who.org);
               auth::User* u = who.org->users.find(req.path_param("id"));
               if (u == nullptr) throw errors::not_found("No such user");
               u->mfa_enabled = false;
               u->mfa_secret.clear();
               u->mfa_pending_secret.clear();
               u->mfa_recovery_hashes.clear();
               u->mfa_last_step = -1;
               // Sessions opened with the old factor end too (sessions issued
               // before this moment; +1 covers one issued in this very ms).
               u->password_changed_at = timeutil::now_ms() + 1;
               who.org->save_users();
               ctx.tokens.revoke_refresh_for_user(u->id);
               audit(ctx, who, "Manage Users", "Reset multi-factor authentication", u->username);
               return http::Response::no_content();
           }));
}

}  // namespace tcrm::api
