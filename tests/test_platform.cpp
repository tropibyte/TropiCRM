// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Log archiving and point-in-time restore, the metadata API, and change
// data capture.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include "harness.hpp"
#include "engine/restore.hpp"
#include "engine/transaction.hpp"
#include "services/change_events.hpp"
#include "storage/database.hpp"
#include "util/crypto.hpp"
#include "util/time.hpp"

using namespace tcrm;
using testing::Fixture;
namespace fs = std::filesystem;

namespace {

const std::string kBase = "/services/data/v1";

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() / ("tropicrm-platform-" + crypto::to_hex(crypto::random_bytes(6)));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

/// A moment strictly between the changes before and after it.
int64_t moment() {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const int64_t t = timeutil::now_ms();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return t;
}

Config persistent_config(const TempDir& data, const TempDir& archive) {
    Config c = testing::test_config();
    c.set("data.dir", data.path.string());
    c.set("data.archive_dir", archive.path.string());
    c.set("data.sync_writes", "false");
    return c;
}

std::string name_then(const storage::Database& db, const std::string& object, const std::string& id) {
    const storage::Table* t = db.find_table(object);
    const Record* r = t ? t->get(id) : nullptr;
    if (r == nullptr) return "<missing>";
    if (r->is_deleted()) return "<deleted>";
    return r->text("Name");
}

std::string name_now(testing::TestApp& api, const std::string& token, const std::string& id) {
    auto r = api.get(kBase + "/sobjects/Account/" + id, token);
    return r.status == 200 ? r.json.get_string("Name") : "<" + std::to_string(r.status) + ">";
}

json::Value events(Fixture& f, const std::string& query, int expect_status = 200) {
    auto r = f.api.get(kBase + "/cdc/events" + query, f.admin_token);
    if (r.status != expect_status) {
        testing::record_failure(__FILE__, __LINE__, "cdc read: " + std::to_string(r.status) + " " + r.body);
    }
    return r.json;
}

}  // namespace

// ---- archive and point-in-time restore -------------------------------------

