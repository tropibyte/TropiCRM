// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Change data capture: choosing the captured objects, and reading the
// event stream by replay id.

#include <algorithm>
#include <mutex>
#include <set>
#include <shared_mutex>

#include "api/context.hpp"
#include "engine/transaction.hpp"
#include "util/strutil.hpp"

namespace tcrm::api {

void register_cdc_routes(http::Router& r, ApiContext& ctx) {
    const std::string setup = "/services/data/v1/tooling/changeDataCapture";

    r.get(setup, authed(ctx, [](http::Request& req) {
              const engine::Principal& who = principal(req);
              require(who.profile.view_setup || who.profile.customize_application, "view setup");
              engine::OrgReadLock lock(*who.org);
              json::Value list = json::Value::array();
              for (const std::string& e : services::captured_entities(*who.org)) list.push_back(e);
              json::Value v = json::Value::object();
              v.set("entities", std::move(list));
              return json_response(200, v);
          }));

    r.put(setup, authed(ctx, [&ctx](http::Request& req) {
              const engine::Principal& who = principal(req);
              require(who.profile.customize_application || who.profile.modify_all_data, "customize the application");
              const json::Value body = body_object(req);
              const json::Value* list = body.find("entities");
              if (list == nullptr || !list->is_array()) throw errors::invalid_field("entities", "entities must be a list");
              engine::Org& org = *who.org;
              engine::OrgWriteLock lock(org);
              std::vector<std::string> entities;
              for (const json::Value& e : list->as_array()) {
                  const meta::ObjectDef* obj = e.is_string() ? org.schema.object(e.as_string()) : nullptr;
                  if (obj == nullptr) {
                      throw errors::invalid_field("entities", "No such object " + (e.is_string() ? e.as_string() : e.dump()));
                  }
                  if (std::find(entities.begin(), entities.end(), obj->name) == entities.end()) entities.push_back(obj->name);
              }
              if (entities.size() > 100) throw errors::invalid_field("entities", "At most 100 objects");
              services::set_captured_entities(org, entities);
              audit(ctx, who, "Change Data Capture", "Selected objects", str::join(entities, ", "));
              json::Value out = json::Value::array();
              for (const std::string& e : entities) out.push_back(e);
              json::Value v = json::Value::object();
              v.set("entities", std::move(out));
              return json_response(200, v);
          }));

    // Events carry field values whatever the record's sharing, like an
    // export: View All Data.
    r.get("/services/data/v1/cdc/events", authed(ctx, [&ctx](http::Request& req) {
              const engine::Principal& who = principal(req);
              require(who.profile.view_all_data || who.profile.modify_all_data, "read change events (View All Data)");
              int64_t after = -1;
              if (!req.query_param("replayId").empty() && !str::parse_int64(req.query_param("replayId"), &after)) {
                  throw errors::invalid_field("replayId", "replayId must be a number");
              }
              if (after < -2) throw errors::invalid_field("replayId", "replayId must be -2, -1 or a replay id");
              int64_t limit = 200;
              if (!req.query_param("limit").empty() &&
                  (!str::parse_int64(req.query_param("limit"), &limit) || limit < 1 || limit > 2000)) {
                  throw errors::invalid_field("limit", "limit must be 1-2000");
              }
              int64_t wait_s = 0;
              if (!req.query_param("wait").empty() &&
                  (!str::parse_int64(req.query_param("wait"), &wait_s) || wait_s < 0 || wait_s > 25)) {
                  throw errors::invalid_field("wait", "wait must be 0-25 seconds");
              }
              std::set<std::string> entities;
              for (const std::string& e : str::split_trimmed(req.query_param("entities"), ',')) {
                  if (!e.empty()) entities.insert(str::to_lower(e));
              }
              services::ChangeEventService::Page page;
              if (!ctx.changes.read(who.org->id(), after, static_cast<size_t>(limit), entities,
                                    static_cast<int>(wait_s * 1000), &page)) {
                  throw ApiError(410, "REPLAY_ID_UNAVAILABLE",
                                 "Events after replay id " + std::to_string(after) +
                                     " are no longer kept; read from replayId=-2 after resynchronizing");
              }
              json::Value events = json::Value::array();
              for (json::Value& e : page.events) {
                  e.erase("commitTimestampMs");
                  events.push_back(std::move(e));
              }
              json::Value v = json::Value::object();
              v.set("events", std::move(events));
              v.set("earliestReplayId", page.earliest);
              v.set("latestReplayId", page.latest);
              return json_response(200, v);
          }));
}

}  // namespace tcrm::api
