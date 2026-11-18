// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Crashes, races, durability and resource limits: regression tests for the
// correctness and robustness issues from the code review.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <sstream>
#include <thread>

#include "api/authenticator.hpp"
#include "auth/token.hpp"
#include "engine/formula_context.hpp"
#include "engine/record_service.hpp"
#include "harness.hpp"
#include "http/parser.hpp"
#include "http/server.hpp"
#include "http/socket.hpp"
#include "query/executor.hpp"
#include "services/outbox.hpp"
#include "storage/database.hpp"
#include "storage/wal.hpp"
#include "util/crypto.hpp"
#include "util/log.hpp"
#include "util/time.hpp"

using namespace tcrm;
using testing::Fixture;
namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;

/// Like TestApp::call, but safe to use from several threads at once.
http::Response call(Application& app, const std::string& method, const std::string& target, const std::string& body,
                    const std::string& token, const std::vector<std::pair<std::string, std::string>>& headers = {}) {
    http::Request req;
    req.method_text = method;
    req.method = http::parse_method(method);
    req.target = target;
    const size_t q = target.find('?');
    req.path = target.substr(0, q);
    if (q != std::string::npos) {
        req.query_string = target.substr(q + 1);
        req.query = url::parse_query(req.query_string);
    }
    req.body = body;
    req.remote_addr = "127.0.0.1:50000";
    req.request_id = "thread-test";
    if (!body.empty()) req.headers.set("Content-Type", "application/json");
    if (!token.empty()) req.headers.set("Authorization", "Bearer " + token);
    for (const auto& [k, v] : headers) req.headers.set(k, v);
    return app.handle(req);
}

std::string job_state(Fixture& f, const std::string& id) {
    return f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).json.get_string("state");
}

/// Creates, fills and starts an insert job; returns its id.
std::string start_job(Fixture& f, const std::string& object, const std::string& csv) {
    auto job = f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", object}, {"operation", "insert"}}),
                          f.admin_token);
    if (job.status != 201) throw testing::AbortTest("job create failed: " + job.body);
    const std::string id = job.json.get_string("id");
    f.api.call("PUT", "/services/data/v1/jobs/ingest/" + id + "/batches", csv, f.admin_token, {{"Content-Type", "text/csv"}});
    f.api.patch("/services/data/v1/jobs/ingest/" + id, f.obj({{"state", "UploadComplete"}}), f.admin_token);
    return id;
}

bool wait_until(const std::function<bool()>& pred, int timeout_ms) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (Clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() / ("tropicrm-robust-" + crypto::to_hex(crypto::random_bytes(6)));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

Record account(const std::string& id, const std::string& name) {
    Record r;
    r.id = id;
    r.object = "Account";
    r.version = 1;
    r.set("Name", FieldValue::string(name));
    return r;
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

}  // namespace

// ---- crashes -----------------------------------------------------------------

TEST(query_exec, offset_past_the_end_is_empty) {
    Fixture f;
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "Only one"}}));
    for (const char* q : {"SELECT Name FROM Account OFFSET 1500", "SELECT Name FROM Account ORDER BY Name LIMIT 5 OFFSET 2000",
                          "SELECT Name FROM Account OFFSET 1"}) {
        auto r = f.api.query(q, f.admin_token);
        REQUIRE_EQ(r.status, 200);
        CHECK_EQ(r.json.at("records").size(), size_t{0});
    }
    CHECK_EQ(f.api.query("SELECT Name FROM Account OFFSET 0", f.admin_token).json.at("records").size(), size_t{1});
}

TEST(automation, self_retriggering_workflow_is_bounded) {
    // Flips Description on every save, so each save re-triggers the rule.
    Fixture f;
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/workflowRules", json::parse(R"J({"name":"flip","object":"Account",
                   "criteria":"true","onCreate":true,"onUpdate":true,
                   "actions":[{"type":"FieldUpdate","field":"Description","value":"IF(Description = 'a', 'b', 'a')"}]})J"),
                          f.admin_token)
                   .status,
               201);
    auto created = f.api.post("/services/data/v1/sobjects/Account", f.obj({{"Name", "Loop"}}), f.admin_token);
    REQUIRE_EQ(created.status, 201);
    const std::string id = created.json.get_string("id");
    CHECK_EQ(f.api.patch("/services/data/v1/sobjects/Account/" + id, f.obj({{"Phone", "1"}}), f.admin_token).status, 204);
    const std::string d = f.api.get("/services/data/v1/sobjects/Account/" + id, f.admin_token).json.get_string("Description");
    CHECK(d == "a" || d == "b");
}

