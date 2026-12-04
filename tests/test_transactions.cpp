// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// allOrNone composites are transactions: records, configuration and the
// effects of workflows are undone together when any subrequest fails;
// webhooks, email, search and audit entries happen only on commit; nothing
// in between is visible to other requests; and a crash mid-transaction
// loses all of it, not part.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <thread>

#include "engine/transaction.hpp"
#include "harness.hpp"
#include "http/server.hpp"
#include "storage/database.hpp"
#include "util/crypto.hpp"

using namespace tcrm;
using testing::Fixture;
namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() / ("tropicrm-txn-" + crypto::to_hex(crypto::random_bytes(6)));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

bool wait_for(const std::function<bool()>& pred, int timeout_ms = 5000) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (Clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

/// A composite request body from a list of subrequests.
json::Value composite(bool all_or_none, std::initializer_list<const char*> subrequests) {
    std::string text = std::string("{\"allOrNone\": ") + (all_or_none ? "true" : "false") + ", \"compositeRequest\": [";
    bool first = true;
    for (const char* s : subrequests) {
        if (!first) text += ",";
        text += s;
        first = false;
    }
    return json::parse(text + "]}");
}

int64_t count(testing::TestApp& api, const std::string& tql, const std::string& token) {
    return api.query(tql, token).json.get_int("totalSize");
}

/// A webhook receiver counting deliveries.
struct Receiver {
    std::atomic<int> hits{0};
    http::Server server;
    Receiver()
        : server(options(), [this](http::Request&) {
              ++hits;
              return http::Response::no_content();
          }) {
        std::string err;
        if (!server.start(&err)) throw testing::AbortTest("receiver: " + err);
    }
    static http::ServerOptions options() {
        http::ServerOptions o;
        o.host = "127.0.0.1";
        o.port = 0;
        o.workers = 1;
        return o;
    }
};

/// An org whose Account saves trigger a workflow webhook and email alert.
struct Automated {
    Fixture f;
    Receiver receiver;
    Automated() {
        json::Value hook = json::Value::object();
        hook.set("name", "Receiver");
        hook.set("url", "http://127.0.0.1:" + std::to_string(receiver.server.port()) + "/");
        auto created = f.api.post("/services/data/v1/webhooks", hook, f.admin_token);
        if (created.status != 201) throw testing::AbortTest("webhook");
        json::Value rule = json::parse(R"J({"name":"Notify","object":"Account","criteria":"true","onCreate":true,
            "onUpdate":false,"actions":[{"type":"Webhook"},{"type":"EmailAlert","subject":"New account"},
            {"type":"FieldUpdate","field":"Description","value":"\"stamped\""}]})J");
        rule["actions"].as_array()[0].set("webhookId", created.json.get_string("id"));
        if (f.api.post("/services/data/v1/tooling/workflowRules", rule, f.admin_token).status != 201) {
            throw testing::AbortTest("workflow");
        }
    }
    size_t alerts() { return count_subject("New account"); }
    size_t count_subject(const std::string& subject) {
        size_t n = 0;
        for (const auto& m : f.api.app.outbox().recent(f.org_id, 1000)) n += m.subject == subject;
        return n;
    }
};

}  // namespace

