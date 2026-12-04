// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include <algorithm>
#include <map>
#include <optional>

#include "api/context.hpp"
#include "engine/transaction.hpp"
#include "util/strutil.hpp"

namespace tcrm::api {
namespace {

constexpr size_t kMaxCompositeRequests = 25;

int64_t batch_size(const http::Request& req) {
    const std::string opts = req.headers.get("Sforce-Query-Options");
    const size_t at = opts.find("batchSize=");
    if (at == std::string::npos) return 2000;
    int64_t n = 0;
    const std::string_view rest = std::string_view(opts).substr(at + 10);
    if (!str::parse_int64(rest.substr(0, rest.find_first_of(", ;")), &n)) return 2000;
    return std::clamp<int64_t>(n, 200, 2000);
}

/// Replaces @{ref.field} with values from earlier composite responses.
std::string substitute_refs(const std::string& text, const std::map<std::string, json::Value>& results) {
    std::string out;
    size_t pos = 0;
    while (true) {
        const size_t start = text.find("@{", pos);
        if (start == std::string::npos) {
            out.append(text, pos, std::string::npos);
            return out;
        }
        const size_t end = text.find('}', start);
        if (end == std::string::npos) {
            out.append(text, pos, std::string::npos);
            return out;
        }
        out.append(text, pos, start - pos);
        const std::string expr = text.substr(start + 2, end - start - 2);
        const size_t dot = expr.find('.');
        const std::string ref = expr.substr(0, dot);
        auto it = results.find(ref);
        if (it == results.end() || dot == std::string::npos) {
            throw errors::bad_request("INVALID_REFERENCE", "Unknown reference " + expr);
        }
        const json::Value* v = &it->second;
        for (const std::string& part : str::split(expr.substr(dot + 1), '.')) {
            v = v->find(part);
            if (v == nullptr) throw errors::bad_request("INVALID_REFERENCE", "Unknown reference " + expr);
        }
        out += v->is_string() ? v->as_string() : v->dump();
        pos = end + 1;
    }
}

/// Substitutes references inside a subrequest body. Only string values are
/// templates, and each is replaced as a value: pasting referenced text into
/// the body's JSON source let a value containing a quote ("x", "OwnerId":
/// "...") add fields to the request -- data from one record, written by
/// someone else, turning into fields set with the caller's permissions.
json::Value substitute_body_refs(const json::Value& body, const std::map<std::string, json::Value>& results) {
    switch (body.type()) {
        case json::Value::Type::String:
            if (body.as_string().find("@{") == std::string::npos) return body;
            return json::Value(substitute_refs(body.as_string(), results));
        case json::Value::Type::Array: {
            json::Value out = json::Value::array();
            for (const json::Value& item : body.as_array()) out.push_back(substitute_body_refs(item, results));
            return out;
        }
        case json::Value::Type::Object: {
            json::Value out = json::Value::object();
            for (const auto& [k, v] : body.as_object()) out.set(k, substitute_body_refs(v, results));
            return out;
        }
        default: return body;
    }
}

}  // namespace

void register_query_routes(http::Router& r, ApiContext& ctx) {
    auto run_query = [&ctx](http::Request& req, bool include_deleted) {
        const engine::Principal& who = principal(req);
        const std::string q = req.query_param("q");
        if (str::trim(q).empty()) throw errors::malformed_query("Use the q parameter to send a query");
        query::ExecOptions opts;
        opts.batch_size = batch_size(req);
        opts.include_deleted = include_deleted;
        return json_response(200, query::execute(q, who, opts, &ctx.cursors).to_json());
    };

    r.get("/services/data/v1/query", authed(ctx, [run_query](http::Request& req) { return run_query(req, false); }));
    r.get("/services/data/v1/queryAll", authed(ctx, [run_query](http::Request& req) { return run_query(req, true); }));

    r.get("/services/data/v1/query/{cursor}", authed(ctx, [&ctx](http::Request& req) {
              const engine::Principal& who = principal(req);
              query::QueryResult result;
              if (!ctx.cursors.next(req.path_param("cursor"), who.org->id(), who.user_id, batch_size(req), &result)) {
                  throw ApiError(400, "INVALID_QUERY_LOCATOR", "invalid query locator");
              }
              return json_response(200, result.to_json());
          }));

    r.get("/services/data/v1/search", authed(ctx, [&ctx](http::Request& req) {
              const engine::Principal& who = principal(req);
              services::SearchService::Options opts;
              opts.query = req.query_param("q");
              for (const std::string& o : str::split_trimmed(req.query_param("objects"), ',')) opts.objects.insert(o);
              int64_t limit = 25;
              if (req.has_query_param("limit") && str::parse_int64(req.query_param("limit"), &limit)) {
                  opts.limit = static_cast<size_t>(std::clamp<int64_t>(limit, 1, 200));
              }
              return json_response(200, ctx.search.search(who, opts));
          }));

    r.post("/services/data/v1/composite", authed(ctx, [&ctx](http::Request& req) {
               const json::Value body = body_object(req);
               const json::Value& subs = body.at("compositeRequest");
               if (!subs.is_array() || subs.empty()) {
                   throw errors::bad_request("INVALID_INPUT", "compositeRequest must be a non-empty array");
               }
               if (subs.size() > kMaxCompositeRequests) {
                   throw errors::bad_request("LIMIT_EXCEEDED", "A composite request can have at most 25 subrequests");
               }
               const bool all_or_none = body.get_bool("allOrNone");
               const engine::Principal& who = principal(req);
               // allOrNone: one transaction for every subrequest. It holds
               // the org's exclusive lock throughout (nobody sees a partial
               // result) and is rolled back -- records, configuration,
               // workflow effects -- if any subrequest fails. Webhooks, email
               // and search indexing happen only once it commits.
               std::optional<engine::OrgTransaction> txn;
               if (all_or_none) txn.emplace(*who.org, ctx.records.real_hooks());
               auto halted = [] {
                   json::Value err = json::Value::array();
                   json::Value e = json::Value::object();
                   e.set("errorCode", "PROCESSING_HALTED");
                   e.set("message", "The transaction was rolled back since another operation in the same "
                                    "transaction failed.");
                   err.push_back(std::move(e));
                   return err;
               };
               std::map<std::string, json::Value> results;
               json::Value responses = json::Value::array();
               bool failed = false;
               for (const json::Value& sub : subs.as_array()) {
                   const std::string ref = sub.get_string("referenceId");
                   json::Value entry = json::Value::object();
                   entry.set("referenceId", ref);
                   if (failed && all_or_none) {
                       entry.set("httpStatusCode", 400);
                       entry.set("body", halted());
                       responses.push_back(std::move(entry));
                       continue;
                   }
                   http::Request inner;
                   inner.method_text = str::to_upper(sub.get_string("method", "GET"));
                   inner.method = http::parse_method(inner.method_text);
                   inner.target = substitute_refs(sub.get_string("url"), results);
                   const size_t q = inner.target.find('?');
                   inner.path = inner.target.substr(0, q);
                   if (q != std::string::npos) {
                       inner.query_string = inner.target.substr(q + 1);
                       inner.query = url::parse_query(inner.query_string);
                   }
                   if (const json::Value* b = sub.find("body")) inner.body = substitute_body_refs(*b, results).dump();
                   inner.headers = req.headers;
                   inner.headers.set("Content-Type", "application/json");
                   inner.remote_addr = req.remote_addr;
                   inner.request_id = req.request_id + "." + ref;
                   inner.auth = who;  // authed() uses it rather than authenticating again

                   http::Response resp;
                   try {
                       http::Router::Match m = ctx.router.match(inner);
                       if (m.handler == nullptr) throw errors::not_found("No such resource: " + inner.path);
                       if (inner.path.rfind("/services/data/", 0) != 0) {
                           throw errors::bad_request("INVALID_INPUT", "Only data API resources are allowed in composite");
                       }
                       // A composite inside a composite multiplies the work of
                       // one request by 25 per level.
                       if (str::istarts_with(inner.path, "/services/data/v1/composite")) {
                           throw errors::bad_request("INVALID_INPUT", "Composite requests can't be nested");
                       }
                       // Bulk jobs are processed in the background after the
                       // request, so they can't be part of its transaction.
                       if (all_or_none && str::istarts_with(inner.path, "/services/data/v1/jobs/")) {
                           throw errors::bad_request("INVALID_INPUT", "Bulk jobs can't be used in an allOrNone composite");
                       }
                       resp = (*m.handler)(inner);
                   } catch (const ApiError& e) {
                       resp = error_response(e);
                   } catch (const json::ParseError& e) {
                       resp = error_response(errors::bad_request("JSON_PARSER_ERROR", e.what()));
                   } catch (const json::TypeError& e) {
                       resp = error_response(errors::bad_request("JSON_PARSER_ERROR", e.what()));
                   } catch (const std::exception& e) {
                       resp = error_response(errors::internal(std::string("An unexpected error occurred: ") + e.what()));
                   }
                   json::Value rbody;
                   if (!resp.body.empty()) json::try_parse(resp.body, &rbody);
                   entry.set("httpStatusCode", resp.status);
                   entry.set("body", rbody);
                   if (resp.status >= 400) failed = true;
                   if (!ref.empty()) results[ref] = rbody;
                   responses.push_back(std::move(entry));
               }
               if (txn) {
                   if (failed) {
                       txn->rollback();
                       // What the earlier subrequests did was undone: report
                       // them as halted, not with results that no longer exist.
                       for (json::Value& entry : responses.as_array()) {
                           if (entry.get_int("httpStatusCode") < 400) {
                               entry.set("httpStatusCode", 400);
                               entry.set("body", halted());
                           }
                       }
                   } else {
                       txn->commit();
                   }
               }
               json::Value out = json::Value::object();
               out.set("compositeResponse", std::move(responses));
               return json_response(200, out);
           },
           // Manages its own transaction: one for an allOrNone composite;
           // otherwise each write subrequest gets its own (from authed()).
           RequestTxn::Manual));
}

}  // namespace tcrm::api