TEST(records, recycle_bin_purge_of_many_records) {
    Fixture f;
    for (int i = 0; i < 300; ++i) {
        const std::string id = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Gone " + std::to_string(i)}}));
        REQUIRE_EQ(f.api.del("/services/data/v1/sobjects/Account/" + id, f.admin_token).status, 204);
    }
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "Kept"}}));
    auto org = f.api.app.registry().find(f.org_id);
    REQUIRE(org != nullptr);
    // Nothing has expired yet...
    CHECK_EQ(f.api.app.records().purge_expired(*org, timeutil::now_ms()), size_t{0});
    f.api.app.run_maintenance();
    // ...until the retention period has passed.
    CHECK_EQ(f.api.app.records().purge_expired(*org, timeutil::now_ms() + 100 * timeutil::kMsPerDay), size_t{300});
    auto all = f.api.get("/services/data/v1/queryAll?q=" + url::percent_encode("SELECT Id FROM Account"), f.admin_token);
    CHECK_EQ(all.json.get_int("totalSize"), int64_t{1});
}

TEST(bulk_ops, schema_changes_while_a_job_runs) {
    Fixture f;
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/objects/Task/fields",
                          json::parse(R"({"name":"Note__c","type":"string","length":20})"), f.admin_token)
                   .status,
               201);
    std::string csv = "Subject,Note__c\n";
    for (int i = 0; i < 5000; ++i) csv += "Task " + std::to_string(i) + ",n\n";
    const std::string id = start_job(f, "Task", csv);
    REQUIRE(wait_until(
        [&] {
            auto info = f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token);
            return info.json.get_int("numberRecordsProcessed") > 0 || info.json.get_string("state") == "JobComplete";
        },
        20000));
    // Adding fields can move the object's field list; deleting one frees it.
    for (int i = 0; i < 40; ++i) {
        json::Value fld = json::Value::object();
        fld.set("name", "Extra" + std::to_string(i) + "__c");
        fld.set("type", "string");
        fld.set("length", 10);
        REQUIRE_EQ(f.api.post("/services/data/v1/tooling/objects/Task/fields", fld, f.admin_token).status, 201);
    }
    REQUIRE_EQ(f.api.del("/services/data/v1/tooling/objects/Task/fields/Note__c", f.admin_token).status, 204);
    REQUIRE(wait_until([&] { return job_state(f, id) == "JobComplete"; }, 120000));
    auto info = f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token);
    CHECK_EQ(info.json.get_int("numberRecordsProcessed"), int64_t{5000});
    const std::string failed = f.api.get("/services/data/v1/jobs/ingest/" + id + "/failedResults", f.admin_token).body;
    if (info.json.get_int("numberRecordsFailed") > 0) CHECK(failed.find("no longer exists") != std::string::npos);
}

// ---- concurrency ---------------------------------------------------------------

TEST(records, concurrent_creates_get_unique_autonumbers) {
    Fixture f;
    std::vector<std::thread> threads;
    std::atomic<int> created{0};
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 25; ++i) {
                if (call(f.api.app, "POST", "/services/data/v1/sobjects/Case", R"({"Subject":"Concurrent"})",
                         f.admin_token)
                        .status == 201) {
                    ++created;
                }
            }
        });
    }
    for (std::thread& t : threads) t.join();
    CHECK_EQ(created.load(), 100);
    auto r = f.api.query("SELECT CaseNumber FROM Case", f.admin_token);
    REQUIRE_EQ(r.json.get_int("totalSize"), int64_t{100});
    std::set<std::string> numbers;
    for (const json::Value& rec : r.json.at("records").as_array()) numbers.insert(rec.get_string("CaseNumber"));
    CHECK_EQ(numbers.size(), size_t{100});
}

