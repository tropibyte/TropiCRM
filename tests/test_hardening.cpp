// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Regression tests for the issues found while writing the lock documentation
// and the stress test: access checks, numeric overflow, regular expressions,
// header injection, resource limits and process-level locking.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <regex>
#include <shared_mutex>
#include <sstream>
#include <thread>

#include "api/authenticator.hpp"
#include "engine/record_service.hpp"
#include "harness.hpp"
#include "http/client.hpp"
#include "http/socket.hpp"
#include "formula/formula.hpp"
#include "meta/codec.hpp"
#include "query/executor.hpp"
#include "services/dashboards.hpp"
#include "services/outbox.hpp"
#include "services/webhooks.hpp"
#include "storage/database.hpp"
#include "util/crypto.hpp"
#include "util/csv.hpp"
#include "util/file_lock.hpp"
#include "util/regex.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"

using namespace tcrm;
using testing::Fixture;
namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;

std::string error_code(const testing::TestApp::Resp& r) {
    if (r.json.is_array() && !r.json.empty()) return r.json[0].get_string("errorCode");
    return r.json.get_string("error");
}

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() / ("tropicrm-harden-" + crypto::to_hex(crypto::random_bytes(6)));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

/// A standard user plus a private Account of the admin's that the user
/// can't see.
struct Hidden {
    Fixture f;
    std::string user;
    std::string user_id;
    std::string token;
    std::string hidden_account;

    Hidden() {
        user = testing::address("std");
        user_id = f.api.create_user(f.admin_token, user, "Std", "Standard User", "Standard2026x");
        token = f.api.login(user, "Standard2026x");
        hidden_account =
            f.api.create(f.admin_token, "Account", f.obj({{"Name", "Hidden Holdings"}, {"AnnualRevenue", 9999999}}));
    }
};

int64_t ms_since(Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
}

}  // namespace

// ---- H1: relationship fields respect sharing -----------------------------------

TEST(query_exec, parents_the_caller_cannot_see_are_empty) {
    Hidden h;
    h.f.api.create(h.f.admin_token, "Opportunity",
                   h.f.obj({{"Name", "Deal"}, {"StageName", "Prospecting"}, {"CloseDate", "2026-12-01"},
                            {"OwnerId", h.user_id}, {"AccountId", h.hidden_account}}));
    REQUIRE_EQ(h.f.api.get("/services/data/v1/sobjects/Account/" + h.hidden_account, h.token).status, 404);

    auto r = h.f.api.query("SELECT Name, Account.Name, Account.AnnualRevenue FROM Opportunity", h.token);
    REQUIRE_EQ(r.status, 200);
    REQUIRE_EQ(r.json.get_int("totalSize"), int64_t{1});
    CHECK(r.json.at("records")[0].at("Account").is_null());  // exactly like an empty lookup
    CHECK(r.body.find("Hidden Holdings") == std::string::npos);
    CHECK(r.body.find("9999999") == std::string::npos);
    // Filters and sorts can't probe it either.
    CHECK_EQ(h.f.api.query("SELECT Id FROM Opportunity WHERE Account.Name = 'Hidden Holdings'", h.token)
                 .json.get_int("totalSize"),
             int64_t{0});
    CHECK_EQ(h.f.api.query("SELECT Id FROM Opportunity WHERE Account.AnnualRevenue > 1000000", h.token)
                 .json.get_int("totalSize"),
             int64_t{0});
    CHECK_EQ(h.f.api.query("SELECT Id FROM Opportunity ORDER BY Account.Name", h.token).status, 200);
    // Someone who can see the account still gets its fields.
    auto admin = h.f.api.query("SELECT Account.Name FROM Opportunity", h.f.admin_token);
    CHECK_EQ(admin.json.at("records")[0].at("Account").get_string("Name"), std::string("Hidden Holdings"));
}

// ---- H2: dashboards can't borrow someone else's access ---------------------------

TEST(dashboards, running_user_needs_view_all_data) {
    Hidden h;
    const std::string admin_id = h.f.api.get("/services/oauth2/userinfo", h.f.admin_token).json.get_string("user_id");
    auto report = h.f.api.post("/services/data/v1/analytics/reports",
                               json::parse(R"({"name":"Accounts","object":"Account","columns":["Name"]})"), h.token);
    REQUIRE_EQ(report.status, 201);
    auto dashboard = [&](const std::string& running_user) {
        json::Value d = json::Value::object();
        d.set("name", "D");
        d.set("runningUserId", running_user);
        json::Value c = json::Value::object();
        c.set("reportId", report.json.get_string("id"));
        c.set("display", "table");
        c.set("title", "t");
        json::Value comps = json::Value::array();
        comps.push_back(c);
        d.set("components", comps);
        return d;
    };
    // A standard user can't lend themselves the admin's access...
    CHECK_EQ(h.f.api.post("/services/data/v1/analytics/dashboards", dashboard(admin_id), h.token).status, 403);
    // ...but can run as themselves.
    auto mine = h.f.api.post("/services/data/v1/analytics/dashboards", dashboard(h.user_id), h.token);
    REQUIRE_EQ(mine.status, 201);
    auto run = h.f.api.post("/services/data/v1/analytics/dashboards/" + mine.json.get_string("id") + "/run",
                            json::Value::object(), h.token);
    CHECK_EQ(run.status, 200);
    CHECK(run.body.find("Hidden Holdings") == std::string::npos);

    // A dashboard saved before this was checked runs as the viewer.
    auto org = h.f.api.app.registry().find(h.f.org_id);
    {
        std::unique_lock<std::shared_mutex> lock(org->mutex());
        std::vector<services::Dashboard> all = services::load_dashboards(*org);
        services::Dashboard legacy = services::Dashboard::from_json(dashboard(admin_id));
        legacy.id = "01Z000000000099AAA";
        legacy.owner_id = h.user_id;
        all.push_back(legacy);
        services::store_dashboards(*org, all);
    }
    auto legacy_run = h.f.api.post("/services/data/v1/analytics/dashboards/01Z000000000099AAA/run",
                                   json::Value::object(), h.token);
    CHECK_EQ(legacy_run.status, 200);
    CHECK(legacy_run.body.find("Hidden Holdings") == std::string::npos);

    // An admin (View All Data) may set a running user.
    auto shared = h.f.api.post("/services/data/v1/analytics/dashboards", dashboard(admin_id), h.f.admin_token);
    CHECK_EQ(shared.status, 201);
}

