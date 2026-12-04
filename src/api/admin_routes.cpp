// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <string>

#include "api/context.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"
#include "engine/transaction.hpp"

namespace tcrm::api {
namespace {

void require_platform(ApiContext& ctx, const http::Request& req) {
    if (!ctx.auth.is_platform_admin(req)) throw ApiError(403, "INSUFFICIENT_ACCESS", "Platform administrator key required");
}

std::shared_ptr<engine::Org> require_org(ApiContext& ctx, const std::string& id) {
    auto org = ctx.registry.find(id);
    if (org == nullptr) throw errors::not_found("No such org: " + id);
    return org;
}

/// Support tooling is available to platform operators, and to org admins who
/// can manage users -- for their own org only. Returns the org named by the
/// {orgId} path parameter; throws 403 for anyone else.
std::shared_ptr<engine::Org> support_org(ApiContext& ctx, http::Request& req) {
    if (ctx.auth.is_platform_admin(req)) return require_org(ctx, req.path_param("orgId"));
    engine::Principal who = ctx.auth.authenticate(req);
    const bool own_org = ctx.registry.find(req.path_param("orgId")) == who.org;
    if (!who.profile.manage_users || !own_org) throw errors::forbidden("Support tools require Manage Users");
    std::shared_ptr<engine::Org> org = who.org;
    req.auth = std::move(who);
    return org;
}

json::Value org_summary(engine::Org& org) {
    engine::OrgReadLock lock(org);
    json::Value v = json::Value::object();
    v.set("id", org.id());
    v.set("name", org.name());
    v.set("active", org.active());
    v.set("createdDate", timeutil::format_datetime(org.created_at()));
    v.set("users", org.users.size());
    v.set("apiCallsToday", static_cast<int64_t>(org.usage.calls_on(timeutil::today_utc())));
    v.set("apiCallsPerDay", org.settings.api_calls_per_day);
    v.set("approximateBytes", static_cast<int64_t>(org.db.approximate_bytes()));
    v.set("logEntries", static_cast<int64_t>(org.db.log_entries()));
    return v;
}

}  // namespace

void register_admin_routes(http::Router& r, ApiContext& ctx) {
    const std::string base = "/services/admin/v1";

    r.get(base + "/orgs", [&ctx](http::Request& req) {
        require_platform(ctx, req);
        json::Value records = json::Value::array();
        for (const auto& org : ctx.registry.all()) records.push_back(org_summary(*org));
        json::Value v = json::Value::object();
        v.set("records", std::move(records));
        return json_response(200, v);
    });

    r.post(base + "/orgs", [&ctx](http::Request& req) {
        require_platform(ctx, req);
        const json::Value body = body_object(req);
        engine::OrgRegistry::NewOrg spec;
        spec.name = body.get_string("name");
        spec.admin_username = body.get_string("adminUsername");
        spec.admin_first_name = body.get_string("adminFirstName");
        spec.admin_last_name = body.get_string("adminLastName", "Admin");
        spec.admin_email = body.get_string("adminEmail", spec.admin_username);
        spec.admin_password = body.get_string("adminPassword");
        spec.timezone = body.get_string("timezone");
        spec.currency = body.get_string("currency");
        auto org = ctx.registry.create(spec);
        return json_response(201, org_summary(*org));
    });

    r.patch(base + "/orgs/{orgId}", [&ctx](http::Request& req) {
        require_platform(ctx, req);
        auto org = require_org(ctx, req.path_param("orgId"));
        const json::Value body = body_object(req);
        // Read every value before changing anything: a bad value for a later
        // field used to leave the earlier ones (active, name) saved, or
        // changed in memory only.
        std::optional<bool> active;
        std::optional<std::string> name;
        std::optional<int64_t> api_calls;
        std::optional<int64_t> storage_mb;
        if (body.contains("active")) active = body.get_bool("active");
        if (body.contains("name")) name = body.get_string("name");
        if (body.contains("apiCallsPerDay")) api_calls = body.get_int("apiCallsPerDay");
        if (body.contains("storageMb")) storage_mb = body.get_int("storageMb");
        {
            engine::AtomicScope scope(*org, ctx.records.real_hooks());
            if (active) org->set_active(*active);
            if (name) org->set_name(*name);
            if (api_calls) org->settings.api_calls_per_day = *api_calls;
            if (storage_mb) org->settings.storage_mb = *storage_mb;
            org->save_settings();
            scope.commit();
        }
        return json_response(200, org_summary(*org));
    });

    r.get(base + "/orgs/{orgId}/users", [&ctx](http::Request& req) {
        auto org = support_org(ctx, req);
        engine::OrgReadLock lock(*org);
        json::Value records = json::Value::array();
        for (const auth::User& u : org->users.all()) {
            json::Value v = json::Value::object();
            v.set("id", u.id);
            v.set("username", u.username);
            v.set("name", u.full_name());
            v.set("email", u.email);
            v.set("active", u.active);
            const security::Profile* p = org->profiles.find(u.profile_id);
            v.set("profile", p ? p->name : "");
            v.set("lastLoginDate", u.last_login_at ? timeutil::format_datetime(u.last_login_at) : "");
            records.push_back(std::move(v));
        }
        json::Value v = json::Value::object();
        v.set("records", std::move(records));
        return json_response(200, v);
    });

    // Support: set a temporary password for a locked-out user.
    r.post(base + "/orgs/{orgId}/users/{userId}/password", [&ctx](http::Request& req) {
        auto org = support_org(ctx, req);
        const json::Value body = body_object(req);
        const std::string password = body.get_string("temporaryPassword");
        std::string reason;
        if (!auth::password_meets_policy(password, &reason)) throw errors::invalid_field("temporaryPassword", reason);
        std::string username;
        {
            engine::AtomicScope scope(*org, ctx.records.real_hooks());
            auth::User* u = org->users.find(req.path_param("userId"));
            if (u == nullptr) throw errors::not_found("No such user");
            auth::set_password(u, password, ctx.auth.settings().pbkdf2_iterations);
            u->failed_logins = 0;
            u->locked_until = 0;
            org->save_users();
            engine::after_commit([&ctx, id = u->id] { ctx.tokens.revoke_refresh_for_user(id); });
            username = u->username;
            scope.commit();
        }
        // The lockout that actually blocks logins is the authenticator's;
        // without this the user stayed locked out despite the new password.
        ctx.auth.clear_lockout(username);
        json::Value v = json::Value::object();
        v.set("success", true);
        return json_response(200, v);
    });

    r.post(base + "/snapshot", [&ctx](http::Request& req) {
        require_platform(ctx, req);
        ctx.registry.snapshot_if_needed(0);
        json::Value v = json::Value::object();
        v.set("success", true);
        return json_response(200, v);
    });

    r.get(base + "/stats", [&ctx](http::Request& req) {
        require_platform(ctx, req);
        json::Value v = json::Value::object();
        v.set("orgs", ctx.registry.all().size());
        v.set("openQueryCursors", ctx.cursors.open_cursors());
        v.set("pendingWebhooks", ctx.webhooks.pending());
        v.set("describeCacheEntries", ctx.describe_cache.size());
        v.set("uptimeSeconds", (timeutil::now_ms() - ctx.started_at) / 1000);
        return json_response(200, v);
    });
}

}  // namespace tcrm::api
