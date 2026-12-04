// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "api/authenticator.hpp"

#include "auth/totp.hpp"

#include <optional>
#include <shared_mutex>

#include "model/errors.hpp"
#include "util/crypto.hpp"
#include "util/log.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"
#include "engine/transaction.hpp"

namespace tcrm::api {
namespace {

ApiError invalid_grant(const std::string& message) {
    return ApiError(400, "invalid_grant", message);
}

/// Short, typeable codes for password-reset emails: 10 characters from a
/// 32-letter alphabet (50 bits) drawn from the OS random source. Anything
/// predictable here (such as a PRNG seeded with the time) lets an attacker
/// take over any account by requesting a reset and computing the code.
std::string reset_code() {
    static const char kAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    static_assert(sizeof kAlphabet - 1 == 32, "256 must be a multiple of the alphabet size to avoid bias");
    std::string code;
    for (unsigned char b : crypto::random_bytes(10)) code += kAlphabet[b % 32];
    return code;
}

}  // namespace

std::string cookie_value(const http::Request& req, const std::string& name) {
    const std::string header = req.headers.get("Cookie");
    for (const std::string& part : str::split(header, ';')) {
        const std::string_view kv = str::trim(part);
        const size_t eq = kv.find('=');
        if (eq != std::string_view::npos && kv.substr(0, eq) == name) return std::string(kv.substr(eq + 1));
    }
    return {};
}

Authenticator::Authenticator(engine::OrgRegistry& registry, auth::TokenService& tokens, services::Outbox& outbox,
                             AuthSettings settings)
    : registry_(registry), tokens_(tokens), outbox_(outbox), settings_(std::move(settings)) {}

engine::Principal Authenticator::principal_for(const std::shared_ptr<engine::Org>& org, const auth::User& user) {
    engine::Principal p;
    p.org = org;
    p.user_id = user.id;
    p.username = user.username;
    p.role_id = user.role_id;
    p.timezone = user.timezone;
    if (const security::Profile* prof = org->profiles.find(user.profile_id)) p.profile = *prof;
    return p;
}

LoginResult Authenticator::issue(const std::shared_ptr<engine::Org>& org, const auth::User& user) {
    auth::TokenClaims claims;
    claims.org_id = org->id();
    claims.user_id = user.id;
    LoginResult r;
    r.access_token = tokens_.issue(claims);
    r.refresh_token = tokens_.issue_refresh(org->id(), user.id, settings_.refresh_ttl_days);
    r.org_id = org->id();
    r.user_id = user.id;
    r.issued_at = timeutil::now_ms();
    r.expires_in = tokens_.ttl_seconds();
    return r;
}

std::string Authenticator::issue_scoped(const std::shared_ptr<engine::Org>& org, const auth::User& user,
                                        const char* scope, int64_t ttl_seconds) const {
    auth::TokenClaims claims;
    claims.org_id = org->id();
    claims.user_id = user.id;
    claims.scope = scope;
    return tokens_.issue(claims, ttl_seconds);
}

void Authenticator::count_failure(const std::string& username, const std::string& client_ip) {
    const int64_t now = timeutil::now_ms();
    std::lock_guard<std::mutex> lock(mu_);
    Failures& f = failures_[str::to_lower(username)];
    f.last_failure = now;
    if (++f.count >= settings_.max_failed_logins) {
        f.locked_until = now + settings_.lockout_minutes * timeutil::kMsPerMinute;
        f.count = 0;
        log::warn("auth", "locking ", username, " after repeated failures from ", client_ip);
    }
}

LoginResult Authenticator::password_login(const std::string& username, const std::string& password,
                                          const std::string& client_ip, const std::string& mfa_code) {
    const int64_t now = timeutil::now_ms();
    // Usernames match case-insensitively, so failures must be counted the
    // same way; otherwise "Admin@x", "ADMIN@x", ... each get fresh attempts.
    const std::string key = str::to_lower(username);
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = failures_.find(key);
        if (it != failures_.end() && it->second.locked_until > now) {
            throw invalid_grant("authentication failure: account locked, try again later");
        }
    }
    std::shared_ptr<engine::Org> org = registry_.find_by_username(username);
    bool ok = false;
    bool step_up = false;  // right password, second factor still to come
    bool hashed = false;
    std::string reason = "authentication failure";
    LoginResult result;
    if (org != nullptr) {
        // PBKDF2 is deliberately slow (tens of ms), so it runs with no lock
        // held: under the org's exclusive lock every login attempt -- an
        // attacker's included -- stalled all of the org's requests.
        std::optional<auth::User> stored;
        {
            engine::OrgReadLock lock(*org);
            if (const auth::User* user = org->users.find_by_username(username)) stored = *user;
        }
        hashed = stored.has_value();
        if (stored && org->active() && auth::check_password(*stored, password)) {
            engine::OrgWriteLock lock(*org);
            auth::User* user = org->users.find(stored->id);
            // Recheck: the password or the user may have changed meanwhile.
            if (user == nullptr || user->password_hash != stored->password_hash) {
                // Treat as a failed attempt.
            } else if (!user->active) {
                // Only after a correct password, so this doesn't reveal which
                // accounts exist.
                reason = "authentication failure: user is inactive";
            } else {
                const security::Profile* prof = org->profiles.find(user->profile_id);
                if (prof == nullptr || !prof->api_enabled) {
                    reason = "API access is disabled for this user";
                } else if (user->mfa_enabled && mfa_code.empty()) {
                    result.mfa_token = issue_scoped(org, *user, "mfa", 5 * 60);
                    step_up = true;
                } else if (user->mfa_enabled && !auth::consume_second_factor(user, mfa_code, now)) {
                    reason = "authentication failure: invalid verification code";
                } else if (!user->mfa_enabled && org->settings.require_mfa) {
                    result.enrollment_token = issue_scoped(org, *user, "mfa_enroll", 15 * 60);
                    step_up = true;
                } else {
                    user->last_login_at = now;
                    org->save_users();
                    result = issue(org, *user);
                    ok = true;
                }
            }
        }
    }
    if (step_up) {
        // Neither a failure nor a success: the failure count stands until
        // the second factor is proved (else a correct password would reset
        // it between guesses at the code).
        log::info("auth", "login ", username, " from ", client_ip, " needs a second factor");
        result.org_id = org->id();
        return result;
    }
    if (!hashed) {
        // An unknown username costs the same PBKDF2 work as a wrong password;
        // answering it at once told an attacker, by timing alone, which
        // usernames exist.
        (void)crypto::pbkdf2_sha256(password, "tropicrm-unknown-user", settings_.pbkdf2_iterations, 32);
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (ok) {
        failures_.erase(key);
        log::info("auth", "login ", username, " from ", client_ip);
        return result;
    }
    Failures& f = failures_[key];
    f.last_failure = now;
    if (++f.count >= settings_.max_failed_logins) {
        f.locked_until = now + settings_.lockout_minutes * timeutil::kMsPerMinute;
        f.count = 0;
        log::warn("auth", "locking ", username, " after repeated failures from ", client_ip);
    }
    throw invalid_grant(reason);
}

LoginResult Authenticator::mfa_login(const std::string& mfa_token, const std::string& code,
                                     const std::string& client_ip) {
    auth::TokenClaims claims;
    std::string why;
    if (!tokens_.verify(mfa_token, &claims, &why) || claims.scope != "mfa") {
        throw invalid_grant("expired or invalid mfa_token; sign in again");
    }
    std::shared_ptr<engine::Org> org = registry_.find(claims.org_id);
    if (org == nullptr || !org->active()) throw invalid_grant("expired or invalid mfa_token; sign in again");
    std::string username;
    {
        engine::OrgReadLock lock(*org);
        const auth::User* u = org->users.find(claims.user_id);
        if (u == nullptr || !u->active) throw invalid_grant("authentication failure");
        username = u->username;
    }
    const int64_t now = timeutil::now_ms();
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = failures_.find(str::to_lower(username));
        if (it != failures_.end() && it->second.locked_until > now) {
            throw invalid_grant("authentication failure: account locked, try again later");
        }
    }
    LoginResult result;
    bool ok = false;
    {
        engine::OrgWriteLock lock(*org);
        auth::User* user = org->users.find(claims.user_id);
        if (user != nullptr && user->active && user->mfa_enabled && claims.issued_at >= user->password_changed_at &&
            auth::consume_second_factor(user, code, now)) {
            user->last_login_at = now;
            org->save_users();
            result = issue(org, *user);
            ok = true;
        }
    }
    if (!ok) {
        count_failure(username, client_ip);
        throw invalid_grant("authentication failure: invalid verification code");
    }
    tokens_.revoke(claims.token_id, claims.expires_at);  // one use
    std::lock_guard<std::mutex> lock(mu_);
    failures_.erase(str::to_lower(username));
    log::info("auth", "login ", username, " from ", client_ip, " (second factor)");
    return result;
}