TEST(automation, round_robin_is_per_org) {
    testing::TestApp api;
    struct Tenant {
        std::string token;
        std::vector<std::string> users;
    };
    auto tenant = [&](const std::string& domain) {
        Tenant t;
        api.signup(domain, testing::address("admin", domain), "Tenant2026xx");
        t.token = api.login(testing::address("admin", domain), "Tenant2026xx");
        for (const char* name : {"one", "two"}) {
            t.users.push_back(api.create_user(t.token, testing::address(name, domain), name, "Standard User", "Member2026x"));
        }
        json::Value rule = json::Value::object();
        rule.set("name", "Spread");
        rule.set("object", "Lead");
        rule.set("criteria", "true");
        json::Value ids = json::Value::array();
        for (const std::string& u : t.users) ids.push_back(u);
        rule.set("userIds", ids);
        if (api.post("/services/data/v1/tooling/assignmentRules", rule, t.token).status != 201) {
            throw testing::AbortTest("rule create failed");
        }
        return t;
    };
    Tenant a = tenant("alpha");
    Tenant b = tenant("bravo");
    auto owner_of_new_lead = [&](const Tenant& t) {
        json::Value lead = json::Value::object();
        lead.set("LastName", "L");
        lead.set("Company", "C");
        const std::string id = api.create(t.token, "Lead", lead);
        return api.get("/services/data/v1/sobjects/Lead/" + id, t.token).json.get_string("OwnerId");
    };
    // Interleaved: each org rotates through its own users regardless of the other.
    CHECK_EQ(owner_of_new_lead(a), a.users[0]);
    CHECK_EQ(owner_of_new_lead(b), b.users[0]);
    CHECK_EQ(owner_of_new_lead(a), a.users[1]);
    CHECK_EQ(owner_of_new_lead(b), b.users[1]);
    CHECK_EQ(owner_of_new_lead(a), a.users[0]);
}

TEST(templates, sending_while_users_change) {
    // The outbox looks up the recipient in org.users; sends used to do that
    // after releasing the org lock, racing with user changes. Under TSan the
    // old code was caught in roughly one run in three: the window is only
    // the moment between the send's unlock and its read.
    Fixture f;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Templated"}}));
    auto tmpl = f.api.post("/services/data/v1/emailTemplates",
                           json::parse(R"({"name":"t","object":"Account","subject":"Hi","body":"{!Name}"})"), f.admin_token);
    REQUIRE_EQ(tmpl.status, 201);
    const std::string send_url = "/services/data/v1/emailTemplates/" + tmpl.json.get_string("id") + "/send";
    const std::string send_body = "{\"recordId\":\"" + acct + "\"}";
    std::atomic<int> bad{0};
    std::thread adder([&] {
        for (int i = 0; i < 150; ++i) {
            json::Value u = json::Value::object();
            u.set("username", testing::address("churn" + std::to_string(i)));
            u.set("lastName", "Churn");
            u.set("password", "Churning2026");
            if (call(f.api.app, "POST", "/services/data/v1/users", u.dump(), f.admin_token).status != 201) ++bad;
        }
    });
    for (int i = 0; i < 300; ++i) {
        if (call(f.api.app, "POST", send_url, send_body, f.admin_token).status != 200) ++bad;
    }
    adder.join();
    CHECK_EQ(bad.load(), 0);
}

TEST(api_admin, org_updates_race_with_requests) {
    Config config = testing::test_config();
    config.set("platform.admin_key_sha256", crypto::to_hex(crypto::sha256("race-key")));
    testing::TestApp api(config);
    const std::string admin = testing::address("racer");
    const std::string org_id = api.signup("Racer", admin, "Racer2026xxx");
    const std::string token = api.login(admin, "Racer2026xxx");
    std::atomic<bool> done{false};
    std::atomic<int> bad{0};
    std::thread writer([&] {
        for (int i = 0; i < 150; ++i) {
            json::Value body = json::Value::object();
            body.set("apiCallsPerDay", 1000000 + i);
            body.set("name", "Racer " + std::to_string(i));
            body.set("active", true);
            if (call(api.app, "PATCH", "/services/admin/v1/orgs/" + org_id, body.dump(), {},
                     {{"X-Platform-Admin-Key", "race-key"}})
                    .status != 200) {
                ++bad;
            }
        }
        done = true;
    });
    while (!done) {
        for (const char* target : {"/services/data/v1/limits", "/services/oauth2/userinfo"}) {
            if (call(api.app, "GET", target, {}, token).status != 200) ++bad;
        }
        if (call(api.app, "GET", "/metrics", {}, {}, {{"X-Platform-Admin-Key", "race-key"}}).status != 200) ++bad;
    }
    writer.join();
    CHECK_EQ(bad.load(), 0);
}

