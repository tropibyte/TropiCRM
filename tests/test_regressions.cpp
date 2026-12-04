// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Regression tests for defects found in the December 2026 review: stale
// indexes and roll-ups, JSON that couldn't be read back, crashes reachable
// from the API, injection through string building, and privilege checks.

#include <chrono>
#include <filesystem>
#include <thread>

#include "harness.hpp"
#include "storage/database.hpp"
#include "util/crypto.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"
#include "util/url.hpp"

using namespace tcrm;
using testing::Fixture;
namespace fs = std::filesystem;

namespace {

std::string error_code(const testing::TestApp::Resp& r) {
    if (r.json.is_array() && !r.json.empty()) return r.json[0].get_string("errorCode");
    return r.json.get_string("error");
}

json::Value get_record(Fixture& f, const std::string& object, const std::string& id) {
    auto r = f.api.get("/services/data/v1/sobjects/" + object + "/" + id, f.admin_token);
    if (r.status != 200) testing::record_failure(__FILE__, __LINE__, "get failed: " + r.body);
    return r.json;
}

json::Value opportunity(Fixture& f, const std::string& account_id, double amount) {
    json::Value v = f.obj({{"Name", "Deal"}, {"StageName", "Prospecting"}, {"CloseDate", "2026-12-01"}, {"Amount", amount}});
    if (!account_id.empty()) v.set("AccountId", account_id);
    return v;
}

int64_t opp_count(Fixture& f, const std::string& account_id) {
    return get_record(f, "Account", account_id).get_int("NumberOfOpportunities", -1);
}

double opp_total(Fixture& f, const std::string& account_id) {
    return get_record(f, "Account", account_id).get_double("TotalOpportunityAmount", -1);
}

template <typename Pred>
bool wait_for(Pred pred) {
    for (int i = 0; i < 500; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() / ("tropicrm-regress-" + crypto::to_hex(crypto::random_bytes(6)));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::string make_profile(Fixture& f, const std::string& name, const std::string& clone_from, const json::Value& patch) {
    auto p = f.api.post("/services/data/v1/tooling/profiles", f.obj({{"name", name}, {"cloneFrom", clone_from}}),
                        f.admin_token);
    if (p.status != 201) {
        testing::record_failure(__FILE__, __LINE__, "profile create failed: " + p.body);
        throw testing::AbortTest("profile");
    }
    const std::string id = p.json.get_string("id");
    if (patch.size() > 0) {
        auto r = f.api.patch("/services/data/v1/tooling/profiles/" + id, patch, f.admin_token);
        if (r.status != 200) {
            testing::record_failure(__FILE__, __LINE__, "profile patch failed: " + r.body);
            throw testing::AbortTest("profile");
        }
    }
    return id;
}

}  // namespace

// ---- indexes and roll-ups ---------------------------------------------------

TEST(rollup_consistency, clearing_an_indexed_field_removes_it_from_the_index) {
    Fixture f;
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/objects/Account/fields",
                          json::parse(R"({"name":"Code__c","type":"string","length":20,"externalId":true})"),
                          f.admin_token)
                   .status,
               201);
    const std::string a = f.api.create(f.admin_token, "Account", f.obj({{"Name", "First"}, {"Code__c", "X1"}}));
    REQUIRE_EQ(f.api.patch("/services/data/v1/sobjects/Account/" + a, f.obj({{"Code__c", nullptr}}), f.admin_token).status,
               204);
    // The value is free again: the cleared record no longer holds it.
    auto b = f.api.post("/services/data/v1/sobjects/Account", f.obj({{"Name", "Second"}, {"Code__c", "X1"}}),
                        f.admin_token);
    CHECK_EQ(b.status, 201);
}