MfaCaller Authenticator::mfa_caller(const http::Request& req) const {
    std::string token;
    const std::string header = req.headers.get("Authorization");
    if (str::istarts_with(header, "Bearer ")) token = std::string(str::trim(std::string_view(header).substr(7)));
    else if (header.empty()) token = cookie_value(req, "sid");
    auth::TokenClaims claims;
    std::string why;
    if (token.empty() || !tokens_.verify(token, &claims, &why) ||
        (claims.scope != "api" && claims.scope != "mfa_enroll")) {
        throw errors::unauthorized("Session expired or invalid");
    }
    MfaCaller c;
    c.org = registry_.find(claims.org_id);
    if (c.org == nullptr || !c.org->active()) throw errors::unauthorized();
    engine::OrgReadLock lock(*c.org);
    const auth::User* user = c.org->users.find(claims.user_id);
    if (user == nullptr || !user->active || claims.issued_at < user->password_changed_at) {
        throw errors::unauthorized("Session expired or invalid");
    }
    c.user_id = user->id;
    c.enrolling = claims.scope == "mfa_enroll";
    c.token_id = claims.token_id;
    c.token_expires_at = claims.expires_at;
    return c;
}

LoginResult Authenticator::refresh(const std::string& refresh_token) {
    auth::TokenService::RefreshEntry entry;
    if (!tokens_.redeem_refresh(refresh_token, &entry)) throw invalid_grant("expired access/refresh token");
    std::shared_ptr<engine::Org> org = registry_.find(entry.org_id);
    if (org == nullptr || !org->active()) throw invalid_grant("expired access/refresh token");
    engine::OrgReadLock lock(*org);
    const auth::User* user = org->users.find(entry.user_id);
    if (user == nullptr || !user->active) throw invalid_grant("inactive user");
    auth::TokenClaims claims;
    claims.org_id = org->id();
    claims.user_id = user->id;
    LoginResult r;
    r.access_token = tokens_.issue(claims);
    r.refresh_token = refresh_token;
    r.org_id = org->id();
    r.user_id = user->id;
    r.issued_at = timeutil::now_ms();
    r.expires_in = tokens_.ttl_seconds();
    return r;
}