TEST(api_basics, daily_api_limit) {
    engine::ApiUsage usage;
    uint32_t used = 0;
    for (uint32_t i = 1; i <= 3; ++i) {
        CHECK(usage.try_count(100, 3, &used));
        CHECK_EQ(used, i);
    }
    CHECK(!usage.try_count(100, 3, &used));
    CHECK(!usage.try_count(100, 3, &used));  // stays refused; no wrap-around
    CHECK_EQ(used, uint32_t{3});
    CHECK(usage.try_count(101, 3, &used));  // a new day starts over
    CHECK_EQ(used, uint32_t{1});
    CHECK_EQ(usage.calls_on(101), uint32_t{1});
    CHECK_EQ(usage.calls_on(100), uint32_t{0});
    CHECK(!usage.try_count(101, 0));

    // Exactly `limit` calls get through however many threads race for them.
    engine::ApiUsage shared;
    std::atomic<int> allowed{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 2000; ++i) {
                if (shared.try_count(7, 10000)) ++allowed;
            }
        });
    }
    for (std::thread& t : threads) t.join();
    CHECK_EQ(allowed.load(), 10000);
    CHECK_EQ(shared.calls_on(7), uint32_t{10000});

    // Through the API: three calls allowed, then refused.
    Config config = testing::test_config();
    config.set("platform.admin_key_sha256", crypto::to_hex(crypto::sha256("limit-key")));
    testing::TestApp api(config);
    const std::string admin = testing::address("limited", "quota");
    const std::string org_id = api.signup("Quota", admin, "Quota2026xxx");
    const std::string token = api.login(admin, "Quota2026xxx");
    api.call("PATCH", "/services/admin/v1/orgs/" + org_id, R"({"apiCallsPerDay": 3})", {},
             {{"X-Platform-Admin-Key", "limit-key"}});
    for (int i = 1; i <= 3; ++i) {
        auto r = api.get("/services/data/v1/limits", token);
        CHECK_EQ(r.status, 200);
        CHECK_EQ(r.headers.get("Sforce-Limit-Info"), "api-usage=" + std::to_string(i) + "/3");
    }
    CHECK_EQ(api.get("/services/data/v1/limits", token).status, 429);
    CHECK_EQ(api.get("/services/data/v1/limits", token).status, 429);
}

TEST(logging, level_changes_while_logging) {
    log::Logger& logger = log::Logger::instance();
    std::atomic<bool> stop{false};
    std::thread toggler([&] {
        for (int i = 0; i < 20000 && !stop; ++i) logger.set_level(i % 2 ? log::Level::Off : log::Level::Error);
    });
    int enabled = 0;
    for (int i = 0; i < 20000; ++i) {
        log::debug("test", "never written ", i);  // below every level used here
        if (logger.enabled(log::Level::Error)) ++enabled;
    }
    stop = true;
    toggler.join();
    logger.set_level(log::Level::Off);
    CHECK(enabled >= 0);
}

TEST(automation, business_hours_use_the_org_time_zone) {
    // Mon-Fri 09:00-17:00. Used to be computed with std::localtime: the
    // server's time zone, and a buffer shared by every thread.
    engine::BusinessHours bh;
    timeutil::TimeZone ny;
    timeutil::TimeZone tokyo;
    REQUIRE(timeutil::TimeZone::lookup("America/New_York", &ny));
    REQUIRE(timeutil::TimeZone::lookup("Asia/Tokyo", &tokyo));
    auto at = [](const char* utc) {
        int64_t ms = 0;
        if (!timeutil::parse_datetime(utc, &ms)) throw testing::AbortTest(std::string("bad date ") + utc);
        return ms;
    };
    auto fmt = [](int64_t ms) { return timeutil::format_datetime(ms); };
    // Monday 2026-01-05 08:00 in New York (13:00Z): the day starts at 09:00.
    CHECK_EQ(fmt(engine::add_business_hours(at("2026-01-05T13:00:00Z"), 4, bh, ny)), fmt(at("2026-01-05T18:00:00Z")));
    CHECK_EQ(fmt(engine::add_business_hours(at("2026-01-05T13:00:00Z"), 10, bh, ny)), fmt(at("2026-01-06T16:00:00Z")));
    // Friday 16:00 New York + 2h: one hour Friday, one hour Monday.
    CHECK_EQ(fmt(engine::add_business_hours(at("2026-01-09T21:00:00Z"), 2, bh, ny)), fmt(at("2026-01-12T15:00:00Z")));
    // The same instant is Saturday 06:00 in Tokyo: Monday 09:00 + 2h.
    CHECK_EQ(fmt(engine::add_business_hours(at("2026-01-09T21:00:00Z"), 2, bh, tokyo)), fmt(at("2026-01-12T02:00:00Z")));
    // A long SLA: 72 business hours = 9 working days.
    CHECK_EQ(fmt(engine::add_business_hours(at("2026-01-05T14:00:00Z"), 72, bh, ny)), fmt(at("2026-01-15T22:00:00Z")));
    // No business time at all: no answer to loop forever looking for.
    engine::BusinessHours none = bh;
    none.workdays = 0;
    CHECK_EQ(engine::add_business_hours(at("2026-01-05T13:00:00Z"), 4, none, ny), at("2026-01-05T13:00:00Z"));
    engine::BusinessHours empty = bh;
    empty.end_minute = empty.start_minute;
    CHECK_EQ(engine::add_business_hours(at("2026-01-05T13:00:00Z"), 4, empty, ny), at("2026-01-05T13:00:00Z"));

    // And such settings are refused in the first place.
    Fixture f;
    for (const char* bad : {R"({"businessHours": {"startMinute": 600, "endMinute": 600}})",
                            R"({"businessHours": {"startMinute": 700, "endMinute": 600}})",
                            R"({"businessHours": {"workdays": 0}})", R"({"businessHours": {"workdays": 128}})"}) {
        CHECK_EQ(f.api.patch("/services/data/v1/tooling/settings", json::parse(bad), f.admin_token).status, 400);
    }
    CHECK_EQ(f.api.patch("/services/data/v1/tooling/settings", json::parse(R"({"businessHours": {"workdays": 1}})"),
                         f.admin_token)
                 .status,
             200);
}