TEST(rollup_consistency, cleared_lookup_leaves_the_parent) {
    Fixture f;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Parent"}}));
    const std::string opp = f.api.create(f.admin_token, "Opportunity", opportunity(f, acct, 100));
    CHECK_EQ(opp_count(f, acct), int64_t{1});
    REQUIRE_EQ(
        f.api.patch("/services/data/v1/sobjects/Opportunity/" + opp, f.obj({{"AccountId", nullptr}}), f.admin_token).status,
        204);
    CHECK_EQ(opp_count(f, acct), int64_t{0});
    CHECK_NEAR(opp_total(f, acct), 0.0, 1e-9);
    // The child relationship no longer lists it either.
    auto q = f.api.query("SELECT Name, (SELECT Id FROM Opportunities) FROM Account WHERE Id = '" + acct + "'",
                         f.admin_token);
    REQUIRE_EQ(q.status, 200);
    CHECK(q.json.at("records")[0].at("Opportunities").is_null());
}

TEST(rollup_consistency, moving_a_child_updates_both_parents) {
    Fixture f;
    const std::string a = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Old Parent"}}));
    const std::string b = f.api.create(f.admin_token, "Account", f.obj({{"Name", "New Parent"}}));
    const std::string opp = f.api.create(f.admin_token, "Opportunity", opportunity(f, a, 250));
    f.api.create(f.admin_token, "Opportunity", opportunity(f, a, 50));
    REQUIRE_EQ(f.api.patch("/services/data/v1/sobjects/Opportunity/" + opp, f.obj({{"AccountId", b}}), f.admin_token).status,
               204);
    CHECK_EQ(opp_count(f, a), int64_t{1});
    CHECK_NEAR(opp_total(f, a), 50.0, 1e-9);
    CHECK_EQ(opp_count(f, b), int64_t{1});
    CHECK_NEAR(opp_total(f, b), 250.0, 1e-9);
}

TEST(rollup_consistency, delete_and_undelete_update_the_parent) {
    Fixture f;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Parent"}}));
    const std::string o1 = f.api.create(f.admin_token, "Opportunity", opportunity(f, acct, 100));
    f.api.create(f.admin_token, "Opportunity", opportunity(f, acct, 200));
    CHECK_NEAR(opp_total(f, acct), 300.0, 1e-9);
    REQUIRE_EQ(f.api.del("/services/data/v1/sobjects/Opportunity/" + o1, f.admin_token).status, 204);
    CHECK_EQ(opp_count(f, acct), int64_t{1});
    CHECK_NEAR(opp_total(f, acct), 200.0, 1e-9);
    REQUIRE_EQ(f.api.post("/services/data/v1/recyclebin/" + o1 + "/undelete", json::Value::object(), f.admin_token).status,
               200);
    CHECK_EQ(opp_count(f, acct), int64_t{2});
    CHECK_NEAR(opp_total(f, acct), 300.0, 1e-9);
}

TEST(rollup_consistency, cascade_delete_of_line_items_updates_the_opportunity) {
    Fixture f;
    const std::string product = f.api.create(f.admin_token, "Product2", f.obj({{"Name", "Widget"}, {"ListPrice", 10}}));
    const std::string opp = f.api.create(f.admin_token, "Opportunity", opportunity(f, "", 0));
    const std::string li1 = f.api.create(
        f.admin_token, "OpportunityLineItem",
        f.obj({{"OpportunityId", opp}, {"Product2Id", product}, {"Quantity", 2}, {"UnitPrice", 10}}));
    f.api.create(f.admin_token, "OpportunityLineItem",
                 f.obj({{"OpportunityId", opp}, {"Product2Id", product}, {"Quantity", 1}, {"UnitPrice", 5}}));
    const double before = get_record(f, "Opportunity", opp).get_double("LineItemTotal", -1);
    CHECK_NEAR(before, 25.0, 1e-9);
    REQUIRE_EQ(f.api.del("/services/data/v1/sobjects/OpportunityLineItem/" + li1, f.admin_token).status, 204);
    CHECK_NEAR(get_record(f, "Opportunity", opp).get_double("LineItemTotal", -1), 5.0, 1e-9);
}