// ---- H3: merging needs delete access to the duplicates ----------------------------

TEST(merge, duplicates_must_be_deletable_by_the_caller) {
    Hidden h;
    const std::string mine = h.f.api.create(h.token, "Account", h.f.obj({{"Name", "Mine"}}));
    h.f.api.create(h.f.admin_token, "Contact", h.f.obj({{"LastName", "Vic"}, {"AccountId", h.hidden_account}}));
    auto merge = [&](const std::string& dup) {
        json::Value body = json::Value::object();
        body.set("object", "Account");
        body.set("masterId", mine);
        json::Value dups = json::Value::array();
        dups.push_back(dup);
        body.set("duplicateIds", dups);
        return h.f.api.post("/services/data/v1/actions/merge", body, h.token);
    };
    CHECK_EQ(merge(h.hidden_account).status, 404);  // invisible: not even confirmed to exist
    CHECK_EQ(h.f.api.get("/services/data/v1/sobjects/Account/" + h.hidden_account, h.f.admin_token).status, 200);
    CHECK_EQ(h.f.api.query("SELECT Id FROM Contact", h.token).json.get_int("totalSize"), int64_t{0});
    // Shared read-only: visible, but not deletable.
    REQUIRE_EQ(h.f.api.post("/services/data/v1/sobjects/Account/" + h.hidden_account + "/shares",
                            h.f.obj({{"userId", h.user_id}, {"access", "Read"}}), h.f.admin_token)
                   .status,
               201);
    CHECK_EQ(merge(h.hidden_account).status, 403);
    CHECK_EQ(h.f.api.get("/services/data/v1/sobjects/Account/" + h.hidden_account, h.f.admin_token).status, 200);
    // The user's own duplicate merges fine.
    const std::string own_dup = h.f.api.create(h.token, "Account", h.f.obj({{"Name", "Mine too"}}));
    CHECK_EQ(merge(own_dup).status, 200);
}

// ---- H4 / M7: non-finite numbers and damaged snapshots ----------------------------

TEST(formula, overflow_is_an_error_not_infinity) {
    auto eval = [](const std::string& src) {
        struct Ctx : formula::Context {
            FieldValue field(const std::string&) override { return FieldValue::null(); }
            FieldValue global(const std::string&) override { return FieldValue::null(); }
            int64_t now_ms() override { return 0; }
        } ctx;
        return formula::Formula::compile(src).evaluate(ctx);
    };
    // (Formulas have no exponent notation, so large numbers are written with ^.)
    for (const char* overflowing : {"10 ^ 400", "10 ^ 300 * 10 ^ 300", "-(10 ^ 300) * 10 ^ 300",
                                    "ROUND(10 ^ 300, 100)", "2 ^ 2000 - 2 ^ 2000"}) {
        bool threw = false;
        try {
            eval(overflowing);
        } catch (const formula::FormulaError& e) {
            threw = std::string(e.what()).find("out of range") != std::string::npos;
        }
        if (!threw) testing::record_failure(__FILE__, __LINE__, std::string("no overflow error: ") + overflowing);
    }
    CHECK_EQ(eval("10 ^ 300 / 10 ^ 299").as_int(), int64_t{10});

    // JSON never carries NaN or Infinity.
    json::Value v = json::Value::object();
    v.set("inf", json::Value(std::numeric_limits<double>::infinity()));
    v.set("nan", json::Value(std::numeric_limits<double>::quiet_NaN()));
    CHECK_EQ(v.dump(), std::string(R"({"inf":null,"nan":null})"));

    // Conversions to or from a currency without a rate don't divide by zero.
    engine::OrgSettings settings;
    settings.currency = "USD";
    settings.currency_rates["EUR"] = 0.5;
    CHECK_NEAR(engine::convert_currency(settings, 100, "USD", "EUR"), 50.0, 1e-9);
    CHECK_NEAR(engine::convert_currency(settings, 100, "XYZ", "USD"), 100.0, 1e-9);
    CHECK_NEAR(engine::convert_currency(settings, 100, "USD", "XYZ"), 100.0, 1e-9);
}