// ---- durability ----------------------------------------------------------------

TEST(storage, snapshots_are_replaced_atomically) {
    TempDir dir;
    const fs::path snapshot = dir.path / "snapshot.jsonl";
    const fs::path tmp = dir.path / "snapshot.jsonl.tmp";
    std::string err;
    {
        storage::Database db(dir.path.string());
        REQUIRE(db.open(&err));
        db.put(account("001000000000001AAA", "First"));
        db.put(account("001000000000002AAA", "Second"));
        REQUIRE(db.snapshot(&err));
        CHECK(!fs::exists(tmp));
        db.put(account("001000000000003AAA", "Third"));
    }
    const std::string good_snapshot = read_file(snapshot);
    REQUIRE(!good_snapshot.empty());

    // A temp file left by an interrupted snapshot is ignored and cleaned up.
    std::ofstream(tmp) << "{\"op\":\"put\",\"record\":{truncated";
    {
        storage::Database db(dir.path.string());
        REQUIRE(db.open(&err));
        CHECK_EQ(db.find_table("Account")->size(), size_t{3});
        CHECK(!fs::exists(tmp));
    }

    // A snapshot that can't be completed leaves the previous snapshot and
    // the log alone, so nothing is lost.
    {
        storage::Database db(dir.path.string());
        REQUIRE(db.open(&err));
        fs::create_directories(tmp);  // now the temp file can't be created
        const uint64_t logged = db.log_entries();
        CHECK(!db.snapshot(&err));
        CHECK_EQ(db.log_entries(), logged);
    }
    CHECK_EQ(read_file(snapshot), good_snapshot);
    fs::remove_all(tmp);
    {
        storage::Database db(dir.path.string());
        REQUIRE(db.open(&err));
        CHECK_EQ(db.find_table("Account")->size(), size_t{3});
        REQUIRE(db.snapshot(&err));
        CHECK_EQ(db.log_entries(), uint64_t{0});
    }
    {
        storage::Database db(dir.path.string());
        REQUIRE(db.open(&err));
        CHECK_EQ(db.find_table("Account")->size(), size_t{3});
    }
}