TEST(pitr, the_log_is_archived_and_any_moment_can_be_rebuilt) {
    TempDir data;
    TempDir archive;
    std::string org_id;
    std::string a, b;
    int64_t t1 = 0, t2 = 0, t3 = 0;
    {
        testing::TestApp api(persistent_config(data, archive));
        const std::string admin = testing::address("admin");
        org_id = api.signup("Acme", admin, Fixture::kPassword);
        const std::string token = api.login(admin, Fixture::kPassword);
        a = api.create(token, "Account", json::parse(R"({"Name":"Alpha"})"));
        api.app.registry().snapshot_if_needed(0);  // base 0 (empty), log 0, base 1
        t1 = moment();
        REQUIRE_EQ(api.patch(kBase + "/sobjects/Account/" + a, json::parse(R"({"Name":"Beta"})"), token).status, 204);
        b = api.create(token, "Account", json::parse(R"({"Name":"Bravo"})"));
        api.app.registry().snapshot_if_needed(0);  // log 1, base 2
        t2 = moment();
        REQUIRE_EQ(api.patch(kBase + "/sobjects/Account/" + a, json::parse(R"({"Name":"Gamma"})"), token).status, 204);
        REQUIRE_EQ(api.del(kBase + "/sobjects/Account/" + b, token).status, 204);
        t3 = moment();
        // A rolled-back request leaves nothing to restore.
        api.call("POST", kBase + "/composite",
                 R"({"allOrNone":true,"compositeRequest":[
                     {"method":"PATCH","url":"/services/data/v1/sobjects/Account/)" + a + R"(","referenceId":"x","body":{"Name":"Never"}},
                     {"method":"POST","url":"/services/data/v1/sobjects/Nope","referenceId":"y","body":{}}]})",
                 token);
        CHECK_EQ(name_now(api, token, a), "Gamma");

        const std::string dir = (archive.path / org_id).string();
        CHECK(fs::exists(fs::path(dir) / "0000000000.base.jsonl"));
        CHECK(fs::exists(fs::path(dir) / "0000000001.wal.log"));
        CHECK(fs::exists(fs::path(dir) / "0000000002.base.jsonl"));
        const std::string live = api.app.registry().org_dir(org_id);

        storage::Database at_t1;
        storage::Database::RestoreInfo info;
        std::string error;
        REQUIRE(at_t1.restore_point_in_time(dir, live, t1, &info, &error));
        CHECK_EQ(info.base_seq, uint64_t{1});
        CHECK_EQ(name_then(at_t1, "Account", a), "Alpha");
        CHECK_EQ(name_then(at_t1, "Account", b), "<missing>");

        storage::Database at_t2;
        REQUIRE(at_t2.restore_point_in_time(dir, live, t2, &info, &error));
        CHECK_EQ(info.base_seq, uint64_t{2});
        CHECK_EQ(name_then(at_t2, "Account", a), "Beta");
        CHECK_EQ(name_then(at_t2, "Account", b), "Bravo");

        // Past the last base: the live log fills in.
        storage::Database at_t3;
        REQUIRE(at_t3.restore_point_in_time(dir, live, t3, &info, &error));
        CHECK(info.used_live_log);
        CHECK_EQ(name_then(at_t3, "Account", a), "Gamma");
        CHECK_EQ(name_then(at_t3, "Account", b), "<deleted>");

        // Without the live log, t3 is as of the last archived change.
        storage::Database archived_only;
        REQUIRE(archived_only.restore_point_in_time(dir, "", t3, &info, &error));
        CHECK_EQ(name_then(archived_only, "Account", a), "Beta");

        // A restored copy is an org directory the server can open.
        TempDir out;
        REQUIRE(at_t2.write_to((out.path / "orgs" / org_id).string(), &error));
        Config oc = testing::test_config();
        oc.set("data.dir", out.path.string());
        testing::TestApp restored(oc);
        const std::string rtoken = restored.login(admin, Fixture::kPassword);
        CHECK_EQ(name_now(restored, rtoken, a), "Beta");
        CHECK_EQ(name_now(restored, rtoken, b), "Bravo");

        // Put some records back in the live org.
        auto org = api.app.registry().find(org_id);
        engine::RecordRestoreResult res = engine::restore_records(api.app.records(), org, at_t2, "Account", {a}, false);
        CHECK_EQ(res.restored, size_t{1});
        CHECK_EQ(name_now(api, token, a), "Beta");
        CHECK_EQ(name_now(api, token, b), "<404>");
        res = engine::restore_records(api.app.records(), org, at_t2, "Account", {b}, false);
        CHECK_EQ(res.undeleted, size_t{1});
        CHECK_EQ(name_now(api, token, b), "Bravo");
        // All of them, as of t1: b didn't exist yet, so --delete-newer bins it.
        res = engine::restore_records(api.app.records(), org, at_t1, "Account", {}, true);
        CHECK_EQ(res.restored, size_t{1});
        CHECK_EQ(res.deleted, size_t{1});
        CHECK_EQ(name_now(api, token, a), "Alpha");
        CHECK_EQ(name_now(api, token, b), "<404>");
        res = engine::restore_records(api.app.records(), org, at_t1, "Account", {a}, false);
        CHECK_EQ(res.unchanged, size_t{1});
        // Before archiving began there's nothing to restore from... except
        // the empty base 0, which is as of the epoch.
        storage::Database too_early;
        CHECK(too_early.restore_point_in_time(dir, live, 1, &info, &error));
        CHECK_EQ(name_then(too_early, "Account", a), "<missing>");
        storage::Database nowhere;
        CHECK(!nowhere.restore_point_in_time((archive.path / "nope").string(), "", t1, &info, &error));
    }
    // The server restarts with the same numbering: later entries continue it.
    {
        testing::TestApp api(persistent_config(data, archive));
        auto org = api.app.registry().find(org_id);
        uint64_t lsn = 0;
        {
            engine::OrgReadLock lock(*org);
            lsn = org->db.lsn();
        }
        CHECK(lsn > 0);
        const std::string token = api.login(testing::address("admin"), Fixture::kPassword);
        CHECK_EQ(name_now(api, token, a), "Alpha");
        api.create(token, "Account", json::parse(R"({"Name":"Charlie"})"));
        engine::OrgReadLock lock(*org);
        CHECK(org->db.lsn() > lsn);
    }
}