TEST(storage, overflowing_formula_doesnt_lose_the_org) {
    TempDir dir;
    Config config = testing::test_config();
    config.set("data.dir", dir.path.string());
    const std::string admin = testing::address("inf");
    std::string id;
    {
        testing::TestApp api(config);
        api.signup("Inf", admin, "Infinite2026");
        const std::string t = api.login(admin, "Infinite2026");
        REQUIRE_EQ(api.post("/services/data/v1/tooling/objects/Account/fields",
                            json::parse(R"({"name":"Big__c","type":"formula","returnType":"number","formula":"10 ^ 400"})"),
                            t)
                       .status,
                   201);
        id = api.create(t, "Account", json::parse(R"({"Name":"Overflow"})"));
        auto g = api.get("/services/data/v1/sobjects/Account/" + id, t);
        REQUIRE(g.json.is_object());  // valid JSON
        CHECK(g.json.at("Big__c").is_null());
        // Rates that could overflow a conversion are refused.
        CHECK_EQ(api.patch("/services/data/v1/tooling/settings", json::parse(R"({"currencyRates":{"EUR":1e-300}})"), t)
                     .status,
                 400);
    }
    testing::TestApp again(config);  // the final snapshot and the log reload cleanly
    const std::string t = again.login(admin, "Infinite2026");
    CHECK_EQ(again.get("/services/data/v1/sobjects/Account/" + id, t).status, 200);
}

TEST(storage, damaged_snapshot_entries_lose_only_themselves) {
    TempDir dir;
    std::string err;
    {
        storage::Database db(dir.path.string());
        REQUIRE(db.open(&err));
        for (int i = 1; i <= 3; ++i) {
            Record r;
            r.id = "00100000000000" + std::to_string(i) + "AAA";
            r.object = "Account";
            r.set("Name", FieldValue::string("Account " + std::to_string(i)));
            db.put(r);
        }
        REQUIRE(db.snapshot(&err));
    }
    // Damage one line (not JSON) and add one of the wrong shape.
    const fs::path snapshot = dir.path / "snapshot.jsonl";
    std::string text;
    {
        std::ifstream in(snapshot);
        std::stringstream ss;
        ss << in.rdbuf();
        text = ss.str();
    }
    const size_t second = text.find('\n') + 1;
    text.insert(second, "{\"op\":\"put\",\"record\":{\"id\":Infinity}}\n{\"op\":\"put\",\"record\":{\"id\":\"x\"}}\n");
    std::ofstream(snapshot, std::ios::trunc) << text;
    storage::Database db(dir.path.string());
    REQUIRE(db.open(&err));  // used to fail, and the registry then dropped the whole org
    REQUIRE(db.find_table("Account") != nullptr);
    CHECK_EQ(db.find_table("Account")->size(), size_t{3});
    bool kept = false;
    for (const auto& entry : fs::directory_iterator(dir.path)) {
        kept = kept || entry.path().filename().string().rfind("snapshot.jsonl.corrupt-", 0) == 0;
    }
    CHECK(kept);  // the damaged original is kept for inspection
}

// ---- H5: LIKE is linear -----------------------------------------------------------

namespace {
// The old recursive matcher, as a reference for short inputs.
bool like_reference(const char* s, const char* p) {
    auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; };
    if (*p == '\0') return *s == '\0';
    if (*p == '%') return like_reference(s, p + 1) || (*s != '\0' && like_reference(s + 1, p));
    if (*s == '\0') return false;
    if (*p == '\\' && p[1] != '\0') return lower(*s) == lower(p[1]) && like_reference(s + 1, p + 2);
    if (*p == '_' || lower(*s) == lower(*p)) return like_reference(s + 1, p + 1);
    return false;
}
}  // namespace

TEST(query_exec, like_matching_is_linear) {
    const auto started = Clock::now();
    CHECK(!query::like_match(std::string(40, 'a'), "%a%a%a%a%a%a%a%a%a%a%a%ab"));
    CHECK(!query::like_match(std::string(100000, 'a'), "%a%a%a%a%a%a%a%a%a%a%a%a%a%a%a%a%a%a%a%ab"));
    CHECK(query::like_match(std::string(100000, 'a') + "b", "%a%a%a%a%a%ab"));
    CHECK(ms_since(started) < 2000);

    // Same answers as the old matcher on random short inputs.
    std::mt19937 rng(7);
    const std::string text_chars = "abA_%\\";
    const std::string pattern_chars = "abA_%\\";
    for (int i = 0; i < 20000; ++i) {
        std::string text, pattern;
        for (int k = static_cast<int>(rng() % 7); k > 0; --k) text += text_chars[rng() % text_chars.size()];
        for (int k = static_cast<int>(rng() % 7); k > 0; --k) pattern += pattern_chars[rng() % pattern_chars.size()];
        if (query::like_match(text, pattern) != like_reference(text.c_str(), pattern.c_str())) {
            testing::record_failure(__FILE__, __LINE__, "LIKE differs: '" + text + "' LIKE '" + pattern + "'");
            break;
        }
    }
}

// ---- H6: regular expressions -------------------------------------------------------