TEST(storage, log_writes_reach_the_disk) {
    TempDir dir;
    const std::string path = (dir.path / "wal.log").string();
    json::Value entry = json::Value::object();
    entry.set("op", "meta");
    entry.set("key", "k");
    entry.set("value", 1);
    {
        storage::Wal wal;
        CHECK(wal.sync());  // on unless turned off
        std::string err;
        REQUIRE(wal.open(path, &err));
        for (int i = 0; i < 3; ++i) REQUIRE(wal.append(entry));
        CHECK_EQ(wal.syncs(), uint64_t{3});  // one per write, before append() returns
        // Complete on disk without closing the log.
        storage::Wal::ReplayStats stats;
        REQUIRE(storage::Wal::replay(path, [](const json::Value&) {}, &stats, &err));
        CHECK_EQ(stats.applied, size_t{3});
        REQUIRE(wal.reset(&err));
        CHECK_EQ(wal.syncs(), uint64_t{4});
        wal.set_sync(false);
        REQUIRE(wal.append(entry));
        CHECK_EQ(wal.syncs(), uint64_t{4});
        REQUIRE(storage::Wal::replay(path, [](const json::Value&) {}, &stats, &err));
        CHECK_EQ(stats.applied, size_t{1});  // still flushed to the OS, just not forced to disk
    }

    // data.sync_writes reaches every org's database, including ones loaded
    // from disk.
    for (const bool sync : {true, false}) {
        TempDir data;
        Config config = testing::test_config();
        config.set("data.dir", data.path.string());
        config.set("data.sync_writes", sync ? "true" : "false");
        std::string org_id;
        {
            testing::TestApp api(config);
            org_id = api.signup("Durable", testing::address("admin", "durable"), "Durable2026x");
            auto org = api.app.registry().find(org_id);
            REQUIRE(org != nullptr);
            std::shared_lock<std::shared_mutex> lock(org->mutex());
            CHECK_EQ(org->db.wal().sync(), sync);
            CHECK_EQ(org->db.wal().syncs() > 0, sync);
        }
        testing::TestApp reopened(config);
        auto org = reopened.app.registry().find(org_id);
        REQUIRE(org != nullptr);
        std::shared_lock<std::shared_mutex> lock(org->mutex());
        CHECK_EQ(org->db.wal().sync(), sync);
        CHECK(org->users.find_by_username(testing::address("admin", "durable")) != nullptr);
    }
}

// ---- HTTP ------------------------------------------------------------------------

TEST(http_parser, pipelined_requests_with_bodies) {
    http::RequestParser p;
    std::string buf =
        "POST /a HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc"
        "POST /b HTTP/1.1\r\nContent-Length: 2\r\n\r\nxy"
        "GET /c HTTP/1.1\r\n\r\n";
    REQUIRE(p.parse(buf) == http::RequestParser::Result::Complete);
    http::Request a = p.take();
    CHECK_EQ(a.path, std::string("/a"));
    CHECK_EQ(a.body, std::string("abc"));
    REQUIRE(p.parse(buf) == http::RequestParser::Result::Complete);
    http::Request b = p.take();
    CHECK_EQ(b.path, std::string("/b"));
    CHECK_EQ(b.body, std::string("xy"));
    REQUIRE(p.parse(buf) == http::RequestParser::Result::Complete);
    CHECK_EQ(p.take().path, std::string("/c"));
    CHECK(buf.empty());
}

TEST(http_parser, framing_is_unambiguous) {
    auto status_of = [](const std::string& head, http::ParserLimits limits = {}) {
        http::RequestParser p(limits);
        std::string buf = head;
        return p.parse(buf) == http::RequestParser::Result::Error ? p.error_status() : 0;
    };
    const std::string post = "POST /x HTTP/1.1\r\n";
    CHECK_EQ(status_of(post + "Content-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n"), 400);
    CHECK_EQ(status_of(post + "Content-Length: 5\r\nContent-Length: 5\r\n\r\nhello"), 400);
    CHECK_EQ(status_of(post + "Transfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n"), 400);
    for (const char* bad : {"+5", "0x5", "-1", "5, 5", "5a", ""}) {
        CHECK_EQ(status_of(post + "Content-Length: " + bad + "\r\n\r\nhello"), 400);
    }
    CHECK_EQ(status_of(post + "Content-Length: 5\r\n\r\nhello"), 0);

    // Chunked bodies are limited in total, not just per chunk.
    http::ParserLimits small;
    small.max_body_bytes = 10;
    const std::string chunked = post + "Transfer-Encoding: chunked\r\n\r\n";
    CHECK_EQ(status_of(chunked + "5\r\nhello\r\n5\r\nworld\r\n1\r\n!\r\n0\r\n\r\n", small), 413);
    CHECK_EQ(status_of(chunked + "5\r\nhello\r\n5\r\nworld\r\n0\r\n\r\n", small), 0);
    // ...and so is the trailer.
    http::ParserLimits tiny_head;
    tiny_head.max_header_bytes = 64;
    std::string trailers;
    for (int i = 0; i < 10; ++i) trailers += "X-Trailer-" + std::to_string(i) + ": some value here\r\n";
    CHECK_EQ(status_of(chunked + "0\r\n" + trailers + "\r\n", tiny_head), 431);
}