TEST(rollup_consistency, merge_moves_children_and_totals) {
    Fixture f;
    const std::string master = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Master"}}));
    const std::string dup = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Duplicate"}}));
    f.api.create(f.admin_token, "Opportunity", opportunity(f, master, 10));
    f.api.create(f.admin_token, "Opportunity", opportunity(f, dup, 32));
    json::Value body = f.obj({{"object", "Account"}, {"masterId", master}});
    json::Value ids = json::Value::array();
    ids.push_back(dup);
    body.set("duplicateIds", ids);
    REQUIRE_EQ(f.api.post("/services/data/v1/actions/merge", body, f.admin_token).status, 200);
    CHECK_EQ(opp_count(f, master), int64_t{2});
    CHECK_NEAR(opp_total(f, master), 42.0, 1e-9);
}

// ---- data that couldn't be stored or read back ---------------------------

TEST(data_integrity, control_characters_round_trip) {
    Fixture f;
    auto created = f.api.call("POST", "/services/data/v1/sobjects/Account",
                              R"({"Name":"Tab\tBell\u0007Back\bFeed\fEsc\u001b"})", f.admin_token);
    REQUIRE_EQ(created.status, 201);
    auto g = f.api.get("/services/data/v1/sobjects/Account/" + created.json.get_string("id"), f.admin_token);
    json::Value parsed;
    REQUIRE(json::try_parse(g.body, &parsed));  // the response is valid JSON
    CHECK_EQ(parsed.get_string("Name"), std::string("Tab\tBell\x07" "Back\bFeed\fEsc\x1b"));
}

TEST(data_integrity, control_characters_survive_the_log) {
    TempDir dir;
    std::string err;
    const std::string name = std::string("a\x01" "b\x1f" "c");
    {
        storage::Database db(dir.path.string());
        REQUIRE(db.open(&err));
        Record r;
        r.id = "001000000000001AAA";
        r.object = "Account";
        r.set("Name", FieldValue::string(name));
        db.put(r);
    }
    storage::Database again(dir.path.string());
    REQUIRE(again.open(&err));
    const storage::Table* t = again.find_table("Account");
    REQUIRE(t != nullptr);
    const Record* r = t->get("001000000000001AAA");
    REQUIRE(r != nullptr);  // the log line used to be unparseable and was skipped
    CHECK_EQ(r->text("Name"), name);
}

TEST(data_integrity, numbers_keep_their_value_in_json) {
    CHECK_EQ(json::Value(123.456).dump(), std::string("123.456"));
    CHECK_EQ(json::Value(0.1).dump(), std::string("0.1"));
    CHECK_EQ(json::Value(3.0).dump(), std::string("3"));
    for (double d : {1e-20, 2.5e-7, 1e70, -9.87654321e300, 1.0 / 3.0}) {
        const json::Value back = json::parse(json::Value(d).dump());
        CHECK_EQ(back.as_double(), d);
    }
}

TEST(data_integrity, leap_day_of_a_400th_year) {
    Fixture f;
    int64_t days = 0;
    CHECK(timeutil::parse_date("2000-02-29", &days));
    CHECK(!timeutil::parse_date("1900-02-29", &days));
    CHECK_EQ(timeutil::days_in_month(2000, 2), 29);
    CHECK_EQ(timeutil::days_in_month(2100, 2), 28);
    auto c = f.api.post("/services/data/v1/sobjects/Contact",
                        f.obj({{"LastName", "Leapling"}, {"Birthdate", "2000-02-29"}}), f.admin_token);
    CHECK_EQ(c.status, 201);
}

