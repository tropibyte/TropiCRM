// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Quote-to-cash actions: sync a quote, turn it into an order, activate the
// order, renew a contract, and render or save a quote document.

#include "api/context.hpp"
#include "engine/commerce.hpp"
#include "engine/records.hpp"
#include "engine/transaction.hpp"
#include "util/crypto.hpp"

namespace tcrm::api {

void register_commerce_routes(http::Router& r, ApiContext& ctx) {
    const std::string actions = std::string(engine::kApiBase) + "/actions";

    r.post(actions + "/quotes/{id}/sync", authed(ctx, [&ctx](http::Request& req) {
               const engine::QuoteSyncResult res = engine::sync_quote(ctx.records, principal(req), req.path_param("id"));
               json::Value v = json::Value::object();
               v.set("success", true);
               v.set("opportunityId", res.opportunity_id);
               v.set("lineItems", res.lines);
               return json_response(200, v);
           }));

    r.post(actions + "/quotes/{id}/createOrder", authed(ctx, [&ctx](http::Request& req) {
               const json::Value body = req.body.empty() ? json::Value::object() : body_object(req);
               const std::string order_id = engine::create_order_from_quote(ctx.records, principal(req),
                                                                            req.path_param("id"),
                                                                            body.get_string("effectiveDate"));
               json::Value v = json::Value::object();
               v.set("success", true);
               v.set("orderId", order_id);
               return json_response(201, v);
           }));

    r.post(actions + "/orders/{id}/activate", authed(ctx, [&ctx](http::Request& req) {
               engine::activate_order(ctx.records, principal(req), req.path_param("id"));
               json::Value v = json::Value::object();
               v.set("success", true);
               return json_response(200, v);
           }));

    r.post(actions + "/contracts/{id}/renew", authed(ctx, [&ctx](http::Request& req) {
               const json::Value body = req.body.empty() ? json::Value::object() : body_object(req);
               const std::string id = engine::renew_contract(ctx.records, principal(req), req.path_param("id"),
                                                             body.get_int("contractTerm", 0));
               json::Value v = json::Value::object();
               v.set("success", true);
               v.set("contractId", id);
               return json_response(201, v);
           }));

    // The quote as an HTML page, or saved as an attachment on the quote.
    const std::string document = std::string(engine::kApiBase) + "/sobjects/Quote/{id}/document";
    r.get(document, authed(ctx, [](http::Request& req) {
              const engine::Principal& who = principal(req);
              engine::OrgReadLock lock(*who.org);
              return http::Response::text(200, engine::render_quote_document(*who.org, who, req.path_param("id")),
                                          "text/html; charset=utf-8");
          }));

    r.post(document, authed(ctx, [&ctx](http::Request& req) {
               const engine::Principal& who = principal(req);
               std::string html;
               std::string quote_id;
               std::string number;
               {
                   engine::OrgReadLock lock(*who.org);
                   html = engine::render_quote_document(*who.org, who, req.path_param("id"));
                   std::optional<Record> q = engine::load_record(*who.org, req.path_param("id"));
                   quote_id = q->id;
                   number = q->text("QuoteNumber");
               }
               json::Value fields = json::Value::object();
               fields.set("Name", "Quote " + number + ".html");
               fields.set("ParentId", quote_id);
               fields.set("ContentType", "text/html");
               Record att = ctx.records.create(who, "Attachment", fields);
               const std::string key = ctx.files.save(who.org->id(), att.id, number + ".html", html);
               engine::undo_on_rollback([&ctx, org_id = who.org->id(), key] { ctx.files.remove(org_id, key); });
               {
                   engine::OrgWriteLock lock(*who.org);
                   att.set("_StorageKey", FieldValue::string(key));
                   att.set("BodyLength", FieldValue::number(static_cast<double>(html.size())));
                   att.set("ContentHash", FieldValue::string(crypto::to_hex(crypto::sha256(html))));
                   who.org->db.put(att);
               }
               json::Value v = json::Value::object();
               v.set("success", true);
               v.set("attachmentId", att.id);
               return json_response(201, v);
           }));
}

}  // namespace tcrm::api