TEST(http_server, idle_and_slow_clients_are_dropped) {
    http::ServerOptions opts;
    opts.host = "127.0.0.1";
    opts.port = 0;
    opts.workers = 2;
    opts.read_timeout_ms = 300;
    http::Server server(opts, [](http::Request&) { return http::Response::no_content(); });
    std::string err;
    REQUIRE(server.start(&err));
    char buf[512];
    {
        // Connects and says nothing.
        net::Socket idle = net::connect_tcp("127.0.0.1", server.port(), 2000, &err);
        REQUIRE(idle.valid());
        idle.set_recv_timeout(5000);
        const auto started = Clock::now();
        CHECK_EQ(idle.recv(buf, sizeof buf), 0L);
        CHECK(Clock::now() - started < std::chrono::seconds(3));
    }
    {
        // Starts a request and never finishes it.
        net::Socket slow = net::connect_tcp("127.0.0.1", server.port(), 2000, &err);
        REQUIRE(slow.valid());
        REQUIRE(slow.send_all("GET / HTTP/1.1\r\nHost: x\r\n"));
        slow.set_recv_timeout(5000);
        const long n = slow.recv(buf, sizeof buf);
        REQUIRE(n > 0);
        CHECK(std::string(buf, static_cast<size_t>(n)).find("408") != std::string::npos);
    }
    server.stop();
}

TEST(http_server, stop_does_not_wait_for_idle_connections) {
    http::ServerOptions opts;
    opts.host = "127.0.0.1";
    opts.port = 0;
    opts.workers = 2;
    opts.read_timeout_ms = 60000;
    http::Server server(opts, [](http::Request&) { return http::Response::no_content(); });
    std::string err;
    REQUIRE(server.start(&err));
    // One keep-alive connection after a request, one that never sent anything.
    net::Socket kept = net::connect_tcp("127.0.0.1", server.port(), 2000, &err);
    REQUIRE(kept.valid());
    REQUIRE(kept.send_all("GET / HTTP/1.1\r\nHost: x\r\n\r\n"));
    char buf[512];
    kept.set_recv_timeout(5000);
    REQUIRE(kept.recv(buf, sizeof buf) > 0);
    net::Socket silent = net::connect_tcp("127.0.0.1", server.port(), 2000, &err);
    REQUIRE(silent.valid());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto started = Clock::now();
    server.stop();
    CHECK(Clock::now() - started < std::chrono::seconds(2));
}

TEST(bulk_ops, stop_interrupts_a_running_job) {
    Fixture f;
    std::string csv = "Subject\n";
    for (int i = 0; i < 20000; ++i) csv += "Task " + std::to_string(i) + "\n";
    const std::string id = start_job(f, "Task", csv);
    REQUIRE(wait_until(
        [&] {
            return f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).json.get_int("numberRecordsProcessed") >
                   0;
        },
        20000));
    const auto started = Clock::now();
    f.api.app.bulk().stop();
    CHECK(Clock::now() - started < std::chrono::seconds(2));
    auto info = f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token);
    CHECK_EQ(info.json.get_string("state"), std::string("Failed"));
    CHECK(info.json.get_string("errorMessage").find("shut down") != std::string::npos);
    CHECK(info.json.get_int("numberRecordsProcessed") < 20000);
}

// ---- search ------------------------------------------------------------------------

TEST(search_index, recycle_bin_records_are_not_found) {
    Fixture f;
    const std::string id = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Zebulon Widgets"}}));
    auto hits = [&] {
        return f.api.get("/services/data/v1/search?q=Zebulon", f.admin_token).json.at("searchRecords").size();
    };
    CHECK_EQ(hits(), size_t{1});
    REQUIRE_EQ(f.api.del("/services/data/v1/sobjects/Account/" + id, f.admin_token).status, 204);
    CHECK_EQ(hits(), size_t{0});
    REQUIRE_EQ(f.api.post("/services/data/v1/recyclebin/" + id + "/undelete", json::Value::object(), f.admin_token).status,
               200);
    CHECK_EQ(hits(), size_t{1});
}

// ---- bounded caches ----------------------------------------------------------------