TEST(data_integrity, csv_numbers_must_be_whole_values) {
    Fixture f;
    auto job = f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", "Account"}, {"operation", "insert"}}),
                          f.admin_token);
    REQUIRE_EQ(job.status, 201);
    const std::string id = job.json.get_string("id");
    f.api.call("PUT", "/services/data/v1/jobs/ingest/" + id + "/batches",
               "Name,AnnualRevenue\nGood,1500\nTrailing junk,12abc\nHex,0x10\n", f.admin_token,
               {{"Content-Type", "text/csv"}});
    f.api.patch("/services/data/v1/jobs/ingest/" + id, f.obj({{"state", "UploadComplete"}}), f.admin_token);
    REQUIRE(wait_for([&] {
        const std::string s = f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).json.get_string("state");
        return s == "JobComplete" || s == "Failed";
    }));
    auto info = f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token);
    CHECK_EQ(info.json.get_int("numberRecordsFailed"), int64_t{2});
}

TEST(data_integrity, percent_decoding_stays_inside_its_input) {
    const std::string buffer = "a%4F";
    CHECK_EQ(url::percent_decode(std::string_view(buffer.data(), 3)), std::string("a%4"));
    CHECK_EQ(url::percent_decode("%41%"), std::string("A%"));
}

TEST(data_integrity, case_mapping_is_ascii_only) {
    // Bytes of UTF-8 text pass through unchanged (std::tolower on a negative
    // char is undefined, and MSVC debug builds assert on it).
    const std::string text = "Ünïcödé ÄBC";
    CHECK_EQ(str::to_lower(text), std::string("Ünïcödé Äbc"));
    CHECK_EQ(str::to_upper("straße abc"), std::string("STRAßE ABC"));
}

TEST(data_integrity, indexed_text_equality_matches_scans) {
    Fixture f;
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/objects/Account/fields",
                          json::parse(R"({"name":"Code__c","type":"string","length":20,"externalId":true})"),
                          f.admin_token)
                   .status,
               201);
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "Mixed"}, {"Code__c", "AbC-1"}}));
    // Text comparison is case-insensitive whether or not the field is indexed.
    auto q = f.api.query("SELECT Id FROM Account WHERE Code__c = 'abc-1'", f.admin_token);
    REQUIRE_EQ(q.status, 200);
    CHECK_EQ(q.json.get_int("totalSize"), int64_t{1});
}

TEST(data_integrity, date_function_checks_the_day) {
    Fixture f;
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/objects/Account/fields",
                          json::parse(R"j({"name":"Bad__c","type":"formula","returnType":"date","formula":"DATE(2026, 2, 31)"})j"),
                          f.admin_token)
                   .status,
               201);
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/objects/Account/fields",
                          json::parse(R"j({"name":"Leap__c","type":"formula","returnType":"date","formula":"DATE(2024, 2, 29)"})j"),
                          f.admin_token)
                   .status,
               201);
    const json::Value a = get_record(f, "Account", f.api.create(f.admin_token, "Account", f.obj({{"Name", "Dates"}})));
    CHECK(a.at("Bad__c").is_null());  // used to roll over to 2026-03-03
    CHECK_EQ(a.get_string("Leap__c"), std::string("2024-02-29"));
}

TEST(data_integrity, subquery_offset_is_applied) {
    Fixture f;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Parent"}}));
    for (const char* name : {"Able", "Baker", "Charlie"}) {
        f.api.create(f.admin_token, "Contact", f.obj({{"LastName", name}, {"AccountId", acct}}));
    }
    auto q = f.api.query("SELECT Name, (SELECT LastName FROM Contacts ORDER BY LastName OFFSET 1) FROM Account",
                         f.admin_token);
    REQUIRE_EQ(q.status, 200);
    const json::Value& contacts = q.json.at("records")[0].at("Contacts");
    REQUIRE_EQ(contacts.get_int("totalSize"), int64_t{2});
    CHECK_EQ(contacts.at("records")[0].get_string("LastName"), std::string("Baker"));
}

// ---- crashes reachable through the API --------------------------------------