TEST(transactions, rollback_undoes_records_and_their_effects) {
    Automated a;
    Fixture& f = a.f;
    const std::string kept = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Existing"}, {"Phone", "0"}}));
    const std::string doomed = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Delete me"}}));
    const std::string first_case = f.api.create(f.admin_token, "Case", f.obj({{"Subject", "Before"}}));
    const std::string case_number =
        f.api.get("/services/data/v1/sobjects/Case/" + first_case, f.admin_token).json.get_string("CaseNumber");
    REQUIRE(wait_for([&] { return a.receiver.hits.load() == 2; }));  // the two Account creates above
    const size_t alerts_before = a.alerts();
    const std::string kept_etag = f.api.get("/services/data/v1/sobjects/Account/" + kept, f.admin_token).headers.get("ETag");
    const size_t audit_before =
        f.api.get("/services/data/v1/setupAuditTrail", f.admin_token).json.at("records").size();

    std::string body = R"({"allOrNone": true, "compositeRequest": [
        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"a","body":{"Name":"Rolled Back Co"}},
        {"method":"POST","url":"/services/data/v1/sobjects/Contact","referenceId":"c","body":{"LastName":"Gone","AccountId":"@{a.id}"}},
        {"method":"PATCH","url":"/services/data/v1/sobjects/Account/KEPT","referenceId":"u","body":{"Phone":"999"}},
        {"method":"DELETE","url":"/services/data/v1/sobjects/Account/DOOMED","referenceId":"d"},
        {"method":"POST","url":"/services/data/v1/sobjects/Case","referenceId":"k","body":{"Subject":"Numbered"}},
        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"bad","body":{"Phone":"no name"}}]})";
    body.replace(body.find("KEPT"), 4, kept);
    body.replace(body.find("DOOMED"), 6, doomed);
    auto r = f.api.post("/services/data/v1/composite", json::parse(body), f.admin_token);
    REQUIRE_EQ(r.status, 200);
    const json::Value& responses = r.json.at("compositeResponse");
    REQUIRE_EQ(responses.size(), size_t{6});
    for (size_t i = 0; i < 5; ++i) {
        CHECK_EQ(responses[i].get_int("httpStatusCode"), int64_t{400});
        CHECK_EQ(responses[i].at("body")[0].get_string("errorCode"), std::string("PROCESSING_HALTED"));
    }
    CHECK_EQ(responses[5].at("body")[0].get_string("errorCode"), std::string("REQUIRED_FIELD_MISSING"));

    // Records: nothing created, updated or deleted.
    CHECK_EQ(count(f.api, "SELECT Id FROM Account WHERE Name = 'Rolled Back Co'", f.admin_token), int64_t{0});
    CHECK_EQ(count(f.api, "SELECT Id FROM Contact", f.admin_token), int64_t{0});
    auto kept_now = f.api.get("/services/data/v1/sobjects/Account/" + kept, f.admin_token);
    CHECK_EQ(kept_now.json.get_string("Phone"), std::string("0"));
    CHECK_EQ(kept_now.headers.get("ETag"), kept_etag);  // the same version
    CHECK_EQ(f.api.get("/services/data/v1/sobjects/Account/" + kept + "/history", f.admin_token)
                 .body.find("999"),
             std::string::npos);
    CHECK_EQ(f.api.get("/services/data/v1/sobjects/Account/" + doomed, f.admin_token).status, 200);
    CHECK_EQ(f.api.get("/services/data/v1/recyclebin", f.admin_token).json.get_int("totalSize"), int64_t{0});
    // The auto-number wasn't consumed.
    const std::string next_case = f.api.create(f.admin_token, "Case", f.obj({{"Subject", "After"}}));
    const std::string next_number =
        f.api.get("/services/data/v1/sobjects/Case/" + next_case, f.admin_token).json.get_string("CaseNumber");
    CHECK_EQ(std::stoll(next_number), std::stoll(case_number) + 1);
    // Effects: no webhook, no email, no search entry, no audit entry.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_EQ(a.receiver.hits.load(), 2);
    CHECK_EQ(a.alerts(), alerts_before);
    CHECK_EQ(f.api.get("/services/data/v1/search?q=Rolled", f.admin_token).json.at("searchRecords").size(), size_t{0});
    CHECK_EQ(f.api.get("/services/data/v1/setupAuditTrail", f.admin_token).json.at("records").size(), audit_before);
}

TEST(transactions, commit_applies_and_then_delivers) {
    Automated a;
    Fixture& f = a.f;
    auto r = f.api.post("/services/data/v1/composite", composite(true, {
        R"({"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"a","body":{"Name":"Committed Co"}})",
        R"({"method":"POST","url":"/services/data/v1/sobjects/Contact","referenceId":"c","body":{"LastName":"Kept","AccountId":"@{a.id}"}})",
        R"({"method":"GET","url":"/services/data/v1/sobjects/Account/@{a.id}","referenceId":"g"})"}),
                        f.admin_token);
    REQUIRE_EQ(r.status, 200);
    const json::Value& responses = r.json.at("compositeResponse");
    CHECK_EQ(responses[0].get_int("httpStatusCode"), int64_t{201});
    CHECK_EQ(responses[1].get_int("httpStatusCode"), int64_t{201});
    // Inside the transaction, later subrequests see earlier ones (and the
    // workflow's field update).
    CHECK_EQ(responses[2].at("body").get_string("Description"), std::string("stamped"));
    CHECK_EQ(count(f.api, "SELECT Id FROM Contact WHERE Account.Name = 'Committed Co'", f.admin_token), int64_t{1});
    CHECK(wait_for([&] { return a.receiver.hits.load() == 1; }));
    CHECK_EQ(a.alerts(), size_t{1});
    CHECK_EQ(f.api.get("/services/data/v1/search?q=Committed", f.admin_token).json.at("searchRecords").size(), size_t{1});
}