TEST(pitr, a_snapshot_that_the_log_outlived_is_not_replayed_twice) {
    TempDir dir;
    {
        storage::Database db(dir.path.string());
        std::string error;
        REQUIRE(db.open(&error));
        Record r;
        r.id = "001000000000001AAA";
        r.object = "Account";
        r.set("Name", FieldValue::string("one"));
        db.put(r);
        db.put_meta("k", json::Value(1));
        // Keep the log as it was, as if the server died between writing the
        // snapshot and emptying the log.
        fs::copy_file(dir.path / "wal.log", dir.path / "wal.keep");
        REQUIRE(db.snapshot(&error));
        r.set("Name", FieldValue::string("two"));
        db.put(r);
        db.close();
        // Old entries, then the new one.
        std::ifstream old_log(dir.path / "wal.keep", std::ios::binary);
        std::ifstream new_log(dir.path / "wal.log", std::ios::binary);
        std::stringstream both;
        both << old_log.rdbuf() << new_log.rdbuf();
        std::ofstream(dir.path / "wal.log", std::ios::binary | std::ios::trunc) << both.str();
    }
    storage::Database db(dir.path.string());
    std::string error;
    REQUIRE(db.open(&error));
    CHECK_EQ(db.find_table("Account")->get("001000000000001AAA")->text("Name"), "two");
    CHECK_EQ(db.lsn(), uint64_t{3});
}

// ---- metadata --------------------------------------------------------------