TEST(crash_guards, aggregate_in_a_subquery_filter) {
    Fixture f;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "A"}}));
    f.api.create(f.admin_token, "Contact", f.obj({{"LastName", "L"}, {"AccountId", acct}}));
    auto q = f.api.query("SELECT Name, (SELECT Id FROM Contacts WHERE COUNT() > 1) FROM Account", f.admin_token);
    CHECK_EQ(q.status, 400);
    CHECK_EQ(error_code(q), std::string("MALFORMED_QUERY"));
    q = f.api.query("SELECT Name, (SELECT Id FROM Contacts WHERE LastName = TODAY) FROM Account", f.admin_token);
    CHECK_EQ(q.status, 400);
    q = f.api.query("SELECT Name, (SELECT Id FROM Contacts WHERE Bogus__c = 1) FROM Account", f.admin_token);
    CHECK_EQ(q.status, 400);
    // A valid subquery filter still works.
    q = f.api.query("SELECT Name, (SELECT Id FROM Contacts WHERE LastName = 'L') FROM Account", f.admin_token);
    REQUIRE_EQ(q.status, 200);
    CHECK_EQ(q.json.at("records")[0].at("Contacts").get_int("totalSize"), int64_t{1});
}

TEST(crash_guards, mod_by_zero_in_a_formula) {
    Fixture f;
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/validationRules",
                          f.obj({{"name", "Mod"}, {"object", "Account"}, {"errorConditionFormula", "MOD(5, 0) = 1"},
                                 {"errorMessage", "never"}, {"active", true}}),
                          f.admin_token)
                   .status,
               201);
    auto r = f.api.post("/services/data/v1/sobjects/Account", f.obj({{"Name", "Divide"}}), f.admin_token);
    CHECK_EQ(r.status, 400);
    CHECK_EQ(error_code(r), std::string("FORMULA_EVALUATION_ERROR"));
}

TEST(crash_guards, renamed_standard_profile) {
    Fixture f;
    // Built-in profile names are fixed (user creation and signup look them up).
    auto rename = f.api.patch("/services/data/v1/tooling/profiles/00e000000000002AAA", f.obj({{"name", "Sales Rep"}}),
                              f.admin_token);
    CHECK_EQ(rename.status, 400);
    f.api.create_user(f.admin_token, testing::address("newhire"), "Hire", "Standard User", "Welcome2026x");
}

TEST(crash_guards, role_hierarchy_cycles_are_refused) {
    Fixture f;
    auto top = f.api.post("/services/data/v1/tooling/roles", f.obj({{"name", "Top"}}), f.admin_token);
    REQUIRE_EQ(top.status, 201);
    auto mid = f.api.post("/services/data/v1/tooling/roles",
                          f.obj({{"name", "Middle"}, {"parentRoleId", top.json.get_string("id")}}), f.admin_token);
    REQUIRE_EQ(mid.status, 201);
    auto low = f.api.post("/services/data/v1/tooling/roles",
                          f.obj({{"name", "Low"}, {"parentRoleId", mid.json.get_string("id")}}), f.admin_token);
    REQUIRE_EQ(low.status, 201);
    // Top under Low would make a loop that role checks never leave.
    auto cycle = f.api.patch("/services/data/v1/tooling/roles/" + top.json.get_string("id"),
                             f.obj({{"parentRoleId", low.json.get_string("id")}}), f.admin_token);
    CHECK_EQ(cycle.status, 400);
}

// ---- privilege checks -------------------------------------------------------

