// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include <algorithm>
#include <shared_mutex>

#include "api/context.hpp"
#include "services/reports.hpp"
#include "util/strutil.hpp"
#include "services/report_subscriptions.hpp"
#include "util/time.hpp"
#include "engine/transaction.hpp"

namespace tcrm::api {
namespace {

services::ReportDef find_report(const engine::Principal& who, const std::string& id) {
    engine::OrgReadLock lock(*who.org);
    for (const services::ReportDef& d : services::load_reports(*who.org)) {
        if (d.id != id) continue;
        if (!d.is_public && d.owner_id != who.user_id && !who.profile.modify_all_data) break;
        return d;
    }
    throw errors::not_found("No such report: " + id);
}

void touch_last_run(engine::Org& org, const std::string& id) {
    engine::OrgWriteLock lock(org);
    std::vector<services::ReportDef> reports = services::load_reports(org);
    for (services::ReportDef& d : reports) {
        if (d.id == id) d.last_run_at = timeutil::now_ms();
    }
    services::store_reports(org, reports);
}

}  // namespace

void register_report_routes(http::Router& r, ApiContext& ctx) {
    const std::string base = "/services/data/v1/analytics/reports";

    r.get(base, authed(ctx, [](http::Request& req) {
              const engine::Principal& who = principal(req);
              engine::OrgReadLock lock(*who.org);
              json::Value records = json::Value::array();
              for (const services::ReportDef& d : services::load_reports(*who.org)) {
                  if (!d.is_public && d.owner_id != who.user_id && !who.profile.modify_all_data) continue;
                  records.push_back(d.to_json());
              }
              json::Value v = json::Value::object();
              v.set("records", std::move(records));
              return json_response(200, v);
          }));

    r.post(base, authed(ctx, [](http::Request& req) {
               const engine::Principal& who = principal(req);
               services::ReportDef def = services::ReportDef::from_json(body_object(req));
               engine::Org& org = *who.org;
               engine::OrgWriteLock lock(org);
               services::validate_report(org, def);
               def.id = new_config_id(org, "00O");
               def.owner_id = who.user_id;
               def.created_at = timeutil::now_ms();
               std::vector<services::ReportDef> reports = services::load_reports(org);
               reports.push_back(def);
               services::store_reports(org, reports);
               return json_response(201, def.to_json());
           }));

    r.get(base + "/{id}", authed(ctx, [](http::Request& req) {
              const engine::Principal& who = principal(req);
              return json_response(200, find_report(who, req.path_param("id")).to_json());
          }));

    r.del(base + "/{id}", authed(ctx, [](http::Request& req) {
              const engine::Principal& who = principal(req);
              engine::Org& org = *who.org;
              engine::OrgWriteLock lock(org);
              std::vector<services::ReportDef> reports = services::load_reports(org);
              auto it = std::find_if(reports.begin(), reports.end(),
                                     [&](const services::ReportDef& d) { return d.id == req.path_param("id"); });
              if (it == reports.end()) throw errors::not_found();
              if (it->owner_id != who.user_id && !who.profile.modify_all_data) throw errors::forbidden();
              reports.erase(it);
              services::store_reports(org, reports);
              // Its subscriptions go with it.
              std::vector<services::ReportSubscription> subs = services::load_subscriptions(org);
              const size_t before = subs.size();
              subs.erase(std::remove_if(subs.begin(), subs.end(),
                                        [&](const services::ReportSubscription& x) {
                                            return x.report_id == req.path_param("id");
                                        }),
                         subs.end());
              if (subs.size() != before) services::store_subscriptions(org, subs);
              return http::Response::no_content();
          }));

    // Subscriptions: the report emailed on a schedule, run as each recipient.
    r.get(base + "/{id}/subscriptions", authed(ctx, [](http::Request& req) {
              const engine::Principal& who = principal(req);
              const services::ReportDef def = find_report(who, req.path_param("id"));
              engine::OrgReadLock lock(*who.org);
              json::Value records = json::Value::array();
              const bool all = who.profile.manage_users || who.profile.modify_all_data;
              for (const services::ReportSubscription& s : services::load_subscriptions(*who.org)) {
                  if (s.report_id != def.id) continue;
                  const bool mine = s.owner_id == who.user_id ||
                                    std::find(s.recipients.begin(), s.recipients.end(), who.user_id) !=
                                        s.recipients.end();
                  if (!all && !mine) continue;
                  json::Value v = s.to_json();
                  v.set("nextRunAt", timeutil::format_datetime(s.next_run_at));
                  v.set("lastRunAt", s.last_run_at ? json::Value(timeutil::format_datetime(s.last_run_at)) : json::Value());
                  records.push_back(std::move(v));
              }
              json::Value out = json::Value::object();
              out.set("records", std::move(records));
              return json_response(200, out);
          }));

    r.post(base + "/{id}/subscriptions", authed(ctx, [](http::Request& req) {
               const engine::Principal& who = principal(req);
               const services::ReportDef def = find_report(who, req.path_param("id"));
               // A subscription mails the report's rows: the same permission
               // as exporting it.
               require(who.profile.export_reports || who.profile.modify_all_data, "export reports");
               services::ReportSubscription sub = services::ReportSubscription::from_json(body_object(req));
               engine::Org& org = *who.org;
               engine::OrgWriteLock lock(org);
               services::validate_subscription(org, who, &sub);
               if (!def.is_public && (sub.recipients.size() > 1 || sub.recipients.front() != who.user_id)) {
                   throw errors::invalid_field("recipients", "Only a public report can be sent to other users");
               }
               sub.id = new_config_id(org, "0Rs");
               sub.report_id = def.id;
               sub.active = true;
               sub.last_run_at = 0;
               std::vector<services::ReportSubscription> subs = services::load_subscriptions(org);
               subs.push_back(sub);
               services::store_subscriptions(org, subs);
               json::Value v = sub.to_json();
               v.set("nextRunAt", timeutil::format_datetime(sub.next_run_at));
               return json_response(201, v);
           }));

    r.del(base + "/{id}/subscriptions/{subId}", authed(ctx, [](http::Request& req) {
              const engine::Principal& who = principal(req);
              engine::Org& org = *who.org;
              engine::OrgWriteLock lock(org);
              std::vector<services::ReportSubscription> subs = services::load_subscriptions(org);
              auto it = std::find_if(subs.begin(), subs.end(), [&](const services::ReportSubscription& s) {
                  return s.id == req.path_param("subId") && s.report_id == req.path_param("id");
              });
              if (it == subs.end()) throw errors::not_found();
              if (it->owner_id != who.user_id && !who.profile.manage_users && !who.profile.modify_all_data) {
                  throw errors::forbidden();
              }
              subs.erase(it);
              services::store_subscriptions(org, subs);
              return http::Response::no_content();
          }));

    // Running a report only reads (under the shared lock, so runs don't block
    // each other), then records when it ran: no transaction needed.
    r.post(base + "/{id}/run", authed(ctx, [](http::Request& req) {
               const engine::Principal& who = principal(req);
               const services::ReportDef def = find_report(who, req.path_param("id"));
               const bool csv = req.query_param("format") == "csv";
               // Before running it: a refused export used to run the report
               // and record it as run anyway.
               if (csv) require(who.profile.export_reports || who.profile.modify_all_data, "export reports");
               json::Value run = services::run_report(who, def);
               touch_last_run(*who.org, def.id);
               if (csv) {
                   http::Response resp = http::Response::text(200, services::report_to_csv(def, run), "text/csv");
                   resp.headers.set("Content-Disposition", "attachment; filename=\"report-" + def.id + ".csv\"");
                   return resp;
               }
               return json_response(200, run);
           }, RequestTxn::Manual));
}

}  // namespace tcrm::api