void Authenticator::revoke(const std::string& token) {
    auth::TokenClaims claims;
    std::string reason;
    if (tokens_.verify(token, &claims, &reason)) {
        tokens_.revoke(claims.token_id, claims.expires_at);
        return;
    }
    auth::TokenService::RefreshEntry entry;
    if (tokens_.redeem_refresh(token, &entry)) tokens_.revoke_refresh_for_user(entry.user_id);
}

engine::Principal Authenticator::from_token(const std::string& token) const {
    auth::TokenClaims claims;
    std::string reason;
    if (!tokens_.verify(token, &claims, &reason)) throw errors::unauthorized("Session expired or invalid");
    // MFA step-up and enrollment tokens only work at the sign-in endpoints.
    if (claims.scope != "api") throw errors::unauthorized("This token can only be used to finish signing in");
    std::shared_ptr<engine::Org> org = registry_.find(claims.org_id);
    if (org == nullptr || !org->active()) throw errors::unauthorized();
    engine::OrgReadLock lock(*org);
    const auth::User* user = org->users.find(claims.user_id);
    if (user == nullptr || !user->active) throw errors::unauthorized();
    // Sessions from before the password last changed end with that change
    // (a reset after a compromise should lock the attacker out at once).
    if (claims.issued_at < user->password_changed_at) throw errors::unauthorized("Session expired or invalid");
    engine::Principal p = principal_for(org, *user);
    p.token_id = claims.token_id;
    return p;
}

engine::Principal Authenticator::from_api_key(const std::string& key) const {
    // tck_<prefix>_<secret>
    const std::vector<std::string> parts = str::split(key, '_');
    if (parts.size() != 3 || parts[0] != "tck") throw errors::unauthorized("Malformed API key");
    const std::string hash = crypto::to_hex(crypto::sha256(key));
    // Search with shared locks (this used to take every org's exclusive
    // lock in turn, on every API-key request). A prefix is short, so two keys
    // can share one: a prefix match with the wrong hash is skipped, not
    // treated as a failed login.
    for (const auto& org : registry_.all()) {
        std::string user_id;
        std::string key_id;
        engine::Principal p;
        {
            engine::OrgReadLock lock(*org);
            for (const auth::User& u : org->users.all()) {
                for (const auth::ApiKey& k : u.api_keys) {
                    if (k.prefix != parts[1] || !crypto::constant_time_equals(k.hash, hash)) continue;
                    if (!u.active || !org->active()) throw errors::unauthorized("Invalid API key");
                    user_id = u.id;
                    key_id = k.id;
                    p = principal_for(org, u);
                }
            }
        }
        if (user_id.empty()) continue;
        {
            engine::OrgWriteLock lock(*org);  // briefly, to record the use
            if (auth::User* u = org->users.find(user_id)) {
                for (auth::ApiKey& k : u->api_keys) {
                    if (k.id == key_id) k.last_used_at = timeutil::now_ms();
                }
            }
        }
        p.via_api_key = true;
        return p;
    }
    throw errors::unauthorized("Invalid API key");
}

