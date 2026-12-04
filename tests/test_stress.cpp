// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Concurrency stress test: a real server on a local port, several orgs, and
// many HTTP clients at once -- admins and standard users creating, updating,
// deleting, querying, searching, paging, upserting, running bulk jobs and
// composites -- while another thread changes each org's configuration and
// runs maintenance. Meant to be run under ThreadSanitizer as well.
//
// TROPICRM_STRESS_SCALE (default 1) multiplies the work per client.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#include "harness.hpp"
#include "http/client.hpp"
#include "http/server.hpp"
#include "http/socket.hpp"
#include "util/crypto.hpp"
#include "util/strutil.hpp"

using namespace tcrm;

namespace {

constexpr const char* kPlatformKey = "stress-platform-key";

int scale() {
    const char* s = std::getenv("TROPICRM_STRESS_SCALE");
    const int v = s ? std::atoi(s) : 1;
    return v > 0 ? v : 1;
}

/// Problems found by worker threads; reported from the main thread (the
/// test framework's failure counter isn't thread-safe).
class Problems {
public:
    void add(const std::string& what) {
        std::lock_guard<std::mutex> lock(mu_);
        if (list_.size() < 50) list_.push_back(what);
        ++count_;
    }
    void report() {
        std::lock_guard<std::mutex> lock(mu_);
        for (const std::string& p : list_) testing::record_failure(__FILE__, __LINE__, p);
        if (count_ > list_.size()) {
            testing::record_failure(__FILE__, __LINE__, std::to_string(count_ - list_.size()) + " more problems");
        }
    }
    size_t count() {
        std::lock_guard<std::mutex> lock(mu_);
        return count_;
    }

private:
    std::mutex mu_;
    std::vector<std::string> list_;
    size_t count_ = 0;
};

struct Reply {
    int status = 0;
    json::Value json;
    std::string body;
    http::Headers headers;
};

/// One HTTP request over a fresh TCP connection.
Reply request(int port, const std::string& method, const std::string& path, const std::string& body = {},
              const std::string& token = {}, const std::vector<std::pair<std::string, std::string>>& extra = {}) {
    url::Url target;
    target.scheme = "http";
    target.host = "127.0.0.1";
    target.port = port;
    target.path_and_query = path;
    http::Headers headers;
    if (!token.empty()) headers.set("Authorization", "Bearer " + token);
    if (!body.empty()) headers.set("Content-Type", "application/json");
    for (const auto& [k, v] : extra) headers.set(k, v);
    http::ClientOptions opts;
    opts.timeout_ms = 60000;
    http::ClientResponse resp;
    std::string err;
    Reply out;
    if (!http::send_request(http::parse_method(method), target, headers, body, opts, &resp, &err)) {
        out.status = -1;
        out.body = err;
        return out;
    }
    out.status = resp.status;
    out.body = resp.body;
    out.headers = resp.headers;
    if (!resp.body.empty()) json::try_parse(resp.body, &out.json);
    return out;
}

std::string q(const std::string& tql) {
    return "/services/data/v1/query?q=" + url::percent_encode(tql);
}

struct Tenant {
    std::string tag;  // appears in every record name, to detect cross-org leaks
    std::string org_id;
    std::string admin_user;
    std::string admin_token;
    std::vector<std::string> user_names;
    std::vector<std::string> user_tokens;
    std::string template_id;
    // Net Accounts created through the API and not left deleted.
    std::atomic<int> live_accounts{0};
    std::atomic<int> cases{0};
};

constexpr const char* kPassword = "Stress2026xx";

}  // namespace