TEST(formula, regex_engine) {
    auto match = [](const std::string& pattern, const std::string& text) {
        regex::Regex re;
        std::string err;
        if (!regex::Regex::compile(pattern, &re, &err)) throw testing::AbortTest("compile " + pattern + ": " + err);
        return re.full_match(text);
    };
    CHECK(match("[A-Z]{3}-[0-9]{3}", "ABC-123"));
    CHECK(!match("[A-Z]{3}-[0-9]{3}", "ABC-12"));
    CHECK(match("\\d{3}-\\d{4}", "555-0100"));
    CHECK(match("(?:ab|cd)+e?", "abcdab"));
    CHECK(match("[^,]*,[^,]*", "a,b"));
    CHECK(!match("[^,]*,[^,]*", "a,b,c"));
    CHECK(match("\\w+@\\w+\\.com", "ada@acme.com"));
    CHECK(match("^a.c$", "abc"));
    CHECK(!match("a.c", "a\nc"));
    CHECK(match("\\bfoo\\b.*", "foo bar"));
    CHECK(!match(".*\\Bfoo.*", "a foo"));
    CHECK(match("x{2,}", "xxxx"));
    CHECK(!match("x{2,3}", "xxxx"));
    CHECK(match("a\\.b\\\\c", "a.b\\c"));
    CHECK(match("[\\d\\s-]+", "12 34-5"));
    CHECK(match("", ""));
    CHECK(match("(a*)*b", "aaab"));
    CHECK(match("\\x41+", "AAA"));
    for (const char* unsupported : {"(a)\\1", "(?=a)a", "(?!a)b", "(?<n>a)", "a**", "*a", "(a", "a)", "[a", "\\p{L}",
                                    "x{3,2}", "x{2000}"}) {
        regex::Regex re;
        std::string err;
        if (regex::Regex::compile(unsupported, &re, &err)) {
            testing::record_failure(__FILE__, __LINE__, std::string("compiled: ") + unsupported);
        }
    }
    // Long input and pathological patterns: linear, no recursion.
    const auto started = Clock::now();
    CHECK(!match("(a|b)*c", std::string(200000, 'a')));
    CHECK(!match("(a+)+b", std::string(200000, 'a')));
    CHECK(match("(x+x+)+y", std::string(5000, 'x') + "y"));
    // Linear time finishes well within this; sanitizer builds run several
    // times slower, and ctest -j runs other suites alongside.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr int64_t kBudgetMs = 30000;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    constexpr int64_t kBudgetMs = 30000;
#else
    constexpr int64_t kBudgetMs = 5000;
#endif
#else
    constexpr int64_t kBudgetMs = 5000;
#endif
    CHECK(ms_since(started) < kBudgetMs);

    // Same answers as std::regex (ECMAScript) on random short inputs.
    const std::vector<std::string> patterns = {"a*b",       "(ab|a)*b?",   "[a-c]+",     "a{2,3}c?",   "(?:a|b)c*",
                                               "[^b]*b",    "a?b?c?",      "(a|ab)(c|bcd)", ".*b.*",   "\\w\\d*"};
    std::mt19937 rng(11);
    const std::string alphabet = "abcd1 ";
    for (const std::string& p : patterns) {
        const std::regex reference(p, std::regex::ECMAScript);
        regex::Regex ours;
        std::string err;
        REQUIRE(regex::Regex::compile(p, &ours, &err));
        for (int i = 0; i < 3000; ++i) {
            std::string text;
            for (int k = static_cast<int>(rng() % 8); k > 0; --k) text += alphabet[rng() % alphabet.size()];
            if (ours.full_match(text) != std::regex_match(text, reference)) {
                testing::record_failure(__FILE__, __LINE__, "regex differs: /" + p + "/ on '" + text + "'");
                break;
            }
        }
    }
}

TEST(automation, regex_rule_on_a_long_value) {
    // Used to recurse once per character inside std::regex and crash the server.
    Fixture f;
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/validationRules",
                          json::parse(R"J({"name":"r","object":"Account","errorMessage":"bad",
                                           "errorConditionFormula":"REGEX(Description, \"(a|b)*c\")"})J"),
                          f.admin_token)
                   .status,
               201);
    json::Value a = json::Value::object();
    a.set("Name", "Regex");
    a.set("Description", std::string(30000, 'a'));
    CHECK_EQ(f.api.post("/services/data/v1/sobjects/Account", a, f.admin_token).status, 201);
    a.set("Name", "Regex 2");
    a.set("Description", std::string(30000, 'a') + "c");
    CHECK_EQ(error_code(f.api.post("/services/data/v1/sobjects/Account", a, f.admin_token)),
             std::string("FIELD_CUSTOM_VALIDATION_EXCEPTION"));
}

TEST(picklists, email_validation_unchanged) {
    // The regex this replaced, run on short inputs where it's safe.
    const std::regex old_email(R"(^([a-zA-Z0-9_\.\-\+])+\@(([a-zA-Z0-9\-])+\.)+([a-zA-Z0-9]{2,6})+$)");
    std::mt19937 rng(3);
    const std::string alphabet = "aZ9_.+-@!";
    for (int i = 0; i < 50000; ++i) {
        std::string s;
        for (int k = static_cast<int>(rng() % 12); k > 0; --k) s += alphabet[rng() % alphabet.size()];
        if (meta::is_valid_email(s) != std::regex_match(s, old_email)) {
            testing::record_failure(__FILE__, __LINE__, "email check differs on '" + s + "'");
            break;
        }
    }
    CHECK(meta::is_valid_email("ada.lovelace+crm@mail.example.org"));
    CHECK(!meta::is_valid_email("ada@localhost"));
    CHECK(!meta::is_valid_email(std::string(100000, 'a') + "@" + std::string(100000, 'b')));
}

// ---- M1: header injection ----------------------------------------------------------