TEST(transactions, configuration_rolls_back) {
    Fixture f;
    const std::string newcomer = testing::address("newcomer");
    const auto settings_before = f.api.get("/services/data/v1/tooling/settings", f.admin_token).json;
    const auto profiles_before = f.api.get("/services/data/v1/tooling/profiles", f.admin_token).body;
    const size_t audit_before = f.api.get("/services/data/v1/setupAuditTrail", f.admin_token).json.at("records").size();
    std::string std_profile;
    const auto profiles = f.api.get("/services/data/v1/tooling/profiles", f.admin_token);
    for (const json::Value& p : profiles.json.at("records").as_array()) {
        if (p.get_string("name") == "Standard User") std_profile = p.get_string("id");
    }
    REQUIRE(!std_profile.empty());
    std::string body = R"({"allOrNone": true, "compositeRequest": [
        {"method":"POST","url":"/services/data/v1/tooling/objects/Account/fields","referenceId":"f",
         "body":{"name":"Txn_Field__c","type":"string","length":20}},
        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"a","body":{"Name":"Uses field","Txn_Field__c":"x"}},
        {"method":"POST","url":"/services/data/v1/users","referenceId":"u",
         "body":{"username":"NEWCOMER","lastName":"New","password":"Newcomer2026"}},
        {"method":"PATCH","url":"/services/data/v1/tooling/settings","referenceId":"s","body":{"timezone":"Asia/Tokyo"}},
        {"method":"PATCH","url":"/services/data/v1/tooling/profiles/PROFILE","referenceId":"p",
         "body":{"description":"changed in a transaction"}},
        {"method":"POST","url":"/services/data/v1/webhooks","referenceId":"w","body":{"name":"W","url":"http://example.test/"}},
        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"bad","body":{}}]})";
    body.replace(body.find("NEWCOMER"), 8, newcomer);
    body.replace(body.find("PROFILE"), 7, std_profile);
    auto r = f.api.post("/services/data/v1/composite", json::parse(body), f.admin_token);
    REQUIRE_EQ(r.status, 200);
    for (const json::Value& e : r.json.at("compositeResponse").as_array()) CHECK_EQ(e.get_int("httpStatusCode"), int64_t{400});

    auto describe = f.api.get("/services/data/v1/sobjects/Account/describe", f.admin_token);
    CHECK(describe.body.find("Txn_Field__c") == std::string::npos);
    CHECK_EQ(f.api.post("/services/data/v1/sobjects/Account", f.obj({{"Name", "Y"}, {"Txn_Field__c", "x"}}), f.admin_token)
                 .status,
             400);
    // The user is gone, and so is their claim on the username.
    CHECK_EQ(f.api.call("POST", "/services/oauth2/token",
                        "grant_type=password&username=" + url::percent_encode(newcomer) + "&password=Newcomer2026", {},
                        {{"Content-Type", "application/x-www-form-urlencoded"}})
                 .status,
             400);
    CHECK_EQ(f.api.post("/services/data/v1/users",
                        json::parse("{\"username\":\"" + newcomer + "\",\"lastName\":\"N\",\"password\":\"Newcomer2026\"}"),
                        f.admin_token)
                 .status,
             201);
    CHECK_EQ(f.api.get("/services/data/v1/tooling/settings", f.admin_token).json.get_string("timezone"),
             settings_before.get_string("timezone"));
    CHECK_EQ(f.api.get("/services/data/v1/tooling/profiles", f.admin_token).body, profiles_before);
    CHECK_EQ(f.api.get("/services/data/v1/webhooks", f.admin_token).json.at("records").size(), size_t{0});
    // Only the user created just now was audited, not the rolled-back changes.
    CHECK_EQ(f.api.get("/services/data/v1/setupAuditTrail", f.admin_token).json.at("records").size(), audit_before + 1);

    // The same changes, committed, all apply.
    body.replace(body.rfind(R"(,
        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"bad","body":{}})"),
                 std::string(R"(,
        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"bad","body":{}})").size(), "");
    body.replace(body.find(newcomer), newcomer.size(), testing::address("second"));
    r = f.api.post("/services/data/v1/composite", json::parse(body), f.admin_token);
    for (const json::Value& e : r.json.at("compositeResponse").as_array()) CHECK(e.get_int("httpStatusCode") < 300);
    CHECK(f.api.get("/services/data/v1/sobjects/Account/describe", f.admin_token).body.find("Txn_Field__c") !=
          std::string::npos);
    CHECK_EQ(f.api.get("/services/data/v1/tooling/settings", f.admin_token).json.get_string("timezone"),
             std::string("Asia/Tokyo"));
    CHECK_EQ(f.api.login(testing::address("second"), "Newcomer2026").empty(), false);
}

