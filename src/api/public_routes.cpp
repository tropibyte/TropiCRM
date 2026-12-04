// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include <mutex>
#include <shared_mutex>
#include <sstream>

#include "api/context.hpp"
#include "engine/records.hpp"
#include "util/crypto.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"
#include "util/url.hpp"
#include "engine/transaction.hpp"

namespace tcrm::api {
namespace {

/// /metrics lists every org with its name and usage, so it needs either the
/// platform admin key or the scrape token configured as metrics.token_sha256
/// (sent as "Authorization: Bearer <token>", which Prometheus supports).
void require_metrics_access(ApiContext& ctx, const http::Request& req) {
    if (ctx.auth.is_platform_admin(req)) return;
    const std::string expected = str::to_lower(ctx.config.get("metrics.token_sha256"));
    const std::string header = req.headers.get("Authorization");
    if (!expected.empty() && str::istarts_with(header, "Bearer ")) {
        const std::string token(str::trim(std::string_view(header).substr(7)));
        if (!token.empty() && crypto::constant_time_equals(crypto::to_hex(crypto::sha256(token)), expected)) return;
    }
    throw ApiError(403, "INSUFFICIENT_ACCESS", "Metrics require the metrics token or the platform administrator key");
}

/// Web forms post either form-encoded or JSON bodies.
json::Value form_fields(const http::Request& req) {
    const std::string ctype = str::to_lower(req.headers.get("Content-Type"));
    if (ctype.find("application/json") != std::string::npos) return body_object(req);
    json::Value out = json::Value::object();
    for (const auto& [k, v] : url::parse_query(req.body)) out.set(k, v);
    return out;
}

/// The user web-form records are created as: the org's first active
/// administrator.
std::string default_owner(const engine::Org& org) {
    for (const auth::User& u : org.users.all()) {
        const security::Profile* p = org.profiles.find(u.profile_id);
        if (u.active && p != nullptr && p->modify_all_data) return u.id;
    }
    return {};
}

/// Whether a web form may redirect to `ret_url`: an http(s) URL whose host
/// the org has listed. Anything else would make the public endpoint an open
/// redirect, sending visitors from the org's form to any site at all.
bool return_url_allowed(const engine::Org& org, const std::string& ret_url) {
    url::Url u;
    if (ret_url.empty() || !url::parse_url(ret_url, &u)) return false;
    const std::string host = str::to_lower(u.host);
    for (const std::string& allowed : org.settings.web_form_return_hosts) {
        if (allowed == host) return true;
        if (str::istarts_with(allowed, "*.") && host.size() > allowed.size() - 1 &&
            str::iends_with(host, std::string_view(allowed).substr(1))) {
            return true;
        }
    }
    return false;
}

http::Response web_form(ApiContext& ctx, http::Request& req, const std::string& object) {
    json::Value fields = form_fields(req);
    std::string org_id = req.query_param("oid");
    if (org_id.empty()) org_id = fields.get_string("oid");
    fields.erase("oid");
    const std::string ret_url = fields.get_string("retURL");
    fields.erase("retURL");
    auto org = ctx.registry.find(org_id);
    if (org == nullptr || !org->active()) throw errors::not_found("Unknown organization");
    Record created;
    bool redirect_allowed = false;
    {
        // The lead or case and everything its automation does (assignment,
        // workflow tasks, email) commit together or not at all.
        engine::AtomicScope scope(*org, ctx.records.real_hooks());
        if (!org->settings.web_forms) throw ApiError(403, "WEB_FORMS_DISABLED", "Web forms are disabled for this org");
        redirect_allowed = return_url_allowed(*org, ret_url);
        const meta::ObjectDef* obj = org->schema.object(object);
        const engine::Principal system = engine::Principal::system_for(org, default_owner(*org));
        if (object == "Case") {
            if (fields.contains("email")) {
                fields.set("SuppliedEmail", fields.get_string("email"));
                fields.erase("email");
            }
            if (fields.contains("name")) {
                fields.set("SuppliedName", fields.get_string("name"));
                fields.erase("name");
            }
            if (!fields.contains("Origin")) fields.set("Origin", "Web");
        } else if (!fields.contains("LeadSource")) {
            fields.set("LeadSource", "Web");
        }
        // The record is saved as the system, which may write any field, but
        // the values come from anonymous visitors: they get only the fields
        // a user could set on a new record. (Otherwise a form post could set
        // IsConverted and the Converted* lookups, CreatedById, or pick the
        // owner and skip the assignment rules.)
        std::vector<std::string> refused;
        for (const auto& [key, value] : fields.as_object()) {
            const meta::FieldDef* f = obj->field(key);
            if (f != nullptr && (!f->is_createable() || f->name == "OwnerId" || f->name == "Id")) {
                refused.push_back(f->name);
            }
        }
        if (!refused.empty()) {
            throw errors::bad_request("INVALID_FIELD_FOR_INSERT_UPDATE",
                                      "Web forms can't set: " + str::join(refused, ", "), refused);
        }
        engine::SaveOptions opts;
        opts.allow_duplicates = true;
        created = ctx.records.create_locked(*org, system, *obj, fields, opts);
        scope.commit();
    }
    if (redirect_allowed) {
        http::Response redirect;
        redirect.status = 303;
        redirect.headers.set("Location", ret_url);
        return redirect;
    }
    json::Value v = json::Value::object();
    v.set("success", true);
    v.set("id", created.id);
    return json_response(201, v);
}

std::string label_value(const std::string& s) {
    return str::replace_all(str::replace_all(s, "\\", "\\\\"), "\n", "\\n");
}

}  // namespace

void register_public_routes(http::Router& r, ApiContext& ctx) {
    r.post("/services/web2lead", [&ctx](http::Request& req) { return web_form(ctx, req, "Lead"); });
    r.post("/services/web2case", [&ctx](http::Request& req) { return web_form(ctx, req, "Case"); });

    // Prometheus exposition for the operations dashboard.
    r.get("/metrics", [&ctx](http::Request& req) {
        require_metrics_access(ctx, req);
        std::ostringstream out;
        out << "# HELP tropicrm_http_responses_total HTTP responses by status class.\n"
            << "# TYPE tropicrm_http_responses_total counter\n"
            << "tropicrm_http_responses_total{class=\"2xx\"} " << ctx.metrics.responses_2xx.load() << "\n"
            << "tropicrm_http_responses_total{class=\"3xx\"} " << ctx.metrics.responses_3xx.load() << "\n"
            << "tropicrm_http_responses_total{class=\"4xx\"} " << ctx.metrics.responses_4xx.load() << "\n"
            << "tropicrm_http_responses_total{class=\"5xx\"} " << ctx.metrics.responses_5xx.load() << "\n"
            << "# HELP tropicrm_http_latency_ms_total Sum of request latencies.\n"
            << "# TYPE tropicrm_http_latency_ms_total counter\n"
            << "tropicrm_http_latency_ms_total " << ctx.metrics.total_latency_ms.load() << "\n"
            << "# HELP tropicrm_query_cursors_open Open query cursors.\n"
            << "# TYPE tropicrm_query_cursors_open gauge\n"
            << "tropicrm_query_cursors_open " << ctx.cursors.open_cursors() << "\n"
            << "# HELP tropicrm_webhooks_pending Webhook deliveries waiting to be sent.\n"
            << "# TYPE tropicrm_webhooks_pending gauge\n"
            << "tropicrm_webhooks_pending " << ctx.webhooks.pending() << "\n"
            << "# HELP tropicrm_org_api_calls_today API calls per org today.\n"
            << "# TYPE tropicrm_org_api_calls_today gauge\n";
        std::ostringstream users, records;
        const int64_t today = timeutil::today_utc();
        for (const auto& org : ctx.registry.all()) {
            engine::OrgReadLock lock(*org);  // the name can be changed concurrently
            const std::string labels =
                "{org_id=\"" + org->id() + "\",org_name=\"" + label_value(org->name()) + "\"}";
            out << "tropicrm_org_api_calls_today" << labels << " " << org->usage.calls_on(today) << "\n";
            users << "tropicrm_org_users" << labels << " " << org->users.size() << "\n";
            size_t n = 0;
            for (const std::string& t : org->db.table_names()) n += org->db.find_table(t)->size();
            records << "tropicrm_org_records" << labels << " " << n << "\n";
        }
        out << "# HELP tropicrm_org_users Users per org.\n# TYPE tropicrm_org_users gauge\n" << users.str();
        out << "# HELP tropicrm_org_records Stored records per org.\n# TYPE tropicrm_org_records gauge\n" << records.str();
        return http::Response::text(200, out.str(), "text/plain; version=0.0.4");
    });
}

}  // namespace tcrm::api
