// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Queues: setting them up, and members taking records from them.

#include <algorithm>
#include <mutex>
#include <shared_mutex>

#include "api/context.hpp"
#include "engine/records.hpp"
#include "engine/transaction.hpp"
#include "util/strutil.hpp"

namespace tcrm::api {
namespace {

void require_manage_queues(const engine::Principal& who) {
    require(who.profile.manage_users || who.profile.customize_application || who.profile.modify_all_data,
            "manage queues");
}

/// Fills `q` from a request body (only the keys present), checking them.
void apply_queue(const engine::Org& org, const json::Value& body, engine::Queue* q) {
    if (body.contains("name")) q->name = std::string(str::trim(body.get_string("name")));
    if (q->name.empty()) throw errors::invalid_field("name", "A queue needs a name");
    for (const engine::Queue& other : org.queues) {
        if (other.id != q->id && str::iequals(other.name, q->name)) {
            throw errors::invalid_field("name", "There is already a queue named " + q->name);
        }
    }
    if (const json::Value* objs = body.find("objects")) {
        if (!objs->is_array()) throw errors::invalid_field("objects", "objects must be a list");
        q->objects.clear();
        for (const json::Value& o : objs->as_array()) {
            const meta::ObjectDef* obj = o.is_string() ? org.schema.object(o.as_string()) : nullptr;
            // As in Salesforce: the objects whose work is handed out from a pool.
            const bool queueable = obj != nullptr && obj->field("OwnerId") != nullptr &&
                                   (obj->custom || obj->name == "Lead" || obj->name == "Case" || obj->name == "Order");
            if (!queueable) {
                throw errors::invalid_field("objects", "Queues can own Leads, Cases, Orders and custom objects, not " +
                                                           (o.is_string() ? o.as_string() : o.dump()));
            }
            if (!q->supports(obj->name)) q->objects.push_back(obj->name);
        }
    }
    if (q->objects.empty()) throw errors::invalid_field("objects", "A queue needs at least one object");
    if (const json::Value* members = body.find("memberIds")) {
        if (!members->is_array()) throw errors::invalid_field("memberIds", "memberIds must be a list");
        q->member_ids.clear();
        for (const json::Value& m : members->as_array()) {
            const auth::User* u = m.is_string() ? org.users.find(m.as_string()) : nullptr;
            if (u == nullptr || !u->active) {
                throw errors::invalid_field("memberIds", "No such active user " + (m.is_string() ? m.as_string() : m.dump()));
            }
            if (!q->has_member(u->id)) q->member_ids.push_back(u->id);
        }
    }
    if (q->member_ids.size() > 500) throw errors::invalid_field("memberIds", "At most 500 members");
    if (body.contains("notifyMembers")) q->notify_members = body.get_bool("notifyMembers", true);
}

json::Value queue_json(const engine::Org& org, const engine::Queue& q) {
    json::Value v = q.to_json();
    size_t owned = 0;
    for (const std::string& object : q.objects) {
        const storage::Table* t = org.db.find_table(object);
        if (t == nullptr) continue;
        for (const auto& [id, r] : t->rows()) owned += !r.is_deleted() && r.owner_id() == q.id ? 1 : 0;
    }
    v.set("recordCount", owned);
    return v;
}

engine::Queue& find_queue(engine::Org& org, const std::string& id) {
    for (engine::Queue& q : org.queues) {
        if (org.find_queue(id) == &q) return q;
    }
    throw errors::not_found("No such queue: " + id);
}

}  // namespace

void register_queue_routes(http::Router& r, ApiContext& ctx) {
    const std::string base = "/services/data/v1/tooling/queues";

    // Anyone can list queues (to pick one as an owner); members are ids.
    r.get(base, authed(ctx, [](http::Request& req) {
              const engine::Principal& who = principal(req);
              engine::OrgReadLock lock(*who.org);
              json::Value records = json::Value::array();
              for (const engine::Queue& q : who.org->queues) records.push_back(queue_json(*who.org, q));
              json::Value v = json::Value::object();
              v.set("records", std::move(records));
              return json_response(200, v);
          }));

    r.post(base, authed(ctx, [&ctx](http::Request& req) {
               const engine::Principal& who = principal(req);
               require_manage_queues(who);
               const json::Value body = body_object(req);
               engine::Org& org = *who.org;
               engine::OrgWriteLock lock(org);
               if (org.queues.size() >= 200) throw errors::limit_exceeded("At most 200 queues");
               engine::Queue q;
               q.id = new_config_id(org, "00G");
               apply_queue(org, body, &q);
               org.queues.push_back(q);
               org.save_queues();
               audit(ctx, who, "Manage Users", "Created queue", q.name);
               return json_response(201, queue_json(org, q));
           }));

    r.patch(base + "/{id}", authed(ctx, [&ctx](http::Request& req) {
                const engine::Principal& who = principal(req);
                require_manage_queues(who);
                const json::Value body = body_object(req);
                engine::Org& org = *who.org;
                engine::OrgWriteLock lock(org);
                engine::Queue& q = find_queue(org, req.path_param("id"));
                engine::Queue updated = q;
                apply_queue(org, body, &updated);
                // Records it owns must stay ownable.
                for (const std::string& object : q.objects) {
                    if (updated.supports(object)) continue;
                    const storage::Table* t = org.db.find_table(object);
                    if (t == nullptr) continue;
                    for (const auto& [id, rec] : t->rows()) {
                        if (!rec.is_deleted() && rec.owner_id() == q.id) {
                            throw errors::invalid_field("objects", "The queue still owns " + object + " records");
                        }
                    }
                }
                q = updated;
                org.save_queues();
                audit(ctx, who, "Manage Users", "Changed queue", q.name);
                return json_response(200, queue_json(org, q));
            }));

    r.del(base + "/{id}", authed(ctx, [&ctx](http::Request& req) {
              const engine::Principal& who = principal(req);
              require_manage_queues(who);
              engine::Org& org = *who.org;
              engine::OrgWriteLock lock(org);
              const engine::Queue& q = find_queue(org, req.path_param("id"));
              const std::string id = q.id;
              const std::string name = q.name;
              for (const std::string& object : q.objects) {
                  const storage::Table* t = org.db.find_table(object);
                  if (t == nullptr) continue;
                  for (const auto& [rid, rec] : t->rows()) {
                      // Recycle-bin records too: undeleting one would bring
                      // back an owner that no longer exists.
                      if (rec.owner_id() == id) {
                          throw errors::bad_request("DELETE_FAILED", "Queue " + name +
                                                                         " still owns records; reassign them first");
                      }
                  }
              }
              for (const engine::AssignmentRule& rule : org.automation.assignment_rules) {
                  if (std::find(rule.user_ids.begin(), rule.user_ids.end(), id) != rule.user_ids.end()) {
                      throw errors::bad_request("DELETE_FAILED", "Assignment rule " + rule.name + " assigns to this queue");
                  }
              }
              org.queues.erase(std::remove_if(org.queues.begin(), org.queues.end(),
                                              [&](const engine::Queue& x) { return x.id == id; }),
                               org.queues.end());
              org.save_queues();
              audit(ctx, who, "Manage Users", "Deleted queue", name);
              return http::Response::no_content();
          }));

    // A member takes records from the queue: they become the owner. All of
    // them or none.
    r.post(std::string(engine::kApiBase) + "/actions/queues/{id}/accept", authed(ctx, [&ctx](http::Request& req) {
               const engine::Principal& who = principal(req);
               const json::Value body = body_object(req);
               const json::Value* ids = body.find("recordIds");
               if (ids == nullptr || !ids->is_array() || ids->empty()) {
                   throw errors::invalid_field("recordIds", "recordIds must list the records to accept");
               }
               if (ids->size() > 200) throw errors::invalid_field("recordIds", "At most 200 records at a time");
               engine::Org& org = *who.org;
               engine::OrgWriteLock lock(org);
               const engine::Queue* q = org.find_queue(req.path_param("id"));
               if (q == nullptr) throw errors::not_found("No such queue");
               if (!q->has_member(who.user_id)) throw errors::forbidden("Only members of " + q->name + " can accept its records");
               const std::string queue_id = q->id;
               json::Value accepted = json::Value::array();
               for (const json::Value& jid : ids->as_array()) {
                   const std::string rid = jid.is_string() ? jid.as_string() : std::string();
                   const meta::ObjectDef* obj = nullptr;
                   const std::optional<Record> rec = engine::load_record(org, rid, &obj);
                   if (!rec || rec->is_deleted() || obj == nullptr || rec->owner_id() != queue_id) {
                       throw errors::bad_request("NOT_IN_QUEUE", rid + " isn't in the queue (someone may have taken it)");
                   }
                   json::Value upd = json::Value::object();
                   upd.set("OwnerId", who.user_id);
                   engine::SaveOptions opts;
                   opts.allow_duplicates = true;
                   ctx.records.update_locked(org, who, *obj, rec->id, upd, opts);
                   accepted.push_back(rec->id);
               }
               json::Value v = json::Value::object();
               v.set("success", true);
               v.set("accepted", std::move(accepted));
               return json_response(200, v);
           }));
}

}  // namespace tcrm::api