TEST(http_message, header_values_cannot_inject_headers) {
    http::Response r;
    r.status = 200;
    r.headers.set("X-Name", "a\r\nSet-Cookie: sid=attacker\r\n\r\nbody");
    const std::string wire = r.serialize(false);
    CHECK(wire.find("\r\nSet-Cookie") == std::string::npos);
    CHECK(wire.find("X-Name: a  Set-Cookie: sid=attacker    body\r\n") != std::string::npos);

    Fixture f;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Files"}}));
    auto up = f.api.call("POST", "/services/data/v1/sobjects/Account/" + acct + "/attachments", "data", f.admin_token,
                         {{"X-File-Name", "a.txt"}});
    REQUIRE_EQ(up.status, 201);
    const std::string att = up.json.get_string("id");
    REQUIRE_EQ(f.api.patch("/services/data/v1/sobjects/Attachment/" + att,
                           json::parse(R"({"Name":"r\u00e9sum\u00e9 \"x\".txt\r\nSet-Cookie: sid=attacker"})"), f.admin_token)
                   .status,
               204);
    http::Request req;
    req.method = http::Method::Get;
    req.method_text = "GET";
    req.target = req.path = "/services/data/v1/sobjects/Attachment/" + att + "/body";
    req.headers.set("Authorization", "Bearer " + f.admin_token);
    req.remote_addr = "127.0.0.1:1";
    const http::Response download = f.api.app.handle(req);
    const std::string cd = download.headers.get("Content-Disposition");
    CHECK(cd.find("filename=\"r__sum__ _x_.txt__Set-Cookie: sid=attacker\"") != std::string::npos);
    CHECK(cd.find("filename*=UTF-8''r%C3%A9sum%C3%A9%20%22x%22.txt%0D%0ASet-Cookie") != std::string::npos);
    CHECK(download.serialize(false).find("\r\nSet-Cookie") == std::string::npos);

    // Upsert echoes its (percent-decoded) path in Location.
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/objects/Account/fields",
                          json::parse(R"({"name":"Ext__c","type":"string","length":60,"externalId":true})"), f.admin_token)
                   .status,
               201);
    auto upsert = f.api.patch("/services/data/v1/sobjects/Account/Ext__c/k%0D%0ASet-Cookie:%20x",
                              f.obj({{"Name", "Upserted"}}), f.admin_token);
    CHECK(upsert.headers.get("Location").find('\r') == std::string::npos);
    CHECK(upsert.headers.get("Location").find("k%0D%0ASet-Cookie") != std::string::npos);
}

// ---- M2: slow password checks don't hold the org lock -------------------------------

TEST(api_auth, logins_dont_block_the_org) {
    Config config = testing::test_config();
    config.set("auth.pbkdf2_iterations", "60000");  // make password checks slow
    testing::TestApp api(config);
    const std::string admin = testing::address("slow");
    api.signup("Slow", admin, "Slowly2026xx");
    const std::string token = api.login(admin, "Slowly2026xx");
    auto login = [&] {
        http::Request req;
        req.method = http::Method::Post;
        req.method_text = "POST";
        req.target = req.path = "/services/oauth2/token";
        req.body = "grant_type=password&username=" + url::percent_encode(admin) + "&password=Slowly2026xx";
        req.headers.set("Content-Type", "application/x-www-form-urlencoded");
        req.remote_addr = "127.0.0.1:2";
        return api.app.handle(req).status;
    };
    auto started = Clock::now();
    REQUIRE_EQ(login(), 200);
    const int64_t login_ms = ms_since(started);
    // While a login is hashing, the org still answers: a query started during
    // the login finishes before it. (Under the exclusive lock the query had
    // to wait for the whole password check.)
    Clock::time_point login_done;
    std::thread t([&] {
        login();
        login_done = Clock::now();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(login_ms / 4));
    http::Request query;
    query.method = http::Method::Get;
    query.method_text = "GET";
    query.target = "/services/data/v1/query?q=SELECT+Id+FROM+Account";
    query.path = "/services/data/v1/query";
    query.query = url::parse_query("q=SELECT+Id+FROM+Account");
    query.headers.set("Authorization", "Bearer " + token);
    query.remote_addr = "127.0.0.1:3";
    const int status = api.app.handle(query).status;
    const Clock::time_point query_done = Clock::now();
    t.join();
    CHECK_EQ(status, 200);
    CHECK(query_done < login_done);
}

TEST(api_auth, api_keys_sharing_a_prefix_both_work) {
    Fixture f;
    const std::string other = testing::address("second");
    f.api.create_user(f.admin_token, other, "Second", "Standard User", "Second2026xx");
    const std::string other_token = f.api.login(other, "Second2026xx");
    const std::string key_a = f.api.post("/services/data/v1/users/me/apikeys", f.obj({{"label", "a"}}), f.admin_token)
                                  .json.get_string("key");
    const std::string key_b =
        f.api.post("/services/data/v1/users/me/apikeys", f.obj({{"label", "b"}}), other_token).json.get_string("key");
    // Give key B the same prefix as key A (a 32-bit collision, made certain).
    const std::string prefix_a = str::split(key_a, '_')[1];
    const std::string key_b_collided = "tck_" + prefix_a + "_" + str::split(key_b, '_')[2];
    {
        auto org = f.api.app.registry().find(f.org_id);
        std::unique_lock<std::shared_mutex> lock(org->mutex());
        for (auth::User& u : org->users.all()) {
            for (auth::ApiKey& k : u.api_keys) {
                if (k.label == "b") {
                    k.prefix = prefix_a;
                    k.hash = crypto::to_hex(crypto::sha256(key_b_collided));
                }
            }
        }
    }
    auto who = [&](const std::string& key) {
        return f.api.call("GET", "/services/oauth2/userinfo", {}, {}, {{"Authorization", "ApiKey " + key}});
    };
    CHECK_EQ(who(key_a).json.get_string("preferred_username"), f.admin_user);
    CHECK_EQ(who(key_b_collided).json.get_string("preferred_username"), other);
    CHECK_EQ(who("tck_" + prefix_a + "_wrong").status, 401);
}

// ---- M3: no composite inside a composite ---------------------------------------------

TEST(api_composite, nesting_is_refused) {
    Fixture f;
    auto r = f.api.post("/services/data/v1/composite", json::parse(R"({"compositeRequest":[
        {"method":"POST","url":"/services/data/v1/composite","referenceId":"n",
         "body":{"compositeRequest":[{"method":"GET","url":"/services/data/v1/limits","referenceId":"l"}]}},
        {"method":"GET","url":"/services/data/v1/limits","referenceId":"ok"}]})"),
                        f.admin_token);
    REQUIRE_EQ(r.status, 200);
    CHECK_EQ(r.json.at("compositeResponse")[0].get_int("httpStatusCode"), int64_t{400});
    CHECK_EQ(r.json.at("compositeResponse")[1].get_int("httpStatusCode"), int64_t{200});
}