TEST(metadata, export_diff_and_deploy_between_orgs) {
    Fixture sandbox;
    Fixture prod;
    auto& s = sandbox;
    // Build configuration in the sandbox.
    REQUIRE_EQ(s.api.post(kBase + "/tooling/objects",
                          s.obj({{"name", "Invoice__c"}, {"label", "Invoice"}, {"sharingModel", "PublicRead"}}),
                          s.admin_token)
                   .status,
               201);
    REQUIRE_EQ(s.api.post(kBase + "/tooling/objects/Invoice__c/fields",
                          json::parse(R"({"name":"Total__c","label":"Total","type":"currency"})"), s.admin_token)
                   .status,
               201);
    REQUIRE_EQ(s.api.post(kBase + "/tooling/objects/Invoice__c/fields",
                          json::parse(R"({"name":"Double__c","label":"Double","type":"formula","returnType":"currency","formula":"Total__c * 2"})"),
                          s.admin_token)
                   .status,
               201);
    REQUIRE_EQ(s.api.post(kBase + "/tooling/objects/Account/fields",
                          json::parse(R"({"name":"Tier__c","label":"Tier","type":"picklist","picklistValues":[{"value":"Gold"},{"value":"Silver"}]})"),
                          s.admin_token)
                   .status,
               201);
    REQUIRE_EQ(s.api.post(kBase + "/tooling/validationRules",
                          json::parse(R"({"object":"Invoice__c","name":"No negatives","errorConditionFormula":"Total__c < 0","errorMessage":"Negative"})"),
                          s.admin_token)
                   .status,
               201);
    json::Value wf = json::parse(R"j({"object":"Account","name":"Gold follow-up","criteria":"ISPICKVAL(Tier__c, \"Gold\")",
        "onUpdate":false,"actions":[{"type":"EmailAlert","recipient":"owner","subject":"Gold!"}]})j");
    REQUIRE_EQ(s.api.post(kBase + "/tooling/workflowRules", wf, s.admin_token).status, 201);

    auto exported = s.api.get(kBase + "/tooling/metadata", s.admin_token);
    REQUIRE_EQ(exported.status, 200);
    const json::Value pkg = exported.json;
    CHECK_EQ(pkg.get_int("version"), int64_t{1});
    CHECK(exported.body.find("\"id\"") == std::string::npos || exported.body.find("keyPrefix") == std::string::npos);

    // Diff against production: everything is new.
    json::Value body = json::Value::object();
    body.set("package", pkg);
    auto diff = prod.api.post(kBase + "/tooling/metadata/diff", body, prod.admin_token);
    REQUIRE_EQ(diff.status, 200);
    CHECK(diff.json.at("summary").get_int("create") >= 6);
    CHECK_EQ(diff.json.at("summary").get_int("delete"), int64_t{0});
    // Diff changes nothing.
    CHECK_EQ(prod.api.get(kBase + "/sobjects/Invoice__c/describe", prod.admin_token).status, 404);

    // A check-only deploy validates and rolls back.
    body.set("checkOnly", true);
    auto check = prod.api.post(kBase + "/tooling/metadata/deploy", body, prod.admin_token);
    REQUIRE_EQ(check.status, 200);
    CHECK(check.json.get_bool("checkOnly"));
    CHECK_EQ(prod.api.get(kBase + "/sobjects/Invoice__c/describe", prod.admin_token).status, 404);

    body.set("checkOnly", false);
    auto deploy = prod.api.post(kBase + "/tooling/metadata/deploy", body, prod.admin_token);
    REQUIRE_EQ(deploy.status, 200);
    CHECK(deploy.json.get_bool("success"));
    // It works in production.
    const std::string inv = prod.api.create(prod.admin_token, "Invoice__c", prod.obj({{"Name", "INV-1"}, {"Total__c", 21}}));
    CHECK_EQ(prod.api.get(kBase + "/sobjects/Invoice__c/" + inv, prod.admin_token).json.get_double("Double__c"), 42.0);
    CHECK_EQ(prod.api.post(kBase + "/sobjects/Invoice__c", prod.obj({{"Name", "INV-2"}, {"Total__c", -1}}),
                           prod.admin_token)
                 .status,
             400);
    CHECK_EQ(prod.api.get(kBase + "/tooling/sharing", prod.admin_token)
                 .json.at("organizationWideDefaults")
                 .get_string("Invoice__c"),
             "PublicRead");

    // Deploying the same package again changes nothing.
    auto again = prod.api.post(kBase + "/tooling/metadata/diff", body, prod.admin_token);
    CHECK_EQ(again.json.at("changes").size(), size_t{0});

    // Change in the sandbox, deploy the update.
    REQUIRE_EQ(s.api.patch(kBase + "/tooling/objects/Invoice__c/fields/Total__c", s.obj({{"label", "Grand Total"}}),
                           s.admin_token)
                   .status,
               200);
    body.set("package", s.api.get(kBase + "/tooling/metadata", s.admin_token).json);
    auto update = prod.api.post(kBase + "/tooling/metadata/deploy", body, prod.admin_token);
    REQUIRE_EQ(update.status, 200);
    REQUIRE_EQ(update.json.at("changes").size(), size_t{1});
    CHECK_EQ(update.json.at("changes")[0].get_string("name"), "Invoice__c.Total__c");
    CHECK_EQ(update.json.at("changes")[0].get_string("action"), "update");

    // Production-only additions survive unless the deploy is destructive.
    REQUIRE_EQ(prod.api.post(kBase + "/tooling/validationRules",
                             json::parse(R"({"object":"Account","name":"Prod only","errorConditionFormula":"false","errorMessage":"x"})"),
                             prod.admin_token)
                   .status,
               201);
    CHECK_EQ(prod.api.post(kBase + "/tooling/metadata/diff", body, prod.admin_token).json.at("changes").size(),
             size_t{0});
    body.set("allowDestructive", true);
    auto destructive = prod.api.post(kBase + "/tooling/metadata/diff", body, prod.admin_token);
    REQUIRE_EQ(destructive.json.at("changes").size(), size_t{1});
    CHECK_EQ(destructive.json.at("changes")[0].get_string("action"), "delete");
}