TEST(query_exec, cursors_expire_and_are_capped) {
    auto rows = [] {
        std::deque<json::Value> d;
        for (int i = 0; i < 3; ++i) d.push_back(json::Value(i));
        return d;
    };
    query::CursorStore store;
    const int64_t t0 = 1000000;
    const std::string first = store.open("org", "u1", rows(), 5, 2, t0);
    query::QueryResult r;
    REQUIRE(store.next(first, "org", "u1", 1, &r, t0 + 60000));
    REQUIRE(!r.done);
    // Idle longer than kIdleMs: gone.
    CHECK(!store.next(r.next_cursor, "org", "u1", 1, &r, t0 + 60000 + query::CursorStore::kIdleMs + 1));

    // At most kMaxPerUser per user; the least recently used go first.
    std::vector<std::string> ids;
    for (size_t i = 0; i < query::CursorStore::kMaxPerUser + 2; ++i) {
        ids.push_back(store.open("org", "u2", rows(), 5, 2, t0 + static_cast<int64_t>(i)));
    }
    const std::string other = store.open("org", "u3", rows(), 5, 2, t0);
    CHECK_EQ(store.open_cursors(), query::CursorStore::kMaxPerUser + 1);
    CHECK(!store.next(ids[0], "org", "u2", 1, &r, t0 + 100));
    CHECK(!store.next(ids[1], "org", "u2", 1, &r, t0 + 100));
    CHECK(store.next(ids.back(), "org", "u2", 1, &r, t0 + 100));
    CHECK(store.next(other, "org", "u3", 1, &r, t0 + 100));
    CHECK(store.prune(t0 + query::CursorStore::kIdleMs * 2) > 0);
    CHECK_EQ(store.open_cursors(), size_t{0});
}

TEST(api_auth, revocations_and_failures_are_forgotten) {
    auth::TokenService tokens(std::string(32, 'k'), 3600);
    auth::TokenClaims claims;
    claims.org_id = "00D000000000001AAA";
    claims.user_id = "005000000000001AAA";
    const std::string token = tokens.issue(claims);
    auth::TokenClaims out;
    std::string why;
    REQUIRE(tokens.verify(token, &out, &why));
    tokens.revoke(out.token_id, out.expires_at);
    CHECK(!tokens.verify(token, &out, &why));
    CHECK_EQ(why, std::string("token revoked"));
    const int64_t now = timeutil::now_ms();
    CHECK_EQ(tokens.prune(now), size_t{0});  // still needed: the token hasn't expired
    CHECK(!tokens.verify(token, &out, &why));
    const std::string refresh = tokens.issue_refresh("o", "u", 1);
    CHECK_EQ(tokens.prune(out.expires_at + 1), size_t{1});
    CHECK_EQ(tokens.prune(now + 2 * timeutil::kMsPerDay), size_t{1});  // the expired refresh token
    auth::TokenService::RefreshEntry entry;
    CHECK(!tokens.redeem_refresh(refresh, &entry));

    // Failed logins for made-up usernames don't accumulate forever.
    engine::OrgRegistry registry("", 1000);
    engine::OrgRegistry::NewOrg spec;
    spec.name = "Failures";
    spec.admin_username = testing::address("real", "failures");
    spec.admin_password = "Failures2026";
    registry.create(spec);
    services::Outbox outbox;
    api::AuthSettings settings;
    settings.pbkdf2_iterations = 1000;
    settings.lockout_minutes = 15;
    api::Authenticator authn(registry, tokens, outbox, settings);
    auto fail = [&](const std::string& user) {
        try {
            authn.password_login(user, "wrong-password-1", "127.0.0.1");
        } catch (const ApiError&) {
        }
    };
    for (int i = 0; i < 50; ++i) fail(testing::address("ghost" + std::to_string(i), "failures"));
    for (int i = 0; i < 5; ++i) fail(spec.admin_username);  // locked out
    CHECK_EQ(authn.tracked_usernames(), size_t{51});
    const int64_t later = timeutil::now_ms();
    CHECK_EQ(authn.prune(later), size_t{0});
    // After the lockout window the ghosts go; so does the lockout once it ends.
    CHECK_EQ(authn.prune(later + 16 * timeutil::kMsPerMinute), size_t{51});
    CHECK_EQ(authn.tracked_usernames(), size_t{0});
}

TEST(formula, compiled_formula_cache_is_bounded) {
    engine::FormulaCache& cache = engine::FormulaCache::instance();
    for (int i = 0; i < 1500; ++i) cache.get("1 + " + std::to_string(i));
    CHECK(cache.size() <= 1000);
    CHECK(cache.get("1 + 1499") != nullptr);  // recompiled after eviction if needed
}