TEST(privileges, customize_application_cannot_edit_profiles) {
    Fixture f;
    const std::string pid = make_profile(f, "Customizer", "Standard User",
                                         json::parse(R"({"systemPermissions":{"CustomizeApplication":true}})"));
    const std::string user = testing::address("customizer");
    f.api.create_user(f.admin_token, user, "Customizer", "Customizer", "Customize2026x");
    const std::string token = f.api.login(user, "Customize2026x");
    // Customizing the app is allowed...
    CHECK_EQ(f.api.post("/services/data/v1/tooling/objects/Account/fields",
                        json::parse(R"({"name":"Tier__c","type":"string","length":20})"), token)
                 .status,
             201);
    // ...but granting yourself Modify All Data is not.
    auto escalate = f.api.patch("/services/data/v1/tooling/profiles/" + pid,
                                json::parse(R"({"systemPermissions":{"ModifyAllData":true,"ManageUsers":true}})"), token);
    CHECK_EQ(escalate.status, 403);
    CHECK_EQ(f.api.post("/services/data/v1/tooling/profiles", f.obj({{"name", "Mine"}, {"cloneFrom", "System Administrator"}}),
                        token)
                 .status,
             403);
}

TEST(privileges, references_need_read_access) {
    Fixture f;
    const std::string secret = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Hidden Holdings"}}));
    const std::string user = testing::address("rep");
    f.api.create_user(f.admin_token, user, "Rep", "Standard User", "Represent2026");
    const std::string token = f.api.login(user, "Represent2026");
    REQUIRE_EQ(f.api.get("/services/data/v1/sobjects/Account/" + secret, token).status, 404);
    auto opp = f.api.post("/services/data/v1/sobjects/Opportunity", opportunity(f, secret, 1000000), token);
    CHECK_EQ(opp.status, 400);
    CHECK_EQ(error_code(opp), std::string("INSUFFICIENT_ACCESS_ON_CROSS_REFERENCE_ENTITY"));
    CHECK_EQ(opp_count(f, secret), int64_t{0});
    // Their own account is fine.
    const std::string mine = f.api.create(token, "Account", f.obj({{"Name", "Rep Account"}}));
    CHECK_EQ(f.api.post("/services/data/v1/sobjects/Opportunity", opportunity(f, mine, 10), token).status, 201);
}

TEST(privileges, search_respects_field_level_security) {
    Fixture f;
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/objects/Lead/fields",
                          json::parse(R"({"name":"Secret__c","type":"string","length":40,"searchable":true})"),
                          f.admin_token)
                   .status,
               201);
    make_profile(f, "No Secrets", "Standard User", json::parse(R"({"fieldPermissions":{"Lead.Secret__c":{"read":false}}})"));
    const std::string user = testing::address("nosecret");
    f.api.create_user(f.admin_token, user, "NoSecret", "No Secrets", "Secretless2026");
    const std::string token = f.api.login(user, "Secretless2026");
    f.api.create(f.admin_token, "Lead", f.obj({{"LastName", "Visible"}, {"Company", "Acme"}, {"Secret__c", "zebrafish"}}));
    // The admin finds it through the secret; the user can't use search to test its value.
    CHECK_EQ(f.api.get("/services/data/v1/search?q=zebrafish", f.admin_token).json.at("searchRecords").size(), size_t{1});
    CHECK_EQ(f.api.get("/services/data/v1/search?q=zebrafish", token).json.at("searchRecords").size(), size_t{0});
    CHECK_EQ(f.api.get("/services/data/v1/search?q=visible", token).json.at("searchRecords").size(), size_t{1});
}

TEST(privileges, web_forms_only_set_createable_fields) {
    Fixture f;
    for (const char* field : {"IsConverted=true", "OwnerId=", "CreatedById="}) {
        std::string body = "LastName=Spoof&Company=Spoofco&";
        body += field;
        if (body.back() == '=') body += f.api.app.registry().all()[0]->users.all()[0].id;
        auto r = f.api.call("POST", "/services/web2lead?oid=" + f.org_id, body, {},
                            {{"Content-Type", "application/x-www-form-urlencoded"}});
        CHECK_EQ(r.status, 400);
    }
    auto ok = f.api.call("POST", "/services/web2lead?oid=" + f.org_id, "LastName=Real&Company=Realco", {},
                         {{"Content-Type", "application/x-www-form-urlencoded"}});
    CHECK_EQ(ok.status, 201);
}