TEST(transactions, others_never_see_uncommitted_changes) {
    Fixture f;
    std::atomic<bool> done{false};
    std::atomic<int> seen{0};
    std::thread writer([&] {
        for (int i = 0; i < 40; ++i) {
            http::Request req;
            req.method = http::Method::Post;
            req.method_text = "POST";
            req.target = req.path = "/services/data/v1/composite";
            req.body = composite(true, {
                R"({"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"a","body":{"Name":"Iso one"}})",
                R"({"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"b","body":{"Name":"Iso two"}})",
                R"({"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"bad","body":{}})"}).dump();
            req.headers.set("Content-Type", "application/json");
            req.headers.set("Authorization", "Bearer " + f.admin_token);
            req.remote_addr = "127.0.0.1:1";
            f.api.app.handle(req);
        }
        done = true;
    });
    while (!done) {
        http::Request q;
        q.method = http::Method::Get;
        q.method_text = "GET";
        q.target = "/services/data/v1/query?q=SELECT+Id+FROM+Account+WHERE+Name+LIKE+'Iso%25'";
        q.path = "/services/data/v1/query";
        q.query = url::parse_query(q.target.substr(q.target.find('?') + 1));
        q.headers.set("Authorization", "Bearer " + f.admin_token);
        q.remote_addr = "127.0.0.1:2";
        json::Value v;
        json::try_parse(f.api.app.handle(q).body, &v);
        seen = std::max<int>(seen.load(), static_cast<int>(v.get_int("totalSize")));
    }
    writer.join();
    CHECK_EQ(seen.load(), 0);
    CHECK_EQ(count(f.api, "SELECT Id FROM Account WHERE Name LIKE 'Iso%'", f.admin_token), int64_t{0});
}

TEST(transactions, crash_loses_the_whole_transaction) {
    TempDir dir;
    auto account = [](const std::string& id, const std::string& name) {
        Record r;
        r.id = id;
        r.object = "Account";
        r.set("Name", FieldValue::string(name));
        return r;
    };
    std::string err;
    {
        storage::Database db(dir.path.string());
        REQUIRE(db.open(&err));
        db.put(account("001000000000001AAA", "Before"));
        db.begin();
        db.put(account("001000000000002AAA", "Committed"));
        db.commit();
        db.begin();
        db.put(account("001000000000003AAA", "Rolled back"));
        db.erase("Account", "001000000000001AAA");
        json::Value meta = json::Value::object();
        meta.set("x", 1);
        db.put_meta("settings", meta);
        db.rollback();
        CHECK(db.find_table("Account")->get("001000000000001AAA") != nullptr);
        CHECK(db.find_table("Account")->get("001000000000003AAA") == nullptr);
        CHECK(db.meta("settings") == nullptr);
        // Then a "crash": changes logged, never committed.
        db.begin();
        db.put(account("001000000000004AAA", "In flight"));
        db.erase("Account", "001000000000002AAA");
    }  // closed without commit, as a crash would leave it
    storage::Database db(dir.path.string());
    REQUIRE(db.open(&err));
    const storage::Table* t = db.find_table("Account");
    REQUIRE(t != nullptr);
    CHECK(t->get("001000000000001AAA") != nullptr);
    CHECK(t->get("001000000000002AAA") != nullptr);  // the uncommitted erase is gone
    CHECK(t->get("001000000000003AAA") == nullptr);
    CHECK(t->get("001000000000004AAA") == nullptr);
    CHECK(db.meta("settings") == nullptr);
    CHECK_EQ(t->size(), size_t{2});
}