TEST(metadata, a_failing_deploy_changes_nothing) {
    Fixture f;
    json::Value pkg = json::parse(R"({"version":1,
        "objects":[{"name":"Widget__c","custom":true,"label":"Widget","fields":[{"name":"Size__c","label":"Size","type":"number"}]}],
        "validationRules":[{"object":"Widget__c","name":"Bad","errorConditionFormula":"Size__c >","errorMessage":"x"}]})");
    json::Value body = json::Value::object();
    body.set("package", pkg);
    auto r = f.api.post(kBase + "/tooling/metadata/deploy", body, f.admin_token);
    CHECK_EQ(r.status, 400);
    CHECK(r.body.find("validationRule Widget__c.Bad") != std::string::npos);
    // The object created before the failure is gone again.
    CHECK_EQ(f.api.get(kBase + "/sobjects/Widget__c/describe", f.admin_token).status, 404);
    CHECK(f.api.get(kBase + "/tooling/metadata", f.admin_token).body.find("Widget__c") == std::string::npos);

    // A field can't change what it is.
    REQUIRE_EQ(f.api.post(kBase + "/tooling/objects/Account/fields",
                          json::parse(R"({"name":"Code__c","label":"Code","type":"text","length":10})"), f.admin_token)
                   .status,
               201);
    body.set("package", json::parse(R"({"objects":[{"name":"Account","custom":false,"fields":[{"name":"Code__c","type":"number"}]}]})"));
    auto change_type = f.api.post(kBase + "/tooling/metadata/deploy", body, f.admin_token);
    CHECK_EQ(change_type.status, 400);
    CHECK(change_type.body.find("CANNOT_MODIFY") != std::string::npos);
    // Unknown users in a package are refused.
    body.set("package", json::parse(R"({"assignmentRules":[{"object":"Lead","name":"R","criteria":"true","userNames":["ghost@nowhere.test"]}]})"));
    CHECK_EQ(f.api.post(kBase + "/tooling/metadata/deploy", body, f.admin_token).status, 400);
    // Permissions: profiles need Manage Users; a standard user can't deploy.
    f.api.create_user(f.admin_token, testing::address("rep"), "Rep", "Standard User", Fixture::kPassword);
    const std::string rep = f.api.login(testing::address("rep"), Fixture::kPassword);
    body.set("package", json::parse(R"({"validationRules":[]})"));
    CHECK_EQ(f.api.post(kBase + "/tooling/metadata/deploy", body, rep).status, 403);
    CHECK_EQ(f.api.get(kBase + "/tooling/metadata", rep).status, 403);
}

TEST(metadata, profiles_and_users_move_by_name) {
    Fixture a;
    Fixture b;
    // Same username in both orgs isn't possible; usernames differ by org, so
    // the rule names a user that exists in the target only.
    const std::string agent_b = b.api.create_user(b.admin_token, testing::address("agent", "beta"), "Agent",
                                                  "Standard User", Fixture::kPassword);
    json::Value pkg = json::parse(R"({"assignmentRules":[{"object":"Case","name":"All cases","criteria":"true",
        "userNames":[")" + testing::address("agent", "beta") + R"("],"sortOrder":1}],
        "profiles":[{"name":"Support Agent","objectPermissions":{"Case":{"read":true,"create":true,"edit":true}}}]})");
    json::Value body = json::Value::object();
    body.set("package", pkg);
    auto r = b.api.post(kBase + "/tooling/metadata/deploy", body, b.admin_token);
    REQUIRE_EQ(r.status, 200);
    auto rules = b.api.get(kBase + "/tooling/assignmentRules", b.admin_token);
    REQUIRE_EQ(rules.json.at("records").size(), size_t{1});
    CHECK_EQ(rules.json.at("records")[0].at("userIds")[0].as_string(), agent_b);
    bool found = false;
    const auto profiles = b.api.get(kBase + "/tooling/profiles", b.admin_token);
    for (const json::Value& p : profiles.json.at("records").as_array()) {
        if (p.get_string("name") == "Support Agent") {
            found = true;
            CHECK(p.at("objectPermissions").at("Case").get_bool("edit"));
        }
    }
    CHECK(found);
    // Exported from b, the rule names the user, not the id.
    const std::string exported = b.api.get(kBase + "/tooling/metadata", b.admin_token).body;
    CHECK(exported.find(testing::address("agent", "beta")) != std::string::npos);
    CHECK(exported.find(agent_b) == std::string::npos);
    // The System Administrator profile keeps Modify All Data.
    body.set("package", json::parse(R"({"profiles":[{"name":"System Administrator","modifyAllData":false}]})"));
    CHECK_EQ(b.api.post(kBase + "/tooling/metadata/deploy", body, b.admin_token).status, 400);
    (void)a;
}