TEST(privileges, bulk_jobs_run_with_current_permissions) {
    Fixture f;
    const std::string user = testing::address("marketer");
    const std::string uid = f.api.create_user(f.admin_token, user, "Marketer", "Marketing User", "Marketing2026");
    const std::string token = f.api.login(user, "Marketing2026");
    auto job = f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", "Account"}, {"operation", "insert"}}), token);
    REQUIRE_EQ(job.status, 201);
    const std::string id = job.json.get_string("id");
    f.api.call("PUT", "/services/data/v1/jobs/ingest/" + id + "/batches", "Name\nQueued One\nQueued Two\n", token,
               {{"Content-Type", "text/csv"}});
    // Demoted before the job is processed.
    REQUIRE_EQ(f.api.patch("/services/data/v1/users/" + uid, f.obj({{"profileName", "Read Only"}}), f.admin_token).status,
               204);
    f.api.patch("/services/data/v1/jobs/ingest/" + id, f.obj({{"state", "UploadComplete"}}), token);
    REQUIRE(wait_for([&] {
        const std::string s = f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).json.get_string("state");
        return s == "JobComplete" || s == "Failed";
    }));
    CHECK_EQ(f.api.query("SELECT Id FROM Account WHERE Name LIKE 'Queued%'", f.admin_token).json.get_int("totalSize"),
             int64_t{0});
}

TEST(privileges, dashboards_only_use_visible_reports) {
    Fixture f;
    auto report = f.api.post("/services/data/v1/analytics/reports",
                             f.obj({{"name", "Private"}, {"object", "Account"}, {"public", false},
                                    {"columns", json::parse(R"(["Name"])")}}),
                             f.admin_token);
    REQUIRE_EQ(report.status, 201);
    const std::string user = testing::address("viewer");
    f.api.create_user(f.admin_token, user, "Viewer", "Standard User", "Viewer2026xx");
    const std::string token = f.api.login(user, "Viewer2026xx");
    json::Value comps = json::Value::array();
    comps.push_back(f.obj({{"reportId", report.json.get_string("id")}}));
    auto dash = f.api.post("/services/data/v1/analytics/dashboards", f.obj({{"name", "Peek"}, {"components", comps}}),
                           token);
    CHECK_EQ(dash.status, 400);
}

TEST(privileges, undelete_needs_delete_permission) {
    Fixture f;
    const std::string user = testing::address("undeleter");
    const std::string uid = f.api.create_user(f.admin_token, user, "Undeleter", "Standard User", "Undelete2026x");
    const std::string token = f.api.login(user, "Undelete2026x");
    const std::string acct = f.api.create(token, "Account", f.obj({{"Name", "Gone"}}));
    REQUIRE_EQ(f.api.del("/services/data/v1/sobjects/Account/" + acct, token).status, 204);
    REQUIRE_EQ(f.api.patch("/services/data/v1/users/" + uid, f.obj({{"profileName", "Read Only"}}), f.admin_token).status,
               204);
    auto r = f.api.post("/services/data/v1/recyclebin/" + acct + "/undelete", json::Value::object(), token);
    CHECK_EQ(r.status, 403);
}

// ---- injection through string building ------------------------------------

TEST(injection, lead_company_with_quotes) {
    Fixture f;
    // An apostrophe in the company name used to break the account lookup.
    const std::string lead = f.api.create(f.admin_token, "Lead", f.obj({{"LastName", "Brien"}, {"Company", "O'Brien Plumbing"}}));
    auto conv = f.api.post("/services/data/v1/actions/convertLead", f.obj({{"leadId", lead}}), f.admin_token);
    REQUIRE_EQ(conv.status, 200);
    CHECK_EQ(get_record(f, "Account", conv.json.get_string("accountId")).get_string("Name"),
             std::string("O'Brien Plumbing"));

    // ...and a crafted one matched any account, including ones the converting
    // user can't see.
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "Hidden Holdings"}}));
    const std::string user = testing::address("converter");
    f.api.create_user(f.admin_token, user, "Converter", "Standard User", "Convert2026x");
    const std::string token = f.api.login(user, "Convert2026x");
    const std::string crafted = f.api.create(token, "Lead", f.obj({{"LastName", "X"}, {"Company", "x' OR Name != '"}}));
    auto c2 = f.api.post("/services/data/v1/actions/convertLead", f.obj({{"leadId", crafted}}), token);
    REQUIRE_EQ(c2.status, 200);
    CHECK(c2.json.get_bool("accountCreated"));
}