engine::Principal Authenticator::authenticate(const http::Request& req) const {
    const std::string header = req.headers.get("Authorization");
    if (!header.empty()) {
        const size_t sp = header.find(' ');
        const std::string scheme = header.substr(0, sp);
        const std::string credential = sp == std::string::npos ? std::string() : std::string(str::trim(header.substr(sp + 1)));
        if (str::iequals(scheme, "Bearer") || str::iequals(scheme, "OAuth")) return from_token(credential);
        if (str::iequals(scheme, "ApiKey")) return from_api_key(credential);
        throw errors::unauthorized("Unsupported authorization scheme");
    }
    const std::string sid = cookie_value(req, "sid");
    if (!sid.empty()) return from_token(sid);
    throw errors::unauthorized("Session expired or invalid");
}

bool Authenticator::is_platform_admin(const http::Request& req) const {
    if (settings_.platform_admin_key_sha256.empty()) return false;
    const std::string key = req.headers.get("X-Platform-Admin-Key");
    if (key.empty()) return false;
    return crypto::constant_time_equals(crypto::to_hex(crypto::sha256(key)),
                                        str::to_lower(settings_.platform_admin_key_sha256));
}

void Authenticator::forgot_password(const std::string& username) {
    std::shared_ptr<engine::Org> org = registry_.find_by_username(username);
    if (org == nullptr) return;
    std::string to_address, user_id, org_id;
    const std::string code = reset_code();
    {
        engine::OrgWriteLock lock(*org);
        auth::User* user = org->users.find_by_username(username);
        if (user == nullptr || !user->active) return;
        user->reset_token_hash = crypto::to_hex(crypto::sha256(code));
        user->reset_expires_at = timeutil::now_ms() + settings_.reset_ttl_minutes * timeutil::kMsPerMinute;
        org->save_users();
        to_address = user->email;
        user_id = user->id;
        org_id = org->id();
    }
    // Inside a transaction (a user created in an allOrNone composite), the
    // email goes only if the user really is created.
    engine::after_commit([this, org_id, user_id, to_address, code] {
        outbox_.send(org_id, user_id, to_address, "Reset your TropiCRM password",
                     "Use this code to reset your password: " + code + " (it expires in " +
                         std::to_string(settings_.reset_ttl_minutes) + " minutes)",
                     /*confidential=*/true);
    });
}

void Authenticator::reset_password(const std::string& username, const std::string& token,
                                   const std::string& new_password) {
    std::shared_ptr<engine::Org> org = registry_.find_by_username(username);
    if (org == nullptr) throw errors::bad_request("INVALID_TOKEN", "The reset code is invalid or has expired");
    engine::OrgWriteLock lock(*org);
    auth::User* user = org->users.find_by_username(username);
    if (user == nullptr || user->reset_token_hash.empty() || user->reset_expires_at < timeutil::now_ms() ||
        !crypto::constant_time_equals(crypto::to_hex(crypto::sha256(token)), user->reset_token_hash)) {
        throw errors::bad_request("INVALID_TOKEN", "The reset code is invalid or has expired");
    }
    std::string reason;
    if (!auth::password_meets_policy(new_password, &reason)) throw errors::invalid_field("password", reason);
    auth::set_password(user, new_password, settings_.pbkdf2_iterations);
    user->reset_token_hash.clear();
    user->reset_expires_at = 0;
    org->save_users();
    tokens_.revoke_refresh_for_user(user->id);
}

size_t Authenticator::prune(int64_t now_ms) {
    const int64_t window = int64_t{settings_.lockout_minutes} * timeutil::kMsPerMinute;
    std::lock_guard<std::mutex> lock(mu_);
    size_t dropped = 0;
    for (auto it = failures_.begin(); it != failures_.end();) {
        if (it->second.locked_until <= now_ms && now_ms - it->second.last_failure > window) {
            it = failures_.erase(it);
            ++dropped;
        } else {
            ++it;
        }
    }
    return dropped;
}

size_t Authenticator::tracked_usernames() const {
    std::lock_guard<std::mutex> lock(mu_);
    return failures_.size();
}

void Authenticator::clear_lockout(const std::string& username) {
    std::lock_guard<std::mutex> lock(mu_);
    failures_.erase(str::to_lower(username));
}

std::string Authenticator::create_api_key(engine::Org& org, auth::User* user, const std::string& label) {
    (void)org;
    const std::string prefix = crypto::to_hex(crypto::random_bytes(4));
    const std::string key = "tck_" + prefix + "_" + crypto::to_hex(crypto::random_bytes(24));
    auth::ApiKey k;
    k.id = crypto::to_hex(crypto::random_bytes(8));
    k.prefix = prefix;
    k.hash = crypto::to_hex(crypto::sha256(key));
    k.label = label;
    k.created_at = timeutil::now_ms();
    user->api_keys.push_back(std::move(k));
    return key;
}

}  // namespace tcrm::api