// ---- M4: webhook memory bounds --------------------------------------------------------

TEST(api_webhooks, queue_and_responses_are_bounded) {
    services::WebhookService hooks(1, 1000, 3, true);  // not started: nothing drains the queue
    services::Webhook w;
    w.id = "0Wh000000000001AAA";
    w.url = "http://127.0.0.1:1/";
    for (int i = 0; i < 1100; ++i) hooks.enqueue("00D000000000001AAA", w, json::Value::object());
    hooks.enqueue("00D000000000002AAA", w, json::Value::object());  // another org still has room
    CHECK_EQ(hooks.pending(), size_t{1001});
    const auto log = hooks.recent("00D000000000001AAA", 500);
    REQUIRE(!log.empty());
    CHECK(log[0].error.find("dropped") != std::string::npos);

    // A receiver that answers with far too much, or trickles bytes forever.
    std::string err;
    int port = 0;
    net::Socket bound = net::listen_tcp("127.0.0.1", 0, 8, &err, &port);
    REQUIRE(bound.valid());
    std::atomic<bool> stop{false};
    std::thread server([&] {
        for (int conn = 0; conn < 3 && !stop; ++conn) {
            std::string remote;
            if (net::wait_readable(bound, 5000) <= 0) return;
            net::Socket s = net::accept_connection(bound, &remote);
            char buf[4096];
            s.set_recv_timeout(2000);
            s.recv(buf, sizeof buf);
            if (conn == 0) {  // 5 MB body
                s.send_all("HTTP/1.1 200 OK\r\nContent-Length: 5242880\r\n\r\n");
                const std::string chunk(65536, 'x');
                for (int i = 0; i < 80 && !stop; ++i) {
                    if (!s.send_all(chunk)) break;
                }
            } else if (conn == 1) {  // trickle
                s.send_all("HTTP/1.1 200 OK\r\nContent-Length: 100000\r\n\r\n");
                for (int i = 0; i < 100 && !stop; ++i) {
                    if (!s.send_all("x")) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            } else {  // absurd chunk size
                s.send_all("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\nabc\r\n0\r\n\r\n");
            }
        }
    });
    url::Url target;
    REQUIRE(url::parse_url("http://127.0.0.1:" + std::to_string(port) + "/", &target));
    http::ClientOptions opts;
    opts.timeout_ms = 1500;
    http::ClientResponse resp;
    REQUIRE(http::send_request(http::Method::Post, target, {}, "{}", opts, &resp, &err));
    CHECK_EQ(resp.status, 200);
    CHECK(resp.body.size() <= opts.max_response_bytes);
    auto started = Clock::now();
    http::send_request(http::Method::Post, target, {}, "{}", opts, &resp, &err);
    CHECK(ms_since(started) < 4000);  // the whole exchange is bounded, not each read
    CHECK(!http::send_request(http::Method::Post, target, {}, "{}", opts, &resp, &err));  // malformed, no crash
    stop = true;
    server.join();
}

// ---- M5: bulk jobs don't pile up ----------------------------------------------------------

TEST(bulk_ops, unfinished_jobs_are_limited_and_old_jobs_expire) {
    Fixture f;
    std::vector<std::string> ids;
    for (size_t i = 0; i < services::BulkService::kMaxActiveJobsPerOrg; ++i) {
        auto job = f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", "Lead"}, {"operation", "insert"}}),
                              f.admin_token);
        REQUIRE_EQ(job.status, 201);
        ids.push_back(job.json.get_string("id"));
    }
    auto over = f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", "Lead"}, {"operation", "insert"}}),
                           f.admin_token);
    CHECK_EQ(over.status, 400);
    CHECK_EQ(error_code(over), std::string("LIMIT_EXCEEDED"));
    // Aborting frees a slot.
    f.api.patch("/services/data/v1/jobs/ingest/" + ids[0], f.obj({{"state", "Aborted"}}), f.admin_token);
    CHECK_EQ(f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", "Lead"}, {"operation", "insert"}}),
                        f.admin_token)
                 .status,
             201);
    services::BulkService& bulk = f.api.app.bulk();
    const size_t before = bulk.job_count();
    const int64_t now = timeutil::now_ms();
    CHECK_EQ(bulk.prune(now), size_t{0});
    // A day later the open jobs are aborted; a week after that, all are gone.
    bulk.prune(now + services::BulkService::kMaxOpenMs + 1000);
    CHECK_EQ(f.api.get("/services/data/v1/jobs/ingest/" + ids[1], f.admin_token).json.get_string("state"),
             std::string("Aborted"));
    CHECK_EQ(bulk.prune(now + services::BulkService::kMaxOpenMs + services::BulkService::kKeepFinishedMs + 2000),
             before);
    CHECK_EQ(bulk.job_count(), size_t{0});
}

