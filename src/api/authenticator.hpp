// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <string>

#include "auth/token.hpp"
#include "engine/access.hpp"
#include "engine/org.hpp"
#include "http/message.hpp"
#include "services/outbox.hpp"

namespace tcrm::api {

struct AuthSettings {
    int max_failed_logins = 5;
    int lockout_minutes = 15;
    int reset_ttl_minutes = 60;
    int refresh_ttl_days = 30;
    uint32_t pbkdf2_iterations = 100000;
    std::string platform_admin_key_sha256;  // hex; empty disables the platform admin API
};

struct LoginResult {
    std::string access_token;
    std::string refresh_token;
    std::string org_id;
    std::string user_id;
    int64_t issued_at = 0;
    int64_t expires_in = 0;
    /// The password was right but a second factor is needed: no access
    /// token yet, one of these instead (see the MFA endpoints).
    std::string mfa_token;         // exchange with a code (grant_type=mfa)
    std::string enrollment_token;  // the org requires MFA: enroll first
};

/// Who is calling an MFA endpoint: a signed-in user, or one holding the
/// enrollment token a password login handed out.
struct MfaCaller {
    std::shared_ptr<engine::Org> org;
    std::string user_id;
    bool enrolling = false;  // via an enrollment token
    std::string token_id;
    int64_t token_expires_at = 0;
};

/// Turns credentials into principals: password and refresh-token logins,
/// bearer tokens, API keys and session cookies, plus password resets.
class Authenticator {
public:
    Authenticator(engine::OrgRegistry& registry, auth::TokenService& tokens, services::Outbox& outbox,
                  AuthSettings settings);

    /// Throws ApiError(400 invalid_grant) for bad credentials or a locked
    /// account.
    /// With multi-factor authentication on for the user, `mfa_code` (a TOTP
    /// or recovery code) completes the login in one step; without it the
    /// result carries an mfa_token instead of an access token.
    LoginResult password_login(const std::string& username, const std::string& password, const std::string& client_ip,
                               const std::string& mfa_code = {});
    /// Completes a login that needed a second factor. Wrong codes count
    /// towards the account lockout like wrong passwords.
    LoginResult mfa_login(const std::string& mfa_token, const std::string& code, const std::string& client_ip);
    /// Full tokens for a user who has just proved both factors (enrollment).
    LoginResult issue_for(const std::shared_ptr<engine::Org>& org, const auth::User& user) { return issue(org, user); }
    /// The caller of an MFA endpoint. Throws ApiError(401).
    MfaCaller mfa_caller(const http::Request& req) const;
    LoginResult refresh(const std::string& refresh_token);
    void revoke(const std::string& token);

    /// Authenticates a request from its Authorization header or session
    /// cookie. Throws ApiError(401).
    engine::Principal authenticate(const http::Request& req) const;

    /// True when the request carries the platform admin key.
    bool is_platform_admin(const http::Request& req) const;

    /// Builds the principal for a user. The caller holds the org lock.
    static engine::Principal principal_for(const std::shared_ptr<engine::Org>& org, const auth::User& user);

    /// Starts a password reset; always looks successful to the caller.
    void forgot_password(const std::string& username);
    /// Completes one. Throws ApiError for a bad or expired token.
    void reset_password(const std::string& username, const std::string& token, const std::string& new_password);

    /// Forgets failure counts that no longer matter: no lockout in force and
    /// no failure within the last lockout window. (Every username anyone
    /// tries gets an entry, so without this the table only grows.)
    size_t prune(int64_t now_ms);

    /// Usernames with failed logins being tracked.
    size_t tracked_usernames() const;

    /// Forgets failed logins and lifts any lockout for `username`. Lockouts
    /// live here, in memory, not on the stored user.
    void clear_lockout(const std::string& username);

    /// Creates an API key for the user and returns it (shown once).
    std::string create_api_key(engine::Org& org, auth::User* user, const std::string& label);

    const AuthSettings& settings() const { return settings_; }

private:
    struct Failures {
        int count = 0;
        int64_t locked_until = 0;
        int64_t last_failure = 0;
    };

    engine::Principal from_token(const std::string& token) const;
    engine::Principal from_api_key(const std::string& key) const;
    LoginResult issue(const std::shared_ptr<engine::Org>& org, const auth::User& user);
    std::string issue_scoped(const std::shared_ptr<engine::Org>& org, const auth::User& user, const char* scope,
                             int64_t ttl_seconds) const;
    void count_failure(const std::string& username, const std::string& client_ip);

    engine::OrgRegistry& registry_;
    auth::TokenService& tokens_;
    services::Outbox& outbox_;
    AuthSettings settings_;
    mutable std::mutex mu_;
    std::map<std::string, Failures> failures_;  // by lowercase username
};

/// The value of a cookie in the request, or "".
std::string cookie_value(const http::Request& req, const std::string& name);

}  // namespace tcrm::api