TEST(injection, composite_references_are_values_not_json) {
    Fixture f;
    const std::string name = R"(Evil", "Description": "injected)";
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", name}}));
    json::Value subs = json::parse(R"([
        {"method":"GET","url":"/services/data/v1/sobjects/Account/ACCT","referenceId":"a"},
        {"method":"POST","url":"/services/data/v1/sobjects/Contact","referenceId":"c",
         "body":{"LastName":"@{a.Name}"}}
    ])");
    subs.as_array()[0].set("url", "/services/data/v1/sobjects/Account/" + acct);
    auto r = f.api.post("/services/data/v1/composite", f.obj({{"compositeRequest", subs}}), f.admin_token);
    REQUIRE_EQ(r.status, 200);
    const json::Value& second = r.json.at("compositeResponse")[1];
    REQUIRE_EQ(second.get_int("httpStatusCode"), int64_t{201});
    const json::Value contact = get_record(f, "Contact", second.at("body").get_string("id"));
    CHECK_EQ(contact.get_string("LastName"), name);
    CHECK(contact.at("Description").is_null());
}

TEST(injection, bulk_upsert_by_id) {
    Fixture f;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Before"}}));
    auto job = f.api.post("/services/data/v1/jobs/ingest",
                          f.obj({{"object", "Account"}, {"operation", "upsert"}, {"externalIdFieldName", "Id"}}),
                          f.admin_token);
    REQUIRE_EQ(job.status, 201);
    const std::string id = job.json.get_string("id");
    f.api.call("PUT", "/services/data/v1/jobs/ingest/" + id + "/batches", "Id,Name\n" + acct + ",After\n", f.admin_token,
               {{"Content-Type", "text/csv"}});
    f.api.patch("/services/data/v1/jobs/ingest/" + id, f.obj({{"state", "UploadComplete"}}), f.admin_token);
    REQUIRE(wait_for([&] {
        const std::string s = f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).json.get_string("state");
        return s == "JobComplete" || s == "Failed";
    }));
    CHECK_EQ(f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).json.get_int("numberRecordsFailed"),
             int64_t{0});
    CHECK_EQ(get_record(f, "Account", acct).get_string("Name"), std::string("After"));
}

TEST(injection, summary_report_grand_totals) {
    Fixture f;
    const std::string a = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Totals"}}));
    for (double amount : {10.0, 20.0, 60.0}) {
        json::Value o = opportunity(f, a, amount);
        o.set("StageName", amount < 50 ? "Prospecting" : "Closed Won");
        f.api.create(f.admin_token, "Opportunity", o);
    }
    auto report = f.api.post("/services/data/v1/analytics/reports",
                             f.obj({{"name", "Avg by stage"}, {"object", "Opportunity"},
                                    {"groupings", json::parse(R"(["StageName"])")}, {"aggregate", "AVG(Amount)"}}),
                             f.admin_token);
    REQUIRE_EQ(report.status, 201);
    auto run = f.api.post("/services/data/v1/analytics/reports/" + report.json.get_string("id") + "/run",
                          json::Value::object(), f.admin_token);
    REQUIRE_EQ(run.status, 200);
    // The average of all three, not the sum of the two group averages (15 + 60).
    CHECK_NEAR(run.json.get_double("grandTotal"), 30.0, 1e-9);
}