TEST(stress, many_clients_in_many_orgs) {
    // A webhook receiver, so workflow webhooks are delivered concurrently too.
    std::atomic<int> webhook_hits{0};
    http::ServerOptions ropts;
    ropts.host = "127.0.0.1";
    ropts.port = 0;
    ropts.workers = 2;
    http::Server receiver(ropts, [&](http::Request&) {
        ++webhook_hits;
        return http::Response::no_content();
    });
    std::string err;
    REQUIRE(receiver.start(&err));

    Config config = testing::test_config();
    config.set("server.host", "127.0.0.1");
    config.set("server.port", "0");
    config.set("server.workers", "8");
    config.set("platform.admin_key_sha256", crypto::to_hex(crypto::sha256(kPlatformKey)));
    config.set("webhooks.workers", "2");
    Application app(config);
    REQUIRE(app.init(&err));
    REQUIRE(app.listen(&err));
    const int port = app.port();
    REQUIRE(port > 0);
    Problems problems;

    // ---- set up the tenants over HTTP ------------------------------------------
    std::vector<std::unique_ptr<Tenant>> tenants;
    for (const char* tag : {"ALPHA", "BRAVO", "CHARLIE"}) {
        auto t = std::make_unique<Tenant>();
        t->tag = tag;
        const std::string domain = str::to_lower(tag);
        t->admin_user = testing::address("admin", domain);
        json::Value signup = json::Value::object();
        signup.set("company", std::string(tag) + " Inc");
        signup.set("username", t->admin_user);
        signup.set("lastName", "Admin");
        signup.set("password", kPassword);
        auto s = request(port, "POST", "/services/signup", signup.dump());
        REQUIRE_EQ(s.status, 201);
        t->org_id = s.json.get_string("orgId");
        auto login = request(port, "POST", "/services/oauth2/token",
                             "grant_type=password&username=" + url::percent_encode(t->admin_user) +
                                 "&password=" + url::percent_encode(kPassword),
                             {}, {{"Content-Type", "application/x-www-form-urlencoded"}});
        REQUIRE_EQ(login.status, 200);
        t->admin_token = login.json.get_string("access_token");
        std::vector<std::string> user_ids;
        for (int i = 0; i < 2; ++i) {
            const std::string name = testing::address("user" + std::to_string(i), domain);
            json::Value u = json::Value::object();
            u.set("username", name);
            u.set("lastName", "User" + std::to_string(i));
            u.set("profileName", "Standard User");
            u.set("password", kPassword);
            auto created = request(port, "POST", "/services/data/v1/users", u.dump(), t->admin_token);
            REQUIRE_EQ(created.status, 201);
            user_ids.push_back(created.json.get_string("id"));
            auto ul = request(port, "POST", "/services/oauth2/token",
                              "grant_type=password&username=" + url::percent_encode(name) +
                                  "&password=" + url::percent_encode(kPassword),
                              {}, {{"Content-Type", "application/x-www-form-urlencoded"}});
            REQUIRE_EQ(ul.status, 200);
            t->user_names.push_back(name);
            t->user_tokens.push_back(ul.json.get_string("access_token"));
        }
        // Automation that runs inside every save.
        REQUIRE_EQ(request(port, "POST", "/services/data/v1/tooling/objects/Account/fields",
                           R"({"name":"ExtKey__c","type":"string","length":60,"externalId":true})", t->admin_token)
                       .status,
                   201);
        json::Value hook = json::Value::object();
        hook.set("name", "Receiver");
        hook.set("url", "http://127.0.0.1:" + std::to_string(receiver.port()) + "/hook");
        auto created_hook = request(port, "POST", "/services/data/v1/webhooks", hook.dump(), t->admin_token);
        REQUIRE_EQ(created_hook.status, 201);
        json::Value rule = json::parse(R"J({"name":"Stamp","object":"Account","criteria":"true","onCreate":true,
            "onUpdate":false,"actions":[{"type":"FieldUpdate","field":"Description","value":"\"stamped\""},
            {"type":"Webhook"}]})J");
        rule["actions"].as_array()[1].set("webhookId", created_hook.json.get_string("id"));
        REQUIRE_EQ(request(port, "POST", "/services/data/v1/tooling/workflowRules", rule.dump(), t->admin_token).status,
                   201);
        json::Value assign = json::Value::object();
        assign.set("name", "Spread");
        assign.set("object", "Case");
        assign.set("criteria", "true");
        json::Value ids = json::Value::array();
        for (const std::string& id : user_ids) ids.push_back(id);
        assign.set("userIds", ids);
        REQUIRE_EQ(request(port, "POST", "/services/data/v1/tooling/assignmentRules", assign.dump(), t->admin_token)
                       .status,
                   201);
        auto tmpl = request(port, "POST", "/services/data/v1/emailTemplates",
                            R"({"name":"Hi","object":"Account","subject":"About {!Name}","body":"{!Name} / {!Description}"})",
                            t->admin_token);
        REQUIRE_EQ(tmpl.status, 201);
        t->template_id = tmpl.json.get_string("id");
        tenants.push_back(std::move(t));
    }

    // ---- the clients ---------------------------------------------------------------
    const int ops = 30 * scale();
    std::atomic<bool> clients_done{false};
    std::atomic<int> requests_made{0};

    auto expect = [&](const Reply& r, std::initializer_list<int> ok, const std::string& what) {
        ++requests_made;
        for (int s : ok) {
            if (r.status == s) return true;
        }
        problems.add(what + " -> " + std::to_string(r.status) + " " + r.body.substr(0, 200));
        return false;
    };
    // Every record a tenant can see must carry its tag.
    auto check_isolation = [&](const Tenant& t, const json::Value& records, const std::string& what) {
        if (!records.is_array()) return;
        for (const json::Value& rec : records.as_array()) {
            const std::string name = rec.get_string("Name");
            if (!name.empty() && name.find(t.tag) == std::string::npos) {
                problems.add(what + ": " + t.tag + " saw a record of another org: " + name);
            }
        }
    };

    auto client = [&](Tenant& t, int who, unsigned seed) {
        // who < 0: the admin; otherwise a standard user.
        const std::string token = who < 0 ? t.admin_token : t.user_tokens[static_cast<size_t>(who)];
        const std::string me = t.tag + (who < 0 ? "-admin" : "-u" + std::to_string(who));
        std::mt19937 rng(seed);
        std::vector<std::string> mine;  // live Accounts this client created
        int serial = 0;
        auto fresh_name = [&] { return me + "-" + std::to_string(seed) + "-" + std::to_string(serial++); };
        auto create_account = [&]() -> std::string {
            json::Value a = json::Value::object();
            a.set("Name", fresh_name());
            a.set("Industry", "Technology");
            auto r = request(port, "POST", "/services/data/v1/sobjects/Account", a.dump(), token);
            if (!expect(r, {201}, me + " create Account")) return {};
            ++t.live_accounts;
            mine.push_back(r.json.get_string("id"));
            return mine.back();
        };
        for (int i = 0; i < ops; ++i) {
            const int op = static_cast<int>(rng() % 20);
            const std::string target = mine.empty() ? std::string() : mine[rng() % mine.size()];
            switch (op) {
                case 0:
                case 1:
                    create_account();
                    break;
                case 2: {  // read back, check the workflow ran, then a conditional update
                    if (target.empty()) break;
                    auto r = request(port, "GET", "/services/data/v1/sobjects/Account/" + target, {}, token);
                    if (!expect(r, {200}, me + " get Account")) break;
                    if (r.json.get_string("Description") != "stamped") problems.add(me + " workflow didn't stamp");
                    const std::string tag = r.headers.get("ETag");
                    expect(request(port, "PATCH", "/services/data/v1/sobjects/Account/" + target,
                                   R"({"Phone":"555-0100"})", token, {{"If-Match", tag}}),
                           {204, 412}, me + " conditional update");
                    expect(request(port, "PATCH", "/services/data/v1/sobjects/Account/" + target,
                                   R"({"Phone":"555-0199"})", token, {{"If-Match", "\"v999999\""}}),
                           {412}, me + " stale update");
                    break;
                }
                case 3: {  // delete, sometimes undelete
                    if (target.empty()) break;
                    if (!expect(request(port, "DELETE", "/services/data/v1/sobjects/Account/" + target, {}, token),
                                {204}, me + " delete"))
                        break;
                    mine.erase(std::find(mine.begin(), mine.end(), target));
                    --t.live_accounts;
                    if (rng() % 2 == 0) {
                        if (expect(request(port, "POST", "/services/data/v1/recyclebin/" + target + "/undelete", "{}",
                                           token),
                                   {200}, me + " undelete")) {
                            mine.push_back(target);
                            ++t.live_accounts;
                        }
                    }
                    break;
                }
                case 4: {  // query own data, paging through a cursor when there is one
                    auto r = request(port, "GET", q("SELECT Id, Name, Description FROM Account ORDER BY Name"), {},
                                     token, {{"Sforce-Query-Options", "batchSize=200"}});
                    if (!expect(r, {200}, me + " query")) break;
                    check_isolation(t, r.json.at("records"), "query");
                    std::string next = r.json.get_string("nextRecordsUrl");
                    while (!next.empty()) {
                        auto page = request(port, "GET", next, {}, token);
                        if (!expect(page, {200}, me + " next page")) break;
                        check_isolation(t, page.json.at("records"), "cursor");
                        next = page.json.get_string("nextRecordsUrl");
                    }
                    break;
                }
                case 5: {  // aggregates and relationship queries
                    expect(request(port, "GET", q("SELECT Industry, COUNT(Id) FROM Account GROUP BY Industry"), {},
                                   token),
                           {200}, me + " aggregate");
                    auto r = request(port, "GET", q("SELECT Id, Subject, Owner.Name FROM Case LIMIT 50"), {}, token);
                    expect(r, {200}, me + " case query");
                    break;
                }
                case 6: {  // search
                    auto r = request(port, "GET", "/services/data/v1/search?q=" + url::percent_encode(t.tag), {}, token);
                    if (!expect(r, {200}, me + " search")) break;
                    check_isolation(t, r.json.at("searchRecords"), "search");
                    break;
                }
                case 7:
                    expect(request(port, "GET", "/services/data/v1/sobjects/Account/describe", {}, token), {200},
                           me + " describe");
                    break;
                case 8: {  // cases: auto-numbers and round-robin assignment under concurrency
                    json::Value c = json::Value::object();
                    c.set("Subject", fresh_name());
                    if (expect(request(port, "POST", "/services/data/v1/sobjects/Case", c.dump(), token), {201},
                               me + " create Case")) {
                        ++t.cases;
                    }
                    break;
                }
                case 9: {  // upsert by external id (admin only: the field is admin-created)
                    if (who >= 0) break;
                    const std::string key = fresh_name();
                    json::Value body = json::Value::object();
                    body.set("Name", key);
                    auto r = request(port, "PATCH", "/services/data/v1/sobjects/Account/ExtKey__c/" + url::percent_encode(key),
                                     body.dump(), token);
                    if (expect(r, {201}, me + " upsert insert")) {
                        ++t.live_accounts;
                        mine.push_back(r.json.get_string("id"));
                        expect(request(port, "PATCH",
                                       "/services/data/v1/sobjects/Account/ExtKey__c/" + url::percent_encode(key),
                                       R"({"Phone":"1"})", token),
                               {200}, me + " upsert update");
                    }
                    break;
                }
                case 10: {  // composite: create then read by reference; often a transaction, sometimes failing
                    const bool all_or_none = rng() % 2 == 0;
                    const bool fail = all_or_none && rng() % 2 == 0;
                    json::Value body = json::parse(R"({"compositeRequest":[
                        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"a","body":{}},
                        {"method":"GET","url":"/services/data/v1/sobjects/Account/@{a.id}","referenceId":"b"}]})");
                    body.set("allOrNone", all_or_none);
                    body["compositeRequest"].as_array()[0]["body"].set("Name", fresh_name());
                    if (fail) {
                        body["compositeRequest"].as_array().push_back(json::parse(
                            R"({"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"bad","body":{}})"));
                    }
                    auto r = request(port, "POST", "/services/data/v1/composite", body.dump(), token);
                    if (!expect(r, {200}, me + " composite")) break;
                    const json::Value& responses = r.json.at("compositeResponse");
                    if (fail) {
                        // Rolled back: every entry reports failure, nothing was kept.
                        for (const json::Value& e : responses.as_array()) {
                            if (e.get_int("httpStatusCode") < 400) problems.add(me + " rolled-back composite: " + r.body.substr(0, 200));
                        }
                    } else if (responses.size() != 2 || responses[0].get_int("httpStatusCode") != 201 ||
                               responses[1].get_int("httpStatusCode") != 200) {
                        problems.add(me + " composite subrequests: " + r.body.substr(0, 200));
                    } else {
                        ++t.live_accounts;
                        mine.push_back(responses[0].at("body").get_string("id"));
                    }
                    break;
                }
                case 11:
                    if (!target.empty()) {
                        expect(request(port, "GET", "/services/data/v1/sobjects/Account/" + target + "/history", {},
                                       token),
                               {200}, me + " history");
                    }
                    break;
                case 12:  // render, or send (the outbox looks up the recipient while users change)
                    if (!target.empty()) {
                        const bool send = rng() % 2 == 0;
                        expect(request(port, "POST",
                                       "/services/data/v1/emailTemplates/" + t.template_id + (send ? "/send" : "/render"),
                                       "{\"recordId\":\"" + target + "\"}", token),
                               {200}, me + (send ? " send template" : " render template"));
                    }
                    break;
                case 13: {  // sharing: a standard user can't read the other user's private Accounts
                    if (who < 0 || target.empty()) break;
                    const std::string& other = t.user_tokens[static_cast<size_t>(1 - who)];
                    expect(request(port, "GET", "/services/data/v1/sobjects/Account/" + target, {}, other), {404},
                           me + " other user reads private record");
                    break;
                }
                case 14: {  // a small bulk job, polled to completion
                    if (who >= 0) break;
                    auto job = request(port, "POST", "/services/data/v1/jobs/ingest",
                                       R"({"object":"Account","operation":"insert"})", token);
                    if (!expect(job, {201}, me + " bulk create")) break;
                    const std::string id = job.json.get_string("id");
                    std::string csv = "Name\n";
                    for (int k = 0; k < 5; ++k) csv += fresh_name() + "\n";
                    expect(request(port, "PUT", "/services/data/v1/jobs/ingest/" + id + "/batches", csv, token,
                                   {{"Content-Type", "text/csv"}}),
                           {201}, me + " bulk upload");
                    expect(request(port, "PATCH", "/services/data/v1/jobs/ingest/" + id, R"({"state":"UploadComplete"})",
                                   token),
                           {200}, me + " bulk close");
                    std::string state;
                    for (int k = 0; k < 2000 && state != "JobComplete" && state != "Failed"; ++k) {
                        state = request(port, "GET", "/services/data/v1/jobs/ingest/" + id, {}, token)
                                    .json.get_string("state");
                        if (state != "JobComplete") std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                    if (state != "JobComplete") problems.add(me + " bulk job ended " + state);
                    else t.live_accounts += 5;
                    break;
                }
                case 15: {  // log in again
                    const std::string user = who < 0 ? t.admin_user : t.user_names[static_cast<size_t>(who)];
                    expect(request(port, "POST", "/services/oauth2/token",
                                   "grant_type=password&username=" + url::percent_encode(user) +
                                       "&password=" + url::percent_encode(kPassword),
                                   {}, {{"Content-Type", "application/x-www-form-urlencoded"}}),
                           {200}, me + " login");
                    break;
                }
                case 16:
                    expect(request(port, "GET", "/services/data/v1/limits", {}, token), {200}, me + " limits");
                    expect(request(port, "GET", "/services/oauth2/userinfo", {}, token), {200}, me + " userinfo");
                    break;
                case 17:
                    expect(request(port, "GET", "/services/data/v1/recent", {}, token), {200}, me + " recent");
                    break;
                case 18: {  // another org's admin can't read this record by id
                    if (target.empty()) break;
                    const Tenant& other = *tenants[(rng() % (tenants.size() - 1) + 1 + static_cast<size_t>(who + 1)) %
                                                   tenants.size()];
                    if (&other == &t) break;
                    expect(request(port, "GET", "/services/data/v1/sobjects/Account/" + target, {}, other.admin_token),
                           {404}, me + " record visible to another org");
                    break;
                }
                default:
                    create_account();
                    break;
            }
        }
    };

    // Changes each org's configuration while the clients work.
    auto chaos = [&] {
        int n = 0;
        while (!clients_done) {
            for (auto& t : tenants) {
                json::Value field = json::Value::object();
                field.set("name", "Chaos" + std::to_string(n) + "__c");
                field.set("type", "string");
                field.set("length", 20);
                expect(request(port, "POST", "/services/data/v1/tooling/objects/Account/fields", field.dump(),
                               t->admin_token),
                       {201}, "chaos add field");
                json::Value user = json::Value::object();
                user.set("username", testing::address("chaos" + std::to_string(n), str::to_lower(t->tag)));
                user.set("lastName", "Chaos");
                user.set("password", kPassword);
                expect(request(port, "POST", "/services/data/v1/users", user.dump(), t->admin_token), {201},
                       "chaos add user");
                expect(request(port, "PATCH", "/services/data/v1/tooling/settings",
                               n % 2 ? R"({"timezone":"Asia/Tokyo"})" : R"({"timezone":"America/New_York"})",
                               t->admin_token),
                       {200}, "chaos settings");
                expect(request(port, "PATCH", "/services/admin/v1/orgs/" + t->org_id,
                               "{\"name\":\"" + t->tag + " Inc " + std::to_string(n) + "\",\"apiCallsPerDay\":1000000}",
                               {}, {{"X-Platform-Admin-Key", kPlatformKey}}),
                       {200}, "chaos org update");
            }
            expect(request(port, "GET", "/metrics", {}, {}, {{"X-Platform-Admin-Key", kPlatformKey}}), {200},
                   "chaos metrics");
            app.run_maintenance();
            ++n;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    };

    // Keep-alive and pipelining on one connection.
    auto pipeliner = [&] {
        while (!clients_done) {
            std::string cerr;
            net::Socket s = net::connect_tcp("127.0.0.1", port, 5000, &cerr);
            if (!s.valid()) {
                problems.add("pipeliner connect: " + cerr);
                return;
            }
            s.set_recv_timeout(30000);
            std::string reqs;
            for (int i = 0; i < 3; ++i) reqs += "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n";
            s.send_all(reqs);
            std::string got;
            char buf[4096];
            size_t responses = 0;
            while (responses < 3) {
                const long n = s.recv(buf, sizeof buf);
                if (n <= 0) break;
                got.append(buf, static_cast<size_t>(n));
                responses = 0;
                for (size_t at = got.find("HTTP/1.1 200"); at != std::string::npos; at = got.find("HTTP/1.1 200", at + 1)) {
                    ++responses;
                }
            }
            if (responses != 3) problems.add("pipelined requests: got " + std::to_string(responses) + " responses");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };

    const auto started = std::chrono::steady_clock::now();
    std::vector<std::thread> threads;
    unsigned seed = 1;
    for (auto& t : tenants) {
        for (int who : {-1, -1, 0, 1}) threads.emplace_back(client, std::ref(*t), who, seed++);
    }
    std::thread chaos_thread(chaos);
    std::thread pipeline_thread(pipeliner);
    for (std::thread& th : threads) th.join();
    clients_done = true;
    chaos_thread.join();
    pipeline_thread.join();
    const auto elapsed = std::chrono::steady_clock::now() - started;

    // ---- afterwards: every org's data adds up ---------------------------------------
    for (auto& t : tenants) {
        auto accounts = request(port, "GET", q("SELECT COUNT() FROM Account"), {}, t->admin_token);
        REQUIRE_EQ(accounts.status, 200);
        if (accounts.json.get_int("totalSize") != t->live_accounts.load()) {
            problems.add(t->tag + " has " + std::to_string(accounts.json.get_int("totalSize")) + " Accounts; expected " +
                         std::to_string(t->live_accounts.load()));
        }
        auto cases = request(port, "GET", q("SELECT CaseNumber, OwnerId FROM Case"), {}, t->admin_token);
        REQUIRE_EQ(cases.status, 200);
        std::set<std::string> numbers;
        for (const json::Value& c : cases.json.at("records").as_array()) numbers.insert(c.get_string("CaseNumber"));
        if (static_cast<int>(numbers.size()) != t->cases.load()) {
            problems.add(t->tag + " has " + std::to_string(numbers.size()) + " distinct CaseNumbers for " +
                         std::to_string(t->cases.load()) + " Cases");
        }
    }
    auto health = request(port, "GET", "/healthz");
    CHECK_EQ(health.status, 200);
    app.shutdown();
    receiver.stop();
    problems.report();
    CHECK_EQ(problems.count(), size_t{0});
    CHECK(requests_made.load() > 100);
    std::cerr << "    stress: " << requests_made.load() << " checked requests in "
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms, " << webhook_hits.load()
              << " webhook deliveries\n";
}