// ---- M6: one process per data directory ----------------------------------------------------

TEST(storage, data_directory_is_locked) {
    TempDir dir;
    FileLock a;
    FileLock b;
    std::string err;
    const std::string path = (dir.path / "x.lock").string();
    REQUIRE(a.acquire(path, &err));
    CHECK(!b.acquire(path, &err));
    CHECK(err.find("locked") != std::string::npos);
    a.release();
    CHECK(b.acquire(path, &err));
    b.release();

    Config config = testing::test_config();
    config.set("data.dir", dir.path.string());
    {
        Application first(config);
        REQUIRE(first.init(&err));
        Application second(config);
        CHECK(!second.init(&err));
        CHECK(err.find("in use") != std::string::npos);
    }
    Application later(config);  // released when the first one closed
    CHECK(later.init(&err));
}

// ---- L1: web-form redirects --------------------------------------------------------------

TEST(web_forms, return_urls_must_be_allowed) {
    Fixture f;
    REQUIRE_EQ(f.api.patch("/services/data/v1/tooling/settings",
                           json::parse(R"({"webForms":true,"webFormReturnHosts":["www.acme.test","*.shop.test"]})"),
                           f.admin_token)
                   .status,
               200);
    auto submit = [&](const std::string& ret) {
        return f.api.call("POST", "/services/web2lead?oid=" + f.org_id,
                          "LastName=Lee&Company=Co&retURL=" + url::percent_encode(ret), {},
                          {{"Content-Type", "application/x-www-form-urlencoded"}});
    };
    auto allowed = submit("https://www.acme.test/thanks");
    CHECK_EQ(allowed.status, 303);
    CHECK_EQ(allowed.headers.get("Location"), std::string("https://www.acme.test/thanks"));
    CHECK_EQ(submit("http://eu.shop.test/ok").status, 303);
    for (const char* refused : {"https://evil.test/phish", "https://www.acme.test.evil.test/", "javascript:alert(1)",
                                "https://shop.test.evil/", "https://evilshop.test/", "//evil.test/"}) {
        auto r = submit(refused);
        if (r.status != 201) testing::record_failure(__FILE__, __LINE__, std::string("redirected to ") + refused);
    }
    // The leads were still created.
    CHECK(f.api.query("SELECT Id FROM Lead", f.admin_token).json.get_int("totalSize") >= 8);
}

// ---- L2: password changes end sessions ----------------------------------------------------

TEST(api_auth, password_change_ends_old_sessions) {
    Fixture f;
    const std::string user = testing::address("rotate");
    const std::string uid = f.api.create_user(f.admin_token, user, "Rotate", "Standard User", "Original2026");
    const std::string old_token = f.api.login(user, "Original2026");
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE_EQ(f.api.post("/services/data/v1/users/me/password",
                          f.obj({{"currentPassword", "Original2026"}, {"newPassword", "Rotated2026x"}}), old_token)
                   .status,
               204);
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", old_token).status, 401);
    const std::string new_token = f.api.login(user, "Rotated2026x");
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", new_token).status, 200);
    // A support reset does the same.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE_EQ(f.api.post("/services/admin/v1/orgs/" + f.org_id + "/users/" + uid + "/password",
                          f.obj({{"temporaryPassword", "Temporary2026"}}), f.admin_token)
                   .status,
               200);
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", new_token).status, 401);
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", f.admin_token).status, 200);  // other users unaffected
}

// ---- L3: CSV for spreadsheets ---------------------------------------------------------------

TEST(api_reports, csv_export_neutralises_formulas) {
    CHECK_EQ(csv::spreadsheet_safe("=HYPERLINK(\"http://evil\",\"x\")"), std::string("'=HYPERLINK(\"http://evil\",\"x\")"));
    CHECK_EQ(csv::spreadsheet_safe("@SUM(A1)"), std::string("'@SUM(A1)"));
    CHECK_EQ(csv::spreadsheet_safe("+1 555 0100"), std::string("'+1 555 0100"));
    CHECK_EQ(csv::spreadsheet_safe("-5"), std::string("-5"));
    CHECK_EQ(csv::spreadsheet_safe("-1.5e3"), std::string("-1.5e3"));
    CHECK_EQ(csv::spreadsheet_safe("Acme"), std::string("Acme"));
    CHECK_EQ(csv::spreadsheet_safe(""), std::string(""));

    Fixture f;
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "=HYPERLINK(\"http://evil\",\"Click\")"}}));
    auto report = f.api.post("/services/data/v1/analytics/reports",
                             json::parse(R"({"name":"All","object":"Account","columns":["Name"]})"), f.admin_token);
    REQUIRE_EQ(report.status, 201);
    auto csv = f.api.call("POST", "/services/data/v1/analytics/reports/" + report.json.get_string("id") + "/run?format=csv",
                          "{}", f.admin_token);
    REQUIRE_EQ(csv.status, 200);
    CHECK(csv.body.find("\"'=HYPERLINK(") != std::string::npos || csv.body.find("'=HYPERLINK(") != std::string::npos);
}

// ---- L4: Secure cookies ------------------------------------------------------------------------