// ---- change data capture ---------------------------------------------------

TEST(cdc, events_are_captured_for_selected_objects) {
    Fixture f;
    const std::string before = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Before capture"}}));
    REQUIRE_EQ(f.api.put(kBase + "/tooling/changeDataCapture", json::parse(R"({"entities":["account","Contact"]})"),
                         f.admin_token)
                   .status,
               200);
    CHECK_EQ(f.api.get(kBase + "/tooling/changeDataCapture", f.admin_token).json.at("entities")[0].as_string(),
             "Account");
    CHECK_EQ(f.api.put(kBase + "/tooling/changeDataCapture", json::parse(R"({"entities":["Nope"]})"), f.admin_token)
                 .status,
             400);

    // Nothing yet.
    json::Value page = events(f, "?replayId=-2");
    CHECK_EQ(page.at("events").size(), size_t{0});
    CHECK_EQ(page.get_int("latestReplayId"), int64_t{0});

    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Acme"}, {"Industry", "Energy"}}));
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Account/" + acct, f.obj({{"Name", "Acme 2"}, {"Industry", json::Value()}}),
                           f.admin_token)
                   .status,
               204);
    f.api.create(f.admin_token, "Lead", f.obj({{"LastName", "Not captured"}, {"Company", "X"}}));
    REQUIRE_EQ(f.api.del(kBase + "/sobjects/Account/" + acct, f.admin_token).status, 204);
    REQUIRE_EQ(f.api.post(kBase + "/recyclebin/" + acct + "/undelete", json::Value::object(), f.admin_token).status, 200);
    // A rolled-back request publishes nothing.
    f.api.call("POST", kBase + "/composite",
               R"({"allOrNone":true,"compositeRequest":[
                   {"method":"PATCH","url":"/services/data/v1/sobjects/Account/)" + acct + R"(","referenceId":"x","body":{"Name":"Never"}},
                   {"method":"POST","url":"/services/data/v1/sobjects/Nope","referenceId":"y","body":{}}]})",
               f.admin_token);
    CHECK_EQ(f.api.get(kBase + "/sobjects/Account/" + acct, f.admin_token).json.get_string("Name"), "Acme 2");

    const json::Value all = events(f, "?replayId=-2");
    const json::Value& list = all.at("events");
    REQUIRE_EQ(list.size(), size_t{4});
    CHECK_EQ(list[0].get_string("changeType"), "CREATE");
    CHECK_EQ(list[0].get_string("recordId"), acct);
    CHECK_EQ(list[0].at("fields").get_string("Name"), "Acme");
    CHECK_EQ(list[1].get_string("changeType"), "UPDATE");
    CHECK_EQ(list[1].at("fields").get_string("Name"), "Acme 2");
    CHECK(list[1].at("fields").contains("Industry"));
    CHECK(list[1].at("fields").at("Industry").is_null());
    CHECK(!list[1].at("fields").contains("OwnerId"));  // unchanged fields aren't sent
    CHECK_EQ(list[2].get_string("changeType"), "DELETE");
    CHECK_EQ(list[3].get_string("changeType"), "UNDELETE");
    CHECK(list[0].get_int("replayId") < list[3].get_int("replayId"));
    CHECK(f.api.get(kBase + "/cdc/events?replayId=-2", f.admin_token).body.find(before) == std::string::npos);

    // Resume from a replay id; filter; page.
    const int64_t second = list[1].get_int("replayId");
    page = events(f, "?replayId=" + std::to_string(second));
    CHECK_EQ(page.at("events").size(), size_t{2});
    page = events(f, "?replayId=-2&limit=1");
    CHECK_EQ(page.at("events").size(), size_t{1});
    page = events(f, "?replayId=-2&entities=Contact");
    CHECK_EQ(page.at("events").size(), size_t{0});
    // -1: only what happens from now on.
    page = events(f, "?replayId=-1");
    CHECK_EQ(page.at("events").size(), size_t{0});
    CHECK_EQ(page.get_int("latestReplayId"), list[3].get_int("replayId"));
    // An id this server never issued.
    events(f, "?replayId=999999", 410);
    events(f, "?replayId=abc", 400);
    // Only View All Data reads the stream.
    f.api.create_user(f.admin_token, testing::address("rep"), "Rep", "Standard User", Fixture::kPassword);
    const std::string rep = f.api.login(testing::address("rep"), Fixture::kPassword);
    CHECK_EQ(f.api.get(kBase + "/cdc/events", rep).status, 403);
}