TEST(transactions, rollback_survives_a_restart) {
    TempDir dir;
    Config config = testing::test_config();
    config.set("data.dir", dir.path.string());
    const std::string admin = testing::address("durable", "txn");
    {
        testing::TestApp api(config);
        api.signup("Txn", admin, "Durable2026x");
        const std::string t = api.login(admin, "Durable2026x");
        api.post("/services/data/v1/composite", composite(true, {
            R"({"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"a","body":{"Name":"Never"}})",
            R"({"method":"POST","url":"/services/data/v1/tooling/objects/Account/fields","referenceId":"f","body":{"name":"Gone__c","type":"string","length":5}})",
            R"({"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"bad","body":{}})"}), t);
        api.post("/services/data/v1/composite", composite(true, {
            R"({"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"a","body":{"Name":"Always"}})"}), t);
    }
    testing::TestApp again(config);
    const std::string t = again.login(admin, "Durable2026x");
    CHECK_EQ(count(again, "SELECT Id FROM Account WHERE Name = 'Never'", t), int64_t{0});
    CHECK_EQ(count(again, "SELECT Id FROM Account WHERE Name = 'Always'", t), int64_t{1});
    CHECK(again.get("/services/data/v1/sobjects/Account/describe", t).body.find("Gone__c") == std::string::npos);
}

TEST(transactions, api_keys_bulk_jobs_and_mechanics) {
    Fixture f;
    // Subrequests reuse the caller's identity, so API-key callers work.
    const std::string key =
        f.api.post("/services/data/v1/users/me/apikeys", f.obj({{"label", "k"}}), f.admin_token).json.get_string("key");
    auto r = f.api.call("POST", "/services/data/v1/composite",
                        composite(true, {R"({"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"a","body":{"Name":"Keyed"}})"})
                            .dump(),
                        {}, {{"Authorization", "ApiKey " + key}, {"Content-Type", "application/json"}});
    REQUIRE_EQ(r.status, 200);
    CHECK_EQ(r.json.at("compositeResponse")[0].get_int("httpStatusCode"), int64_t{201});
    // Bulk jobs run later, outside any transaction: refused in one.
    r = f.api.post("/services/data/v1/composite", composite(true, {
        R"({"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"a","body":{"Name":"With job"}})",
        R"({"method":"POST","url":"/services/data/v1/jobs/ingest","referenceId":"j","body":{"object":"Lead","operation":"insert"}})"}),
                   f.admin_token);
    CHECK_EQ(r.json.at("compositeResponse")[1].get_int("httpStatusCode"), int64_t{400});
    CHECK_EQ(count(f.api, "SELECT Id FROM Account WHERE Name = 'With job'", f.admin_token), int64_t{0});
    CHECK_EQ(f.api.get("/services/data/v1/jobs/ingest", f.admin_token).json.at("records").size(), size_t{0});

    // OrgTransaction directly.
    auto org = f.api.app.registry().find(f.org_id);
    const std::string other_id = f.api.signup("Other", testing::address("o", "other"), "Other2026xxx");
    int committed = 0, undone = 0;
    {
        engine::OrgTransaction txn(*org, nullptr);
        engine::OrgReadLock nested(*org);  // the transaction's org: no deadlock
        engine::after_commit([&] { ++committed; });
        engine::undo_on_rollback([&] { ++undone; });
        CHECK_EQ(committed, 0);
        CHECK_THROWS_AS(engine::OrgTransaction(*org, nullptr), std::logic_error);
        CHECK_THROWS_AS(engine::OrgReadLock(*f.api.app.registry().find(other_id)), std::logic_error);
        txn.commit();
    }
    CHECK_EQ(committed, 1);
    CHECK_EQ(undone, 0);
    {
        engine::OrgTransaction txn(*org, nullptr);
        engine::after_commit([&] { ++committed; });
        engine::undo_on_rollback([&] { ++undone; });
    }  // destroyed without commit: rolled back
    CHECK_EQ(committed, 1);
    CHECK_EQ(undone, 1);
    engine::after_commit([&] { ++committed; });  // no transaction: runs at once
    CHECK_EQ(committed, 2);
    // The org is usable afterwards (the lock was released).
    CHECK_EQ(f.api.get("/services/data/v1/sobjects/Account/describe", f.admin_token).status, 200);
}