TEST(api_auth, session_cookie_secure_flag) {
    auto cookie = [](testing::TestApp& api, const std::string& user,
                     const std::vector<std::pair<std::string, std::string>>& extra) {
        std::vector<std::pair<std::string, std::string>> headers = {
            {"Content-Type", "application/x-www-form-urlencoded"}};
        headers.insert(headers.end(), extra.begin(), extra.end());
        return api
            .call("POST", "/services/oauth2/token",
                  "grant_type=password&username=" + url::percent_encode(user) + "&password=Cookie2026xx", {}, headers)
            .headers.get("Set-Cookie");
    };
    {
        testing::TestApp api;
        const std::string user = testing::address("cookie");
        api.signup("Cookie", user, "Cookie2026xx");
        CHECK(cookie(api, user, {}).find("Secure") == std::string::npos);
        // An untrusted client claiming HTTPS doesn't count.
        CHECK(cookie(api, user, {{"X-Forwarded-Proto", "https"}}).find("Secure") == std::string::npos);
    }
    {
        Config config = testing::test_config();
        config.set("server.trusted_proxies", "127.0.0.1");  // the harness's peer address
        testing::TestApp api(config);
        const std::string user = testing::address("cookie");
        api.signup("Cookie", user, "Cookie2026xx");
        CHECK(cookie(api, user, {{"X-Forwarded-Proto", "https"}}).find("; Secure") != std::string::npos);
        CHECK(cookie(api, user, {{"X-Forwarded-Proto", "http"}}).find("Secure") == std::string::npos);
    }
    {
        Config config = testing::test_config();
        config.set("server.secure_cookies", "true");
        testing::TestApp api(config);
        const std::string user = testing::address("cookie");
        api.signup("Cookie", user, "Cookie2026xx");
        CHECK(cookie(api, user, {}).find("; Secure") != std::string::npos);
    }
}

// ---- L5: the storage limit is enforced -----------------------------------------------------

TEST(storage, data_storage_limit) {
    Config config = testing::test_config();
    config.set("platform.admin_key_sha256", crypto::to_hex(crypto::sha256("storage-key")));
    testing::TestApp api(config);
    const std::string admin = testing::address("full");
    const std::string org_id = api.signup("Full", admin, "Storage2026x");
    const std::string token = api.login(admin, "Storage2026x");
    REQUIRE_EQ(api.call("PATCH", "/services/admin/v1/orgs/" + org_id, R"({"storageMb": 1})", {},
                        {{"X-Platform-Admin-Key", "storage-key"}})
                   .status,
               200);
    json::Value big = json::Value::object();
    big.set("Description", std::string(30000, 'x'));
    int created = 0;
    std::string last_id;
    testing::TestApp::Resp r;
    for (int i = 0; i < 100; ++i) {
        big.set("Name", "Big " + std::to_string(i));
        r = api.post("/services/data/v1/sobjects/Account", big, token);
        if (r.status != 201) break;
        last_id = r.json.get_string("id");
        ++created;
    }
    CHECK(created > 20 && created < 60);  // about 1 MB of 30 KB records
    CHECK_EQ(error_code(r), std::string("STORAGE_LIMIT_EXCEEDED"));
    // Updates and deletes still work, and deleting makes room again only
    // once records are purged (the recycle bin still holds them).
    CHECK_EQ(api.patch("/services/data/v1/sobjects/Account/" + last_id, json::parse(R"({"Phone":"1"})"), token).status,
             204);
    auto limits = api.get("/services/data/v1/limits", token);
    CHECK(limits.json.at("DataStorageMB").get_int("Remaining") <= 0);

    // The running byte count matches a full recount after puts, updates and erases.
    storage::Database db;
    for (int i = 0; i < 50; ++i) {
        Record rec;
        rec.id = "001" + std::to_string(100000000000 + i) + "AAA";
        rec.object = "Account";
        rec.set("Name", FieldValue::string(std::string(static_cast<size_t>(i), 'n')));
        db.put(rec);
        if (i % 3 == 0) {
            rec.set("Name", FieldValue::string("renamed"));
            db.put(rec);
        }
        if (i % 5 == 0) db.erase("Account", rec.id);
    }
    uint64_t recount = 0;
    for (const auto& [id, rec] : db.find_table("Account")->rows()) {
        recount += 64;
        for (const auto& [name, v] : rec.fields) {
            recount += name.size() + 16;
            if (v.kind() == ValueKind::String) recount += v.as_string().size();
        }
    }
    CHECK_EQ(db.approximate_bytes(), recount);
}

// ---- L7 / L8 ----------------------------------------------------------------------------------

TEST(audit, outbox_limit_is_per_org) {
    services::Outbox outbox(3);
    for (int i = 0; i < 5; ++i) outbox.send("A", "u", "a@x.test", "s" + std::to_string(i), "b");
    outbox.send("B", "u", "b@x.test", "only", "b");
    for (int i = 0; i < 5; ++i) outbox.send("A", "u", "a@x.test", "t" + std::to_string(i), "b");
    CHECK_EQ(outbox.recent("A", 10).size(), size_t{3});
    const auto b = outbox.recent("B", 10);
    REQUIRE_EQ(b.size(), size_t{1});  // not pushed out by org A
    CHECK_EQ(b[0].subject, std::string("only"));
}

TEST(strutil, errno_text_is_thread_safe) {
    const std::string expected = str::errno_text(ENOENT);
    CHECK(!expected.empty());
    std::atomic<int> mismatches{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 2000; ++i) {
                const int e = (i + t) % 2 ? ENOENT : EACCES;
                const std::string text = str::errno_text(e);
                if (e == ENOENT && text != expected) ++mismatches;
            }
        });
    }
    for (std::thread& th : threads) th.join();
    CHECK_EQ(mismatches.load(), 0);
    CHECK(!str::errno_text(123456).empty());
}