TEST(cdc, long_poll_wakes_on_a_change) {
    Fixture f;
    REQUIRE_EQ(f.api.put(kBase + "/tooling/changeDataCapture", json::parse(R"({"entities":["Account"]})"), f.admin_token)
                   .status,
               200);
    services::ChangeEventService& cdc = f.api.app.changes();
    services::ChangeEventService::Page page;
    std::thread writer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        f.api.create(f.admin_token, "Account", f.obj({{"Name", "Wake up"}}));
    });
    const auto started = std::chrono::steady_clock::now();
    REQUIRE(cdc.read(f.org_id, -1, 10, {}, 5000, &page));
    writer.join();
    CHECK_EQ(page.events.size(), size_t{1});
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(4));
    // Timing out returns an empty page.
    services::ChangeEventService::Page empty;
    REQUIRE(cdc.read(f.org_id, page.latest, 10, {}, 50, &empty));
    CHECK(empty.events.empty());
}

TEST(cdc, events_survive_a_restart_and_old_ones_expire) {
    TempDir data;
    TempDir archive;
    int64_t last = 0;
    std::string org_id;
    {
        testing::TestApp api(persistent_config(data, archive));
        org_id = api.signup("Acme", testing::address("admin"), Fixture::kPassword);
        const std::string token = api.login(testing::address("admin"), Fixture::kPassword);
        REQUIRE_EQ(api.put(kBase + "/tooling/changeDataCapture", json::parse(R"({"entities":["Account"]})"), token).status,
                   200);
        for (int i = 0; i < 5; ++i) api.create(token, "Account", json::parse(R"({"Name":"A)" + std::to_string(i) + R"("})"));
        last = api.get(kBase + "/cdc/events?replayId=-2", token).json.get_int("latestReplayId");
        CHECK_EQ(last, int64_t{5});
    }
    {
        testing::TestApp api(persistent_config(data, archive));
        const std::string token = api.login(testing::address("admin"), Fixture::kPassword);
        auto page = api.get(kBase + "/cdc/events?replayId=2", token);
        REQUIRE_EQ(page.status, 200);
        CHECK_EQ(page.json.at("events").size(), size_t{3});
        api.create(token, "Account", json::parse(R"({"Name":"B"})"));
        page = api.get(kBase + "/cdc/events?replayId=5", token);
        REQUIRE_EQ(page.json.at("events").size(), size_t{1});
        CHECK_EQ(page.json.at("events")[0].get_int("replayId"), int64_t{6});
    }
    // A small cap: older events go, and a reader behind them is told.
    Config c = persistent_config(data, archive);
    c.set("cdc.max_events", "3");
    testing::TestApp api(c);
    const std::string token = api.login(testing::address("admin"), Fixture::kPassword);
    for (int i = 0; i < 4; ++i) api.create(token, "Account", json::parse(R"({"Name":"C)" + std::to_string(i) + R"("})"));
    auto page = api.get(kBase + "/cdc/events?replayId=-2", token);
    CHECK_EQ(page.json.at("events").size(), size_t{3});
    CHECK_EQ(page.json.get_int("earliestReplayId"), int64_t{8});
    CHECK_EQ(api.get(kBase + "/cdc/events?replayId=5", token).status, 410);
    CHECK_EQ(api.get(kBase + "/cdc/events?replayId=7", token).status, 200);
}
