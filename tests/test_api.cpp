// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

#include "harness.hpp"
#include "http/server.hpp"
#include "http/socket.hpp"
#include "services/files.hpp"
#include "util/crypto.hpp"
#include "util/log.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"

using namespace tcrm;
using testing::Fixture;

namespace {

std::string error_code(const testing::TestApp::Resp& r) {
    if (r.json.is_array() && !r.json.empty()) return r.json[0].get_string("errorCode");
    return r.json.get_string("error");
}

testing::TestApp::Resp form_login(testing::TestApp& api, const std::string& user, const std::string& password) {
    return api.call("POST", "/services/oauth2/token",
                    "grant_type=password&username=" + url::percent_encode(user) + "&password=" + url::percent_encode(password),
                    {}, {{"Content-Type", "application/x-www-form-urlencoded"}});
}

template <typename Pred>
bool wait_for(Pred pred, int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

}  // namespace

TEST(api_auth, password_login_and_errors) {
    Fixture f;
    auto ok = form_login(f.api, f.admin_user, Fixture::kPassword);
    REQUIRE_EQ(ok.status, 200);
    CHECK_EQ(ok.json.get_string("token_type"), std::string("Bearer"));
    CHECK_EQ(ok.json.get_string("org_id"), f.org_id);
    CHECK(!ok.json.get_string("refresh_token").empty());
    CHECK(ok.headers.get("Set-Cookie").find("sid=") == 0);

    auto bad = form_login(f.api, f.admin_user, "wrong-password1");
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(bad.json.get_string("error"), std::string("invalid_grant"));
    CHECK_EQ(form_login(f.api, testing::address("nobody"), "whatever1").status, 400);
    auto missing = f.api.call("POST", "/services/oauth2/token", "grant_type=password", {},
                              {{"Content-Type", "application/x-www-form-urlencoded"}});
    CHECK_EQ(missing.json.get_string("error"), std::string("invalid_request"));
    auto unsupported = f.api.call("POST", "/services/oauth2/token", "grant_type=magic", {},
                                  {{"Content-Type", "application/x-www-form-urlencoded"}});
    CHECK_EQ(unsupported.json.get_string("error"), std::string("unsupported_grant_type"));

    // JSON bodies work too.
    json::Value body = json::Value::object();
    body.set("grant_type", "password");
    body.set("username", f.admin_user);
    body.set("password", Fixture::kPassword);
    CHECK_EQ(f.api.post("/services/oauth2/token", body).status, 200);
}

TEST(api_auth, lockout_after_repeated_failures) {
    Fixture f;
    for (int i = 0; i < 5; ++i) CHECK_EQ(form_login(f.api, f.admin_user, "nope-nope-" + std::to_string(i)).status, 400);
    auto locked = form_login(f.api, f.admin_user, Fixture::kPassword);
    CHECK_EQ(locked.status, 400);
    CHECK(locked.body.find("locked") != std::string::npos);
}

TEST(api_auth, tokens_refresh_revoke_and_cookies) {
    Fixture f;
    auto login = form_login(f.api, f.admin_user, Fixture::kPassword);
    const std::string access = login.json.get_string("access_token");
    const std::string refresh = login.json.get_string("refresh_token");

    CHECK_EQ(f.api.get("/services/oauth2/userinfo", access).status, 200);
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", access).json.get_string("organization_id"), f.org_id);
    CHECK_EQ(f.api.get("/services/data/v1/sobjects", "").status, 401);
    CHECK_EQ(f.api.get("/services/data/v1/sobjects", "v1.garbage.token").status, 401);
    CHECK_EQ(f.api.get("/services/data/v1/sobjects", access + "x").status, 401);
    auto via_cookie = f.api.call("GET", "/services/oauth2/userinfo", {}, {}, {{"Cookie", "theme=dark; sid=" + access}});
    CHECK_EQ(via_cookie.status, 200);

    auto refreshed = f.api.call("POST", "/services/oauth2/token", "grant_type=refresh_token&refresh_token=" + refresh, {},
                                {{"Content-Type", "application/x-www-form-urlencoded"}});
    REQUIRE_EQ(refreshed.status, 200);
    const std::string access2 = refreshed.json.get_string("access_token");
    CHECK(access2 != access);
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", access2).status, 200);

    CHECK_EQ(f.api.call("POST", "/services/oauth2/revoke", "token=" + access, {},
                        {{"Content-Type", "application/x-www-form-urlencoded"}})
                 .status,
             200);
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", access).status, 401);
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", access2).status, 200);
    CHECK_EQ(f.api.call("POST", "/services/oauth2/token", "grant_type=refresh_token&refresh_token=rt_bogus", {},
                        {{"Content-Type", "application/x-www-form-urlencoded"}})
                 .status,
             400);
}

TEST(api_auth, password_reset_flow) {
    Fixture f;
    const std::string user = testing::address("forgetful");
    f.api.create_user(f.admin_token, user, "Forgetful", "Standard User", "Original123");
    CHECK_EQ(f.api.post("/services/auth/password/forgot", f.obj({{"username", user}})).status, 200);
    CHECK_EQ(f.api.post("/services/auth/password/forgot", f.obj({{"username", testing::address("ghost")}})).status, 200);
    const auto mails = f.api.app.outbox().recent(f.org_id, 10);
    REQUIRE(!mails.empty());
    const std::string body = mails[0].body;
    const std::string marker = "password: ";
    const size_t at = body.find(marker);
    REQUIRE(at != std::string::npos);
    const std::string code = body.substr(at + marker.size(), 10);

    auto wrong = f.api.post("/services/auth/password/reset",
                            f.obj({{"username", user}, {"code", "WRONGCODE1"}, {"newPassword", "Brandnew123"}}));
    CHECK_EQ(wrong.status, 400);
    auto weak = f.api.post("/services/auth/password/reset",
                           f.obj({{"username", user}, {"code", code}, {"newPassword", "short"}}));
    CHECK_EQ(weak.status, 400);
    auto ok = f.api.post("/services/auth/password/reset",
                         f.obj({{"username", user}, {"code", code}, {"newPassword", "Brandnew123"}}));
    CHECK_EQ(ok.status, 200);
    CHECK_EQ(form_login(f.api, user, "Original123").status, 400);
    CHECK_EQ(form_login(f.api, user, "Brandnew123").status, 200);
    // Codes work once.
    CHECK_EQ(f.api.post("/services/auth/password/reset",
                        f.obj({{"username", user}, {"code", code}, {"newPassword", "Another1234"}}))
                 .status,
             400);
}

TEST(api_auth, api_keys) {
    Fixture f;
    auto created = f.api.post("/services/data/v1/users/me/apikeys", f.obj({{"label", "ETL"}}), f.admin_token);
    REQUIRE_EQ(created.status, 201);
    const std::string key = created.json.get_string("key");
    CHECK(key.rfind("tck_", 0) == 0);
    auto with_key = f.api.call("GET", "/services/data/v1/sobjects", {}, {}, {{"Authorization", "ApiKey " + key}});
    CHECK_EQ(with_key.status, 200);
    CHECK_EQ(f.api.call("GET", "/services/data/v1/sobjects", {}, {}, {{"Authorization", "ApiKey " + key + "0"}}).status,
             401);
    CHECK_EQ(f.api.call("GET", "/services/data/v1/sobjects", {}, {}, {{"Authorization", "ApiKey nonsense"}}).status, 401);
    auto list = f.api.get("/services/data/v1/users/me/apikeys", f.admin_token);
    REQUIRE_EQ(list.json.at("records").size(), size_t{1});
    CHECK(!list.json.at("records")[0].contains("hash"));
    const std::string key_id = created.json.get_string("id");
    CHECK_EQ(f.api.del("/services/data/v1/users/me/apikeys/" + key_id, f.admin_token).status, 204);
    CHECK_EQ(f.api.call("GET", "/services/data/v1/sobjects", {}, {}, {{"Authorization", "ApiKey " + key}}).status, 401);
}

TEST(api_auth, lockout_ignores_username_case) {
    // Logins match usernames case-insensitively, so failures must be counted
    // that way too; otherwise every capitalisation gets fresh attempts.
    Fixture f;
    std::string upper = str::to_upper(f.admin_user);
    for (int i = 0; i < 5; ++i) {
        std::string variant = f.admin_user;
        variant[static_cast<size_t>(i) % variant.size()] = upper[static_cast<size_t>(i) % upper.size()];
        if (i == 4) variant = upper;
        CHECK_EQ(form_login(f.api, variant, "nope-nope-" + std::to_string(i)).status, 400);
    }
    for (const std::string& name : {f.admin_user, upper}) {
        auto locked = form_login(f.api, name, Fixture::kPassword);
        CHECK_EQ(locked.status, 400);
        CHECK(locked.json.get_string("error_description").find("locked") != std::string::npos);
    }
}

TEST(api_auth, forged_signatures_are_rejected) {
    Fixture f;
    const std::string token = f.admin_token;
    const size_t dot = token.rfind('.');
    REQUIRE(dot != std::string::npos);
    std::string flipped = token;
    flipped.back() = flipped.back() == 'A' ? 'B' : 'A';
    for (const std::string& forged : {flipped, token.substr(0, dot + 1), token.substr(0, token.size() - 1),
                                      token.substr(0, dot + 1) + std::string(43, 'A'), token + "A"}) {
        CHECK_EQ(f.api.get("/services/oauth2/userinfo", forged).status, 401);
    }
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", token).status, 200);
}

TEST(api_auth, secrets_stay_out_of_logs) {
    namespace fs = std::filesystem;
    const fs::path log_path = fs::temp_directory_path() / ("tropicrm-log-" + crypto::to_hex(crypto::random_bytes(6)));
    log::Logger& logger = log::Logger::instance();
    struct Restore {
        log::Logger& l;
        ~Restore() {
            l.set_file("");
            l.set_stderr(true);
            l.set_level(log::Level::Off);
        }
    } restore{logger};
    logger.set_stderr(false);
    REQUIRE(logger.set_file(log_path.string()));
    logger.set_level(log::Level::Info);

    Config config = testing::test_config();
    config.set("log.requests", "true");
    testing::TestApp api(config);
    const std::string admin = testing::address("logged");
    api.signup("Logged", admin, "Logged2026xx");
    const std::string token = api.login(admin, "Logged2026xx");
    const std::string user = testing::address("forgetful");
    api.create_user(token, user, "Forgetful", "Standard User", "Original123");

    // Failed logins: form body and query string.
    form_login(api, admin, "Wrong-Form-Secret-1");
    api.call("POST", "/services/oauth2/token?grant_type=password&username=" + url::percent_encode(admin) +
                         "&password=Wrong-Query-Secret-2");
    // A reset: the emailed code, then a failed attempt carrying code and new password.
    api.post("/services/auth/password/forgot", json::parse("{\"username\":\"" + user + "\"}"));
    const auto mails = api.app.outbox().recent(api.app.registry().find_by_username(user)->id(), 1);
    REQUIRE_EQ(mails.size(), size_t{1});
    const std::string marker = "password: ";
    const std::string code = mails[0].body.substr(mails[0].body.find(marker) + marker.size(), 10);
    api.post("/services/auth/password/reset",
             json::parse(R"({"username":"nobody@x.test","code":"CODE-SECRET-3","newPassword":"New-Secret-4"})"));
    // A rejected user creation with a password in a nested-looking body.
    api.post("/services/data/v1/users",
             json::parse(R"({"username":"bad","lastName":"X","password":"Created-Secret-5","extra":{"apiKey":"K-6"}})"),
             token);
    logger.set_file("");  // flush and close

    std::ifstream in(log_path);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string logged = ss.str();
    std::error_code ec;
    fs::remove(log_path, ec);
    REQUIRE(logged.find("/services/oauth2/token") != std::string::npos);  // requests are still logged
    CHECK(logged.find("[REDACTED]") != std::string::npos);
    CHECK(logged.find("request body") != std::string::npos);
    for (const std::string& secret : {std::string("Wrong-Form-Secret-1"), std::string("Wrong-Query-Secret-2"),
                                      std::string("CODE-SECRET-3"), std::string("New-Secret-4"),
                                      std::string("Created-Secret-5"), std::string("K-6"), code,
                                      std::string("Logged2026xx"), std::string("Original123")}) {
        if (logged.find(secret) != std::string::npos) {
            testing::record_failure(__FILE__, __LINE__, "secret in log: " + secret);
        }
    }
}

TEST(api_auth, reset_codes_never_leave_through_the_outbox_api) {
    Fixture f;
    // A View Setup user can read the outbox; a live code there would let them
    // take over any account, including the administrator's.
    auto profile = f.api.post("/services/data/v1/tooling/profiles",
                              f.obj({{"name", "Auditor"}, {"cloneFrom", "Read Only"}}), f.admin_token);
    REQUIRE_EQ(profile.status, 201);
    REQUIRE_EQ(f.api.patch("/services/data/v1/tooling/profiles/" + profile.json.get_string("id"),
                           json::parse(R"({"systemPermissions": {"ViewSetup": true, "ApiEnabled": true}})"),
                           f.admin_token)
                   .status,
               200);
    const std::string auditor = testing::address("auditor");
    f.api.create_user(f.admin_token, auditor, "Auditor", "Auditor", "Auditor2026x");
    const std::string auditor_token = f.api.login(auditor, "Auditor2026x");
    // Reset codes from both the forgot-password flow and user creation.
    f.api.post("/services/auth/password/forgot", f.obj({{"username", f.admin_user}}));
    json::Value invite = json::Value::object();
    invite.set("username", testing::address("invited"));
    invite.set("lastName", "Invited");
    REQUIRE_EQ(f.api.post("/services/data/v1/users", invite, f.admin_token).status, 201);

    std::vector<std::string> codes;
    for (const auto& m : f.api.app.outbox().recent(f.org_id, 10)) {
        const size_t at = m.body.find("password: ");
        if (at != std::string::npos) codes.push_back(m.body.substr(at + 10, 10));
    }
    REQUIRE_EQ(codes.size(), size_t{2});
    for (const std::string& t : {auditor_token, f.admin_token}) {
        auto outbox = f.api.get("/services/data/v1/outbox", t);
        REQUIRE_EQ(outbox.status, 200);
        size_t resets = 0;
        for (const json::Value& m : outbox.json.at("records").as_array()) {
            if (m.get_string("subject") != "Reset your TropiCRM password") continue;
            ++resets;
            CHECK(m.get_bool("confidential", false));
        }
        CHECK_EQ(resets, size_t{2});
        for (const std::string& code : codes) CHECK(outbox.body.find(code) == std::string::npos);
    }
    // The codes still work for their owners.
    auto reset = f.api.post("/services/auth/password/reset",
                            f.obj({{"username", f.admin_user}, {"code", codes[1]}, {"newPassword", "Rotated2026x"}}));
    CHECK_EQ(reset.status, 200);
}

TEST(api_auth, tokens_expire) {
    // exp is in milliseconds; comparing it with seconds made tokens immortal.
    auth::TokenService expired(std::string(32, 'k'), 0);
    auth::TokenClaims claims;
    claims.org_id = "00D000000000001AAA";
    claims.user_id = "005000000000001AAA";
    auth::TokenClaims out;
    std::string reason;
    CHECK(!expired.verify(expired.issue(claims), &out, &reason));
    CHECK_EQ(reason, std::string("token expired"));

    auth::TokenService fresh(std::string(32, 'k'), 3600);
    REQUIRE(fresh.verify(fresh.issue(claims), &out, &reason));
    const int64_t now = timeutil::now_ms();
    CHECK(out.expires_at > now + 3500 * 1000 && out.expires_at <= now + 3600 * 1000);

    // A token issued with a 1-second lifetime stops working once it passes.
    Config config = testing::test_config();
    config.set("auth.token_ttl_seconds", "1");
    testing::TestApp api(config);
    const std::string admin = testing::address("brief");
    api.signup("Brief", admin, "Briefly2026x");
    const std::string token = api.login(admin, "Briefly2026x");
    CHECK_EQ(api.get("/services/oauth2/userinfo", token).status, 200);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    CHECK_EQ(api.get("/services/oauth2/userinfo", token).status, 401);
}

TEST(api_auth, reset_codes_are_unpredictable) {
    // Codes used to come from a PRNG seeded with the current second, so two
    // resets requested in the same second got the same code.
    Fixture f;
    const std::string a = testing::address("reset-a");
    const std::string b = testing::address("reset-b");
    f.api.create_user(f.admin_token, a, "A", "Standard User", "Original123");
    f.api.create_user(f.admin_token, b, "B", "Standard User", "Original123");
    f.api.post("/services/auth/password/forgot", f.obj({{"username", a}}));
    f.api.post("/services/auth/password/forgot", f.obj({{"username", b}}));
    const auto mails = f.api.app.outbox().recent(f.org_id, 2);
    REQUIRE_EQ(mails.size(), size_t{2});
    auto code_of = [](const std::string& body) {
        const std::string marker = "password: ";
        const size_t at = body.find(marker);
        return at == std::string::npos ? std::string() : body.substr(at + marker.size(), 10);
    };
    const std::string ca = code_of(mails[0].body);
    const std::string cb = code_of(mails[1].body);
    REQUIRE_EQ(ca.size(), size_t{10});
    REQUIRE_EQ(cb.size(), size_t{10});
    CHECK(ca != cb);
    for (char c : ca + cb) CHECK(std::string("ABCDEFGHJKLMNPQRSTUVWXYZ23456789").find(c) != std::string::npos);
}

TEST(api_basics, discovery_and_errors) {
    Fixture f;
    auto versions = f.api.get("/services/data", "");
    REQUIRE_EQ(versions.status, 200);
    CHECK_EQ(versions.json[0].get_string("url"), std::string("/services/data/v1"));
    CHECK_EQ(f.api.get("/healthz", "").json.get_string("status"), std::string("ok"));
    auto resources = f.api.get("/services/data/v1", f.admin_token);
    CHECK_EQ(resources.json.get_string("query"), std::string("/services/data/v1/query"));
    CHECK(!resources.headers.get("Sforce-Limit-Info").empty());

    auto global = f.api.get("/services/data/v1/sobjects", f.admin_token);
    REQUIRE_EQ(global.status, 200);
    CHECK(global.json.at("sobjects").size() >= 12);

    auto describe = f.api.get("/services/data/v1/sobjects/Opportunity/describe", f.admin_token);
    REQUIRE_EQ(describe.status, 200);
    CHECK_EQ(describe.json.get_string("keyPrefix"), std::string("006"));
    bool stage = false;
    for (const json::Value& fld : describe.json.at("fields").as_array()) {
        if (fld.get_string("name") == "StageName") {
            stage = true;
            CHECK_EQ(fld.get_string("type"), std::string("picklist"));
            CHECK(fld.at("picklistValues").size() >= 10);
            CHECK_EQ(fld.get_bool("nillable", true), false);
        }
    }
    CHECK(stage);
    auto account = f.api.get("/services/data/v1/sobjects/Account/describe", f.admin_token);
    bool contacts = false;
    for (const json::Value& rel : account.json.at("childRelationships").as_array()) {
        contacts |= rel.get_string("relationshipName") == "Contacts";
    }
    CHECK(contacts);

    auto missing = f.api.get("/services/data/v1/nope", f.admin_token);
    CHECK_EQ(missing.status, 404);
    CHECK_EQ(error_code(missing), std::string("NOT_FOUND"));
    auto wrong_method = f.api.call("PUT", "/services/data/v1/query", "{}", f.admin_token);
    CHECK_EQ(wrong_method.status, 405);
    CHECK(!wrong_method.headers.get("Allow").empty());
    CHECK_EQ(f.api.get("/services/data/v1/sobjects/Nope/describe", f.admin_token).status, 404);

    auto limits = f.api.get("/services/data/v1/limits", f.admin_token);
    REQUIRE_EQ(limits.status, 200);
    CHECK_EQ(limits.json.at("DailyApiRequests").get_int("Max"), int64_t{15000});

    auto recent = f.api.get("/services/data/v1/sobjects/Account", f.admin_token);
    CHECK_EQ(recent.status, 200);
    CHECK(recent.json.at("recentItems").is_array());
}

TEST(api_basics, cors_preflight) {
    Fixture f;
    auto pre = f.api.call("OPTIONS", "/services/data/v1/query", {}, {}, {{"Origin", "http://app.local.test"}});
    CHECK_EQ(pre.status, 204);
    CHECK(!pre.headers.get("Access-Control-Allow-Methods").empty());
}

TEST(api_basics, cors_origins) {
    const std::string page = "http://app.local.test";
    // Default (no origins configured): no cross-origin access at all.
    {
        Fixture f;
        auto r = f.api.call("GET", "/services/oauth2/userinfo", {}, f.admin_token, {{"Origin", "http://evil.test"}});
        CHECK_EQ(r.status, 200);
        CHECK(!r.headers.has("Access-Control-Allow-Origin"));
        CHECK(!r.headers.has("Access-Control-Allow-Credentials"));
    }
    // Listed origins get credentialed access; others get nothing.
    {
        Config config = testing::test_config();
        config.set("cors.allowed_origins", page + ", http://other.local.test");
        testing::TestApp api(config);
        auto ok = api.call("OPTIONS", "/services/data/v1/query", {}, {}, {{"Origin", page}});
        CHECK_EQ(ok.headers.get("Access-Control-Allow-Origin"), page);
        CHECK_EQ(ok.headers.get("Access-Control-Allow-Credentials"), std::string("true"));
        auto no = api.call("OPTIONS", "/services/data/v1/query", {}, {}, {{"Origin", "http://evil.test"}});
        CHECK(!no.headers.has("Access-Control-Allow-Origin"));
    }
    // "*" allows any origin, but never with credentials.
    {
        Config config = testing::test_config();
        config.set("cors.allowed_origins", "*");
        testing::TestApp api(config);
        auto r = api.call("OPTIONS", "/services/data/v1/query", {}, {}, {{"Origin", "http://evil.test"}});
        CHECK_EQ(r.headers.get("Access-Control-Allow-Origin"), std::string("*"));
        CHECK(!r.headers.has("Access-Control-Allow-Credentials"));
    }
    // The session cookie isn't sent on cross-site requests.
    Fixture f;
    auto login = form_login(f.api, f.admin_user, Fixture::kPassword);
    CHECK(login.headers.get("Set-Cookie").find("SameSite=Lax") != std::string::npos);
}

TEST(api_basics, deeply_nested_input_is_rejected) {
    Fixture f;
    // Unauthenticated: this used to overflow the stack and kill the server.
    auto signup = f.api.call("POST", "/services/signup", std::string(1000000, '['));
    CHECK_EQ(signup.status, 400);
    CHECK_EQ(error_code(signup), std::string("JSON_PARSER_ERROR"));
    auto form = f.api.call("POST", "/services/oauth2/token", std::string(1000000, '{'), {},
                           {{"Content-Type", "application/json"}});
    CHECK_EQ(form.status, 400);

    // Authenticated formula and query input.
    json::Value rule = json::Value::object();
    rule.set("name", "Deep");
    rule.set("object", "Account");
    rule.set("errorMessage", "no");
    rule.set("errorConditionFormula", std::string(100000, '(') + "true" + std::string(100000, ')'));
    CHECK_EQ(f.api.post("/services/data/v1/tooling/validationRules", rule, f.admin_token).status, 400);
    auto q = f.api.query("SELECT Id FROM Account WHERE " + std::string(45000, '(') + "Name = 'x'" +
                             std::string(45000, ')'),
                         f.admin_token);
    CHECK_EQ(q.status, 400);
    CHECK_EQ(error_code(q), std::string("MALFORMED_QUERY"));
    // The server is still fine.
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", f.admin_token).status, 200);
}

TEST(api_basics, tenant_isolation) {
    Fixture a;
    const std::string other_admin = testing::address("admin", "othercorp");
    a.api.signup("Other Corp", other_admin, "Another2026x");
    const std::string other = a.api.login(other_admin, "Another2026x");
    const std::string acct = a.api.create(a.admin_token, "Account", a.obj({{"Name", "Secret"}}));
    CHECK_EQ(a.api.get("/services/data/v1/sobjects/Account/" + acct, other).status, 404);
    CHECK_EQ(a.api.query("SELECT Id FROM Account", other).json.get_int("totalSize"), int64_t{0});
    CHECK_EQ(a.api.patch("/services/data/v1/sobjects/Account/" + acct, a.obj({{"Name", "Mine"}}), other).status, 404);
    CHECK_EQ(a.api.get("/services/data/v1/search?q=secret", other).json.at("searchRecords").size(), size_t{0});
    // Duplicate usernames are rejected at signup.
    json::Value dup = json::Value::object();
    dup.set("company", "Dupe");
    dup.set("username", a.admin_user);
    dup.set("password", "Whatever2026");
    auto dup_signup = a.api.post("/services/signup", dup);
    CHECK_EQ(dup_signup.status, 409);  // API.md: conflicts such as a duplicate username
    CHECK_EQ(error_code(dup_signup), std::string("DUPLICATE_USERNAME"));
}

TEST(api_basics, search) {
    Fixture f;
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "Globex Corporation"}}));
    f.api.create(f.admin_token, "Contact", f.obj({{"FirstName", "Hank"}, {"LastName", "Scorpio"}}));
    f.api.create(f.admin_token, "Lead", f.obj({{"LastName", "Globetrotter"}, {"Company", "Travel Inc"}}));
    auto r = f.api.get("/services/data/v1/search?q=glob", f.admin_token);
    REQUIRE_EQ(r.status, 200);
    CHECK_EQ(r.json.at("searchRecords").size(), size_t{2});
    r = f.api.get("/services/data/v1/search?q=glob&objects=Account", f.admin_token);
    REQUIRE_EQ(r.json.at("searchRecords").size(), size_t{1});
    CHECK_EQ(r.json.at("searchRecords")[0].get_string("Name"), std::string("Globex Corporation"));
    r = f.api.get("/services/data/v1/search?q=hank+scorpio", f.admin_token);
    REQUIRE_EQ(r.json.at("searchRecords").size(), size_t{1});
    CHECK_EQ(f.api.get("/services/data/v1/search?q=x", f.admin_token).status, 400);
    CHECK_EQ(f.api.get("/services/data/v1/search?q=glob&objects=Nope", f.admin_token).status, 400);
}

TEST(api_composite, references_between_subrequests) {
    Fixture f;
    json::Value body = json::parse(R"({"allOrNone": false, "compositeRequest": [
        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"acct","body":{"Name":"Composite Co"}},
        {"method":"POST","url":"/services/data/v1/sobjects/Contact","referenceId":"ct",
         "body":{"LastName":"Ref","AccountId":"@{acct.id}"}},
        {"method":"GET","url":"/services/data/v1/sobjects/Account/@{acct.id}?fields=Name","referenceId":"read"},
        {"method":"GET","url":"/services/data/v1/query?q=SELECT+Id+FROM+Contact","referenceId":"q"}
    ]})");
    auto r = f.api.post("/services/data/v1/composite", body, f.admin_token);
    REQUIRE_EQ(r.status, 200);
    const json::Value& responses = r.json.at("compositeResponse");
    REQUIRE_EQ(responses.size(), size_t{4});
    CHECK_EQ(responses[0].get_int("httpStatusCode"), int64_t{201});
    CHECK_EQ(responses[1].get_int("httpStatusCode"), int64_t{201});
    CHECK_EQ(responses[2].at("body").get_string("Name"), std::string("Composite Co"));
    CHECK_EQ(responses[3].at("body").get_int("totalSize"), int64_t{1});

    json::Value failing = json::parse(R"({"allOrNone": true, "compositeRequest": [
        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"bad","body":{"Phone":"1"}},
        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"skipped","body":{"Name":"Never"}}
    ]})");
    r = f.api.post("/services/data/v1/composite", failing, f.admin_token);
    REQUIRE_EQ(r.status, 200);
    CHECK_EQ(r.json.at("compositeResponse")[0].get_int("httpStatusCode"), int64_t{400});
    CHECK_EQ(r.json.at("compositeResponse")[1].at("body")[0].get_string("errorCode"), std::string("PROCESSING_HALTED"));
    CHECK_EQ(f.api.query("SELECT Id FROM Account WHERE Name = 'Never'", f.admin_token).json.get_int("totalSize"), int64_t{0});

    json::Value bad_ref = json::parse(R"({"compositeRequest": [
        {"method":"GET","url":"/services/data/v1/sobjects/Account/@{nothing.id}","referenceId":"x"}]})");
    r = f.api.post("/services/data/v1/composite", bad_ref, f.admin_token);
    CHECK_EQ(r.status, 400);
    CHECK_EQ(f.api.post("/services/data/v1/composite", json::parse(R"({"compositeRequest": []})"), f.admin_token).status, 400);
}

TEST(api_users, manage_users) {
    Fixture f;
    const std::string name = testing::address("newhire");
    const std::string id = f.api.create_user(f.admin_token, name, "Hire", "Standard User", "Welcome123");
    const std::string token = f.api.login(name, "Welcome123");
    auto me = f.api.get("/services/data/v1/users/me", token);
    REQUIRE_EQ(me.status, 200);
    CHECK_EQ(me.json.get_string("id"), id);
    CHECK_EQ(me.json.get_string("username"), name);

    CHECK_EQ(f.api.patch("/services/data/v1/users/me", f.obj({{"title", "Analyst"}, {"timezone", "Europe/Paris"}}), token)
                 .status,
             204);
    CHECK_EQ(f.api.get("/services/data/v1/users/me", token).json.get_string("timezone"), std::string("Europe/Paris"));
    CHECK_EQ(f.api.patch("/services/data/v1/users/me", f.obj({{"profileId", "00e000000000001AAA"}}), token).status, 403);
    CHECK_EQ(f.api.patch("/services/data/v1/users/me", f.obj({{"timezone", "Nowhere/Land"}}), token).status, 400);
    CHECK_EQ(f.api.post("/services/data/v1/users", f.obj({{"username", testing::address("x")}, {"lastName", "X"}}), token)
                 .status,
             403);

    // Password change needs the current password.
    CHECK_EQ(f.api.post("/services/data/v1/users/me/password",
                        f.obj({{"currentPassword", "wrong"}, {"newPassword", "Changed1234"}}), token)
                 .status,
             400);
    CHECK_EQ(f.api.post("/services/data/v1/users/me/password",
                        f.obj({{"currentPassword", "Welcome123"}, {"newPassword", "Changed1234"}}), token)
                 .status,
             204);
    CHECK_EQ(form_login(f.api, name, "Changed1234").status, 200);

    // Admins can deactivate users; inactive users can't log in.
    CHECK_EQ(f.api.patch("/services/data/v1/users/" + id, f.obj({{"active", false}}), f.admin_token).status, 204);
    CHECK_EQ(form_login(f.api, name, "Changed1234").status, 400);
    CHECK_EQ(f.api.patch("/services/data/v1/users/me", f.obj({{"active", false}}), f.admin_token).status, 400);
    CHECK_EQ(f.api.post("/services/data/v1/users", f.obj({{"username", "no-at-sign"}, {"lastName", "X"}}), f.admin_token)
                 .status,
             400);
    CHECK_EQ(f.api.post("/services/data/v1/users", f.obj({{"username", name}, {"lastName", "Again"}}), f.admin_token)
                 .status,
             409);  // duplicate username: a conflict, per API.md
}

TEST(api_reports, tabular_and_summary) {
    Fixture f;
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "Beta"}, {"Industry", "Technology"}}));
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "Alpha"}, {"Industry", "Technology"}}));
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "Gamma"}, {"Industry", "Retail"}}));
    json::Value tabular = json::parse(R"({"name":"Tech accounts","object":"Account","columns":["Name","Industry"],
        "filter":"Industry = 'Technology'","sortBy":"Name"})");
    auto created = f.api.post("/services/data/v1/analytics/reports", tabular, f.admin_token);
    REQUIRE_EQ(created.status, 201);
    const std::string id = created.json.get_string("id");
    auto run = f.api.post("/services/data/v1/analytics/reports/" + id + "/run", json::Value::object(), f.admin_token);
    REQUIRE_EQ(run.status, 200);
    REQUIRE_EQ(run.json.at("rows").size(), size_t{2});
    CHECK_EQ(run.json.at("rows")[0][0].as_string(), std::string("Alpha"));
    CHECK_EQ(run.json.at("reportMetadata").get_string("reportFormat"), std::string("TABULAR"));

    json::Value summary = json::parse(R"J({"name":"By industry","object":"Account","groupings":["Industry"],
        "aggregate":"COUNT(Id)","sortBy":"Industry"})J");
    created = f.api.post("/services/data/v1/analytics/reports", summary, f.admin_token);
    REQUIRE_EQ(created.status, 201);
    const std::string sid = created.json.get_string("id");
    run = f.api.post("/services/data/v1/analytics/reports/" + sid + "/run", json::Value::object(), f.admin_token);
    REQUIRE_EQ(run.status, 200);
    REQUIRE_EQ(run.json.at("rows").size(), size_t{2});
    CHECK_EQ(run.json.at("rows")[0][0].as_string(), std::string("Retail"));
    CHECK_EQ(run.json.at("rows")[1][1].as_int(), int64_t{2});
    CHECK_NEAR(run.json.get_double("grandTotal"), 3.0, 1e-9);

    auto csv_run = f.api.call("POST", "/services/data/v1/analytics/reports/" + sid + "/run?format=csv", "{}", f.admin_token);
    REQUIRE_EQ(csv_run.status, 200);
    CHECK_EQ(csv_run.headers.get("Content-Type"), std::string("text/csv"));
    CHECK_EQ(csv_run.body, std::string("Industry,COUNT(Id)\r\nRetail,1\r\nTechnology,2\r\n"));

    CHECK_EQ(f.api.get("/services/data/v1/analytics/reports", f.admin_token).json.at("records").size(), size_t{2});
    auto bad = f.api.post("/services/data/v1/analytics/reports",
                          json::parse(R"({"name":"Broken","object":"Account","columns":["Name"],"filter":"Name ="})"),
                          f.admin_token);
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(f.api.del("/services/data/v1/analytics/reports/" + id, f.admin_token).status, 204);
    CHECK_EQ(f.api.get("/services/data/v1/analytics/reports/" + id, f.admin_token).status, 404);
}

TEST(api_bulk, insert_job) {
    Fixture f;
    auto job = f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", "Account"}, {"operation", "insert"}}),
                          f.admin_token);
    REQUIRE_EQ(job.status, 201);
    const std::string id = job.json.get_string("id");
    CHECK_EQ(job.json.get_string("state"), std::string("Open"));
    const std::string data = "Name,Industry,AnnualRevenue\nBulk One,Technology,1000\n\"Bulk, Two\",Retail,\n"
                             "Bulk Three,NotAnIndustry,5\n,Technology,1\n";
    CHECK_EQ(f.api.call("PUT", "/services/data/v1/jobs/ingest/" + id + "/batches", data, f.admin_token,
                        {{"Content-Type", "text/csv"}})
                 .status,
             201);
    auto closed = f.api.patch("/services/data/v1/jobs/ingest/" + id, f.obj({{"state", "UploadComplete"}}), f.admin_token);
    REQUIRE_EQ(closed.status, 200);
    REQUIRE(wait_for([&] {
        const std::string state = f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).json.get_string("state");
        return state == "JobComplete" || state == "Failed";
    }));
    auto info = f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token);
    CHECK_EQ(info.json.get_string("state"), std::string("JobComplete"));
    CHECK_EQ(info.json.get_int("numberRecordsProcessed"), int64_t{4});
    CHECK_EQ(info.json.get_int("numberRecordsFailed"), int64_t{1});
    CHECK_EQ(f.api.query("SELECT Id FROM Account", f.admin_token).json.get_int("totalSize"), int64_t{3});
    auto failed = f.api.get("/services/data/v1/jobs/ingest/" + id + "/failedResults", f.admin_token);
    CHECK(failed.body.find("REQUIRED_FIELD_MISSING") != std::string::npos);
    auto succeeded = f.api.get("/services/data/v1/jobs/ingest/" + id + "/successfulResults", f.admin_token);
    CHECK(succeeded.body.find("\"Bulk, Two\"") != std::string::npos);
    CHECK_EQ(f.api.get("/services/data/v1/jobs/ingest", f.admin_token).json.at("records").size(), size_t{1});
    CHECK_EQ(f.api.del("/services/data/v1/jobs/ingest/" + id, f.admin_token).status, 204);
    CHECK_EQ(f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).status, 404);

    auto bad = f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", "Account"}, {"operation", "merge"}}), f.admin_token);
    CHECK_EQ(bad.status, 400);
}

TEST(api_bulk, unknown_column_fails_job) {
    Fixture f;
    auto job = f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", "Contact"}, {"operation", "insert"}}),
                          f.admin_token);
    const std::string id = job.json.get_string("id");
    f.api.call("PUT", "/services/data/v1/jobs/ingest/" + id + "/batches", "LastName,Shoe_Size__c\nX,9\n", f.admin_token);
    f.api.patch("/services/data/v1/jobs/ingest/" + id, f.obj({{"state", "UploadComplete"}}), f.admin_token);
    REQUIRE(wait_for([&] {
        return f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).json.get_string("state") == "Failed";
    }));
    CHECK(f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).json.get_string("errorMessage").find("Shoe_Size__c") !=
          std::string::npos);
}

TEST(api_users, no_self_promotion_or_credential_leaks) {
    Fixture f;
    const std::string user = testing::address("sally");
    const std::string uid = f.api.create_user(f.admin_token, user, "Sally", "Standard User", "Standard2026x");
    const std::string token = f.api.login(user, "Standard2026x");
    f.api.post("/services/data/v1/users/me/apikeys", f.obj({{"label", "ci"}}), token);

    // Admin-only attributes are refused however the key is capitalised.
    for (const char* body : {R"({"ProfileName":"System Administrator"})", R"({"PROFILENAME":"System Administrator"})",
                             R"({"profilename":"System Administrator"})", R"({"RoleId":""})", R"({"ACTIVE":false})",
                             R"({"ManagerId":""})", R"({"UserName":"x@y.test"})"}) {
        CHECK_EQ(f.api.patch("/services/data/v1/users/me", json::parse(body), token).status, 403);
    }
    CHECK_EQ(f.api.get("/services/oauth2/userinfo", f.api.login(user, "Standard2026x")).json.get_string("profile"),
             std::string("Standard User"));
    // Ordinary fields still work.
    CHECK_EQ(f.api.patch("/services/data/v1/users/me", f.obj({{"Title", "Rep"}}), token).status, 204);

    // Credentials never appear in user listings, for anyone.
    for (const std::string& t : {token, f.admin_token}) {
        auto list = f.api.get("/services/data/v1/users", t);
        REQUIRE_EQ(list.status, 200);
        auto one = f.api.get("/services/data/v1/users/" + uid, t);
        REQUIRE_EQ(one.status, 200);
        CHECK_EQ(one.json.get_string("title"), std::string("Rep"));
        for (const std::string& body : {list.body, one.body}) {
            for (const char* secret : {"passwordHash", "passwordSalt", "resetTokenHash", "apiKeys", "\"hash\""}) {
                CHECK(body.find(secret) == std::string::npos);
            }
        }
    }
}

TEST(api_users, usernames_are_unique_across_orgs) {
    Fixture f;
    const std::string taken = testing::address("victim");
    f.api.create_user(f.admin_token, taken, "Victim", "Standard User", "Victim2026x");
    const std::string other_admin = testing::address("admin", "rival");
    f.api.signup("Rival", other_admin, "Rival2026xx");
    const std::string rival = f.api.login(other_admin, "Rival2026xx");

    // Another org can't claim the name (in any capitalisation) and so can't
    // redirect the victim's logins to itself.
    for (const std::string& name : {taken, str::to_upper(taken)}) {
        json::Value body = json::Value::object();
        body.set("username", name);
        body.set("lastName", "Impostor");
        body.set("password", "Hijack2026x");
        auto r = f.api.post("/services/data/v1/users", body, rival);
        CHECK_EQ(r.status, 409);
        CHECK_EQ(error_code(r), std::string("DUPLICATE_USERNAME"));
    }
    // Same answer within the org that has the user.
    json::Value again = json::Value::object();
    again.set("username", taken);
    again.set("lastName", "Again");
    auto same_org = f.api.post("/services/data/v1/users", again, f.admin_token);
    CHECK_EQ(same_org.status, 409);
    CHECK_EQ(error_code(same_org), std::string("DUPLICATE_USERNAME"));
    CHECK_EQ(form_login(f.api, taken, "Hijack2026x").status, 400);
    auto victim = form_login(f.api, taken, "Victim2026x");
    REQUIRE_EQ(victim.status, 200);
    CHECK_EQ(victim.json.get_string("org_id"), f.org_id);

    // Nor can a new org sign up with it; a failed signup doesn't keep the name.
    json::Value signup = json::Value::object();
    signup.set("company", "Squatter");
    signup.set("username", taken);
    signup.set("lastName", "S");
    signup.set("password", "Squat2026xx");
    CHECK_EQ(f.api.post("/services/signup", signup).status, 409);
    const std::string fresh = testing::address("fresh", "newco");
    json::Value bad_tz = json::Value::object();
    bad_tz.set("company", "NewCo");
    bad_tz.set("username", fresh);
    bad_tz.set("lastName", "F");
    bad_tz.set("password", "Fresh2026xx");
    bad_tz.set("timezone", "Moon/Base");
    CHECK_EQ(f.api.post("/services/signup", bad_tz).status, 400);
    bad_tz.erase("timezone");
    CHECK_EQ(f.api.post("/services/signup", bad_tz).status, 201);
}

TEST(api_files, attachments_round_trip) {
    Fixture f;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Has Files"}}));
    auto up = f.api.call("POST", "/services/data/v1/sobjects/Account/" + acct + "/attachments", "hello, file", f.admin_token,
                         {{"X-File-Name", "notes.txt"}, {"Content-Type", "application/octet-stream"}});
    REQUIRE_EQ(up.status, 201);
    const std::string att = up.json.get_string("id");
    auto meta = f.api.get("/services/data/v1/sobjects/Attachment/" + att, f.admin_token);
    REQUIRE_EQ(meta.status, 200);
    CHECK_EQ(meta.json.get_string("Name"), std::string("notes.txt"));
    CHECK_EQ(meta.json.get_string("ContentType"), std::string("text/plain"));
    CHECK_EQ(meta.json.get_int("BodyLength"), int64_t{11});
    CHECK_EQ(meta.json.get_string("ContentHash"), crypto::to_hex(crypto::sha256("hello, file")));
    CHECK(!meta.json.contains("_StorageKey"));
    auto body = f.api.get("/services/data/v1/sobjects/Attachment/" + att + "/body", f.admin_token);
    REQUIRE_EQ(body.status, 200);
    CHECK_EQ(body.body, std::string("hello, file"));
    CHECK(body.headers.get("Content-Disposition").find("notes.txt") != std::string::npos);
    auto q = f.api.query("SELECT Name, Parent.Name FROM Attachment", f.admin_token);
    CHECK_EQ(q.json.at("records")[0].at("Parent").get_string("Name"), std::string("Has Files"));
    CHECK_EQ(f.api.call("POST", "/services/data/v1/sobjects/Account/" + acct + "/attachments", "x", f.admin_token).status, 400);
}

TEST(api_webhooks, delivery_with_signature) {
    std::mutex mu;
    std::vector<http::Request> received;
    http::ServerOptions opts;
    opts.host = "127.0.0.1";
    opts.port = 0;
    opts.workers = 2;
    http::Server receiver(opts, [&](http::Request& req) {
        std::lock_guard<std::mutex> lock(mu);
        received.push_back(req);
        http::Response r;
        r.status = 200;
        r.body = "thanks";
        r.close_connection = true;
        return r;
    });
    std::string err;
    REQUIRE(receiver.start(&err));

    Fixture f;
    json::Value hook = json::Value::object();
    hook.set("name", "CI hook");
    hook.set("url", "http://127.0.0.1:" + std::to_string(receiver.port()) + "/hook");
    auto created = f.api.post("/services/data/v1/webhooks", hook, f.admin_token);
    REQUIRE_EQ(created.status, 201);
    const std::string hook_id = created.json.get_string("id");
    const std::string secret = created.json.get_string("secret");
    CHECK(!secret.empty());
    CHECK(!f.api.get("/services/data/v1/webhooks", f.admin_token).json.at("records")[0].contains("secret"));

    // A workflow rule that posts new high-value opportunities.
    json::Value rule = json::Value::object();
    rule.set("name", "Big deals");
    rule.set("object", "Opportunity");
    rule.set("criteria", "Amount >= 100000");
    rule.set("onUpdate", false);
    json::Value actions = json::Value::array();
    json::Value action = json::Value::object();
    action.set("type", "Webhook");
    action.set("webhookId", hook_id);
    actions.push_back(action);
    rule.set("actions", actions);
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/workflowRules", rule, f.admin_token).status, 201);
    f.api.create(f.admin_token, "Opportunity",
                 f.obj({{"Name", "Small"}, {"StageName", "Prospecting"}, {"CloseDate", "2026-12-01"}, {"Amount", 10}}));
    f.api.create(f.admin_token, "Opportunity",
                 f.obj({{"Name", "Whale"}, {"StageName", "Prospecting"}, {"CloseDate", "2026-12-01"}, {"Amount", 250000}}));

    REQUIRE(wait_for([&] {
        std::lock_guard<std::mutex> lock(mu);
        return !received.empty();
    }));
    {
        std::lock_guard<std::mutex> lock(mu);
        REQUIRE_EQ(received.size(), size_t{1});
        const http::Request& req = received[0];
        CHECK_EQ(req.path, std::string("/hook"));
        CHECK_EQ(req.headers.get("X-TropiCRM-Signature"), services::WebhookService::signature(secret, req.body));
        const json::Value payload = json::parse(req.body);
        CHECK_EQ(payload.get_string("orgId"), f.org_id);
        CHECK_EQ(payload.at("data").at("record").get_string("Name"), std::string("Whale"));
        CHECK_EQ(payload.at("data").get_string("event"), std::string("created"));
    }
    REQUIRE(wait_for([&] {
        return f.api.get("/services/data/v1/webhooks/deliveries", f.admin_token).json.at("records").size() == 1;
    }));
    auto deliveries = f.api.get("/services/data/v1/webhooks/deliveries", f.admin_token);
    CHECK_EQ(deliveries.json.at("records")[0].get_int("status"), int64_t{200});

    CHECK_EQ(f.api.post("/services/data/v1/webhooks", f.obj({{"name", "x"}, {"url", "ftp://nope.test/"}}), f.admin_token).status,
             400);
    CHECK_EQ(f.api.del("/services/data/v1/webhooks/" + hook_id, f.admin_token).status, 204);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    receiver.stop();
}

TEST(api_files, file_names_cannot_escape_the_store) {
    for (const char* evil : {"../../signing.key", "....//....//signing.key", "..\\..\\signing.key", "/etc/passwd",
                             "a/../../b", "..", "."}) {
        const std::string safe = services::FileStore::sanitize(evil);
        CHECK(safe.find('/') == std::string::npos);
        CHECK(safe.find('\\') == std::string::npos);
        CHECK(safe != ".." && safe != ".");
    }
    CHECK_EQ(services::FileStore::sanitize("report.pdf"), std::string("report.pdf"));

    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("tropicrm-files-" + crypto::to_hex(crypto::random_bytes(6)));
    {
        services::FileStore store(root.string());
        const std::string key = store.save("00D000000000001AAA", "00P000000000001AAA", "....//....//....//escaped.txt", "x");
        const fs::path files = root / "orgs" / "00D000000000001AAA" / "files";
        std::string bytes;
        CHECK(store.load("00D000000000001AAA", key, &bytes));
        CHECK_EQ(bytes, std::string("x"));
        for (const auto& entry : fs::recursive_directory_iterator(root)) {
            if (entry.is_regular_file()) {
                const std::string rel = entry.path().lexically_relative(files).string();
                CHECK(!rel.empty() && rel.rfind("..", 0) != 0);
            }
        }
        // Keys stored by older versions can't be used to read outside the store.
        std::ofstream(root / "outside.txt") << "secret";
        CHECK(!store.load("00D000000000001AAA", "00P000000000001AAA/../../../../outside.txt", &bytes));
        CHECK(!store.load("00D000000000001AAA", "/etc/passwd", &bytes));
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(api_admin, support_reset_lifts_lockout) {
    Fixture f;
    const std::string user = testing::address("lockedout");
    const std::string uid = f.api.create_user(f.admin_token, user, "Locked", "Standard User", "Original2026");
    for (int i = 0; i < 5; ++i) form_login(f.api, user, "wrong-guess-" + std::to_string(i));
    REQUIRE_EQ(form_login(f.api, user, "Original2026").json.get_string("error_description").find("locked") !=
                   std::string::npos,
               true);
    auto reset = f.api.post("/services/admin/v1/orgs/" + f.org_id + "/users/" + uid + "/password",
                            f.obj({{"temporaryPassword", "Temporary2026"}}), f.admin_token);
    REQUIRE_EQ(reset.status, 200);
    CHECK_EQ(form_login(f.api, user, "Temporary2026").status, 200);
    // Lockout still works afterwards.
    for (int i = 0; i < 5; ++i) form_login(f.api, user, "wrong-again-" + std::to_string(i));
    CHECK(form_login(f.api, user, "Temporary2026").json.get_string("error_description").find("locked") !=
          std::string::npos);
}

TEST(api_admin, support_tools_are_scoped_to_own_org) {
    Fixture a;
    const std::string a_user = testing::address("alice");
    const std::string a_uid = a.api.create_user(a.admin_token, a_user, "Alice", "Standard User", "Alice2026xx");
    const std::string b_admin = testing::address("admin", "intruder");
    const std::string b_org = a.api.signup("Intruder", b_admin, "Intrude2026x");
    const std::string b = a.api.login(b_admin, "Intrude2026x");

    // Org B's admin can't list or reset org A's users.
    CHECK_EQ(a.api.get("/services/admin/v1/orgs/" + a.org_id + "/users", b).status, 403);
    CHECK_EQ(a.api.post("/services/admin/v1/orgs/" + a.org_id + "/users/" + a_uid + "/password",
                        a.obj({{"temporaryPassword", "Taken2026xx"}}), b)
                 .status,
             403);
    CHECK_EQ(form_login(a.api, a_user, "Taken2026xx").status, 400);
    CHECK_EQ(form_login(a.api, a_user, "Alice2026xx").status, 200);

    // Each admin can still support their own org.
    CHECK_EQ(a.api.get("/services/admin/v1/orgs/" + a.org_id + "/users", a.admin_token).status, 200);
    CHECK_EQ(a.api.get("/services/admin/v1/orgs/" + b_org + "/users", b).status, 200);
    // Users without Manage Users get nothing, even for their own org.
    const std::string alice = a.api.login(a_user, "Alice2026xx");
    CHECK_EQ(a.api.get("/services/admin/v1/orgs/" + a.org_id + "/users", alice).status, 403);
}

TEST(api_webhooks, internal_destinations_are_refused) {
    // Address classification.
    const std::vector<std::pair<std::string, bool>> literals = {
        {"127.0.0.1", false}, {"10.1.2.3", false},   {"172.16.0.1", false}, {"172.31.255.255", false},
        {"172.32.0.1", true}, {"192.168.1.1", false}, {"169.254.169.254", false}, {"100.64.0.1", false},
        {"0.0.0.0", false},   {"255.255.255.255", false}, {"224.0.0.1", false}, {"8.8.8.8", true},
        {"::1", false},       {"::", false},          {"::ffff:127.0.0.1", false}, {"::ffff:169.254.169.254", false},
        {"::ffff:8.8.8.8", true}, {"fe80::1", false}, {"fc00::1", false}, {"fd12:3456::1", false},
        {"ff02::1", false},   {"2001:db8::1", false}, {"64:ff9b::7f00:1", false}, {"64:ff9b::808:808", true},
        {"2002:7f00:1::", false}, {"2606:4700:4700::1111", true}};
    for (const auto& [ip, expected] : literals) {
        const std::optional<bool> is_public = net::ip_literal_is_public(ip);
        if (!is_public || *is_public != expected) testing::record_failure(__FILE__, __LINE__, "misclassified " + ip);
    }
    CHECK(!net::ip_literal_is_public("example.test").has_value());
    CHECK(!net::ip_literal_is_public("127.1").has_value());  // not a literal; resolving it is checked below

    // A receiver on loopback that must never be reached.
    std::atomic<int> hits{0};
    http::ServerOptions opts;
    opts.host = "127.0.0.1";
    opts.port = 0;
    opts.workers = 1;
    http::Server receiver(opts, [&](http::Request&) {
        ++hits;
        return http::Response::no_content();
    });
    std::string err;
    REQUIRE(receiver.start(&err));
    const std::string port = std::to_string(receiver.port());
    CHECK(!net::connect_tcp("127.0.0.1", receiver.port(), 1000, &err, true).valid());
    CHECK(err.find("private or reserved") != std::string::npos);
    CHECK(!net::connect_tcp("localhost", receiver.port(), 1000, &err, true).valid());
    CHECK(net::connect_tcp("127.0.0.1", receiver.port(), 1000, &err, false).valid());

    Config config = testing::test_config();
    config.set("webhooks.allow_private_networks", "false");
    testing::TestApp api(config);
    const std::string admin = testing::address("hooks");
    api.signup("Hooks", admin, "Hooks2026xxx");
    const std::string token = api.login(admin, "Hooks2026xxx");
    auto create = [&](const std::string& url, const json::Value& headers = json::Value::object()) {
        json::Value hook = json::Value::object();
        hook.set("name", "h");
        hook.set("url", url);
        hook.set("headers", headers);
        return api.post("/services/data/v1/webhooks", hook, token);
    };
    for (const std::string& url : {"http://127.0.0.1:" + port + "/", std::string("http://169.254.169.254/latest/"),
                                   std::string("http://localhost/"), std::string("http://api.localhost/"),
                                   std::string("http://[::1]/"), std::string("http://[::ffff:10.0.0.1]/"),
                                   std::string("http://10.0.0.5:8080/"), std::string("http://example.test/a b")}) {
        auto r = create(url);
        if (r.status != 400) testing::record_failure(__FILE__, __LINE__, "accepted " + url);
    }
    json::Value injected = json::Value::object();
    injected.set("X-Team", "crm\r\nX-Injected: 1");
    CHECK_EQ(create("http://example.test/", injected).status, 400);
    json::Value bad_name = json::Value::object();
    bad_name.set("X Bad", "1");
    CHECK_EQ(create("http://example.test/", bad_name).status, 400);
    CHECK_EQ(create("http://example.test/hook").status, 201);

    // A name that resolves to loopback passes registration but not delivery.
    auto sneaky = create("http://127.1:" + port + "/hook");
    REQUIRE_EQ(sneaky.status, 201);
    REQUIRE_EQ(api.post("/services/data/v1/webhooks/" + sneaky.json.get_string("id") + "/test", json::Value::object(),
                        token)
                   .status,
               202);
    REQUIRE(wait_for([&] {
        return api.get("/services/data/v1/webhooks/deliveries", token).json.at("records").size() >= 1;
    }));
    const json::Value delivery = api.get("/services/data/v1/webhooks/deliveries", token).json.at("records")[0];
    CHECK_EQ(delivery.get_int("status"), int64_t{0});
    CHECK(!delivery.get_string("error").empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(hits.load(), 0);
    receiver.stop();
}

TEST(api_webhooks, pending_retries_do_not_block_the_service) {
    // A failed delivery waits in the queue for its retry. That used to leave
    // the worker spinning with the service's lock held, blocking the API
    // below -- and record saves that queue webhooks -- until retries ran out.
    Fixture f;
    json::Value hook = json::Value::object();
    hook.set("name", "Down");
    hook.set("url", "http://127.0.0.1:1/");  // nothing listens on port 1
    auto created = f.api.post("/services/data/v1/webhooks", hook, f.admin_token);
    REQUIRE_EQ(created.status, 201);
    const std::string test_url = "/services/data/v1/webhooks/" + created.json.get_string("id") + "/test";
    REQUIRE_EQ(f.api.post(test_url, json::Value::object(), f.admin_token).status, 202);
    REQUIRE(wait_for([&] {
        return f.api.get("/services/data/v1/webhooks/deliveries", f.admin_token).json.at("records").size() >= 1;
    }));

    json::Value rule = json::Value::object();
    rule.set("name", "Notify");
    rule.set("object", "Account");
    rule.set("criteria", "true");
    json::Value action = json::Value::object();
    action.set("type", "Webhook");
    action.set("webhookId", created.json.get_string("id"));
    json::Value actions = json::Value::array();
    actions.push_back(action);
    rule.set("actions", actions);
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/workflowRules", rule, f.admin_token).status, 201);

    for (int i = 0; i < 3; ++i) {
        const auto started = std::chrono::steady_clock::now();
        CHECK_EQ(f.api.get("/services/data/v1/webhooks/deliveries", f.admin_token).status, 200);
        CHECK_EQ(f.api.post(test_url, json::Value::object(), f.admin_token).status, 202);
        f.api.create(f.admin_token, "Account", f.obj({{"Name", "Hooked " + std::to_string(i)}}));
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(500));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
}

TEST(api_admin, platform_key_required) {
    Config config = testing::test_config();
    config.set("platform.admin_key_sha256", crypto::to_hex(crypto::sha256("platform-operator-key-for-tests")));
    testing::TestApp api(config);
    const std::string admin = testing::address("root", "tenant");
    const std::string org_id = api.signup("Tenant", admin, "Tenant2026x");
    const std::string token = api.login(admin, "Tenant2026x");

    CHECK_EQ(api.get("/services/admin/v1/orgs", "").status, 403);
    CHECK_EQ(api.get("/services/admin/v1/orgs", token).status, 403);
    auto listed = api.call("GET", "/services/admin/v1/orgs", {}, {}, {{"X-Platform-Admin-Key", "platform-operator-key-for-tests"}});
    REQUIRE_EQ(listed.status, 200);
    CHECK_EQ(listed.json.at("records").size(), size_t{1});
    CHECK_EQ(listed.json.at("records")[0].get_string("id"), org_id);
    // Creating an org whose admin username is taken is a conflict.
    auto dup_org = api.call("POST", "/services/admin/v1/orgs",
                            R"({"name":"Copy","adminUsername":")" + admin + R"(","adminPassword":"Copycat2026x"})", {},
                            {{"X-Platform-Admin-Key", "platform-operator-key-for-tests"}});
    CHECK_EQ(dup_org.status, 409);
    CHECK_EQ(error_code(dup_org), std::string("DUPLICATE_USERNAME"));

    // Disabling an org locks its users out.
    auto disabled = api.call("PATCH", "/services/admin/v1/orgs/" + org_id, R"({"active": false})", {},
                             {{"X-Platform-Admin-Key", "platform-operator-key-for-tests"}});
    CHECK_EQ(disabled.status, 200);
    CHECK_EQ(api.get("/services/data/v1/sobjects", token).status, 401);
    CHECK_EQ(form_login(api, admin, "Tenant2026x").status, 400);
    api.call("PATCH", "/services/admin/v1/orgs/" + org_id, R"({"active": true})", {},
             {{"X-Platform-Admin-Key", "platform-operator-key-for-tests"}});
    CHECK_EQ(api.get("/services/data/v1/sobjects", token).status, 200);

    // Org admins can use support tooling for their own org.
    auto users = api.get("/services/admin/v1/orgs/" + org_id + "/users", token);
    REQUIRE_EQ(users.status, 200);
    CHECK_EQ(users.json.at("records").size(), size_t{1});
}

TEST(api_tooling, describe_reflects_caller_and_schema) {
    Fixture f;
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/objects/Account/fields",
                          json::parse(R"({"name":"Secret__c","type":"string","length":40})"), f.admin_token)
                   .status,
               201);
    auto profile = f.api.post("/services/data/v1/tooling/profiles",
                              f.obj({{"name", "Limited"}, {"cloneFrom", "Standard User"}}), f.admin_token);
    REQUIRE_EQ(profile.status, 201);
    const std::string profile_url = "/services/data/v1/tooling/profiles/" + profile.json.get_string("id");
    REQUIRE_EQ(f.api.patch(profile_url, json::parse(R"({"fieldPermissions": {"Account.Secret__c": {"read": false}},
                                                       "objectPermissions": {"Case": {"read": false}}})"),
                           f.admin_token)
                   .status,
               200);
    const std::string user = testing::address("limited");
    f.api.create_user(f.admin_token, user, "Limited", "Limited", "Limited2026x");
    const std::string token = f.api.login(user, "Limited2026x");
    auto has_field = [](const testing::TestApp::Resp& r, const std::string& name) {
        for (const json::Value& fld : r.json.at("fields").as_array()) {
            if (fld.get_string("name") == name) return true;
        }
        return false;
    };
    const std::string account = "/services/data/v1/sobjects/Account/describe";
    const std::string cases = "/services/data/v1/sobjects/Case/describe";

    // The admin's describes are cached first; the limited user must not get them.
    REQUIRE(has_field(f.api.get(account, f.admin_token), "Secret__c"));
    REQUIRE_EQ(f.api.get(cases, f.admin_token).status, 200);
    auto limited = f.api.get(account, token);
    REQUIRE_EQ(limited.status, 200);
    CHECK(!has_field(limited, "Secret__c"));
    CHECK_EQ(f.api.get(cases, token).status, 403);
    // ...and the limited view doesn't leak back to the admin.
    CHECK(has_field(f.api.get(account, f.admin_token), "Secret__c"));

    // Schema changes show up.
    REQUIRE_EQ(f.api.post("/services/data/v1/tooling/objects/Account/fields",
                          json::parse(R"({"name":"Added__c","type":"string","length":10})"), f.admin_token)
                   .status,
               201);
    CHECK(has_field(f.api.get(account, f.admin_token), "Added__c"));
    CHECK(has_field(f.api.get(account, token), "Added__c"));
    // So do permission changes.
    REQUIRE_EQ(f.api.patch(profile_url, json::parse(R"({"fieldPermissions": {"Account.Secret__c": {"read": true}}})"),
                           f.admin_token)
                   .status,
               200);
    CHECK(has_field(f.api.get(account, f.api.login(user, "Limited2026x")), "Secret__c"));
}

TEST(api_tooling, profiles_roles_and_settings) {
    Fixture f;
    auto profiles = f.api.get("/services/data/v1/tooling/profiles", f.admin_token);
    REQUIRE_EQ(profiles.status, 200);
    CHECK_EQ(profiles.json.at("records").size(), size_t{5});
    auto cloned = f.api.post("/services/data/v1/tooling/profiles", f.obj({{"name", "Contractor"}, {"cloneFrom", "Read Only"}}),
                             f.admin_token);
    REQUIRE_EQ(cloned.status, 201);
    const std::string pid = cloned.json.get_string("id");
    auto patched = f.api.patch("/services/data/v1/tooling/profiles/" + pid,
                               json::parse(R"({"objectPermissions": {"Case": {"read": true, "create": true}}})"),
                               f.admin_token);
    REQUIRE_EQ(patched.status, 200);
    CHECK_EQ(patched.json.at("objectPermissions").at("Case").get_bool("create"), true);
    CHECK_EQ(patched.json.at("objectPermissions").at("Account").get_bool("read"), true);
    CHECK_EQ(f.api.patch("/services/data/v1/tooling/profiles/00e000000000001AAA",
                         json::parse(R"({"systemPermissions": {"ModifyAllData": false}})"), f.admin_token)
                 .status,
             400);

    auto role = f.api.post("/services/data/v1/tooling/roles", f.obj({{"name", "East"}}), f.admin_token);
    REQUIRE_EQ(role.status, 201);
    const std::string rid = role.json.get_string("id");
    CHECK_EQ(f.api.post("/services/data/v1/tooling/roles", f.obj({{"name", "Bad"}, {"parentRoleId", "00E000000000999AAA"}}),
                        f.admin_token)
                 .status,
             400);
    CHECK_EQ(f.api.patch("/services/data/v1/tooling/roles/" + rid, f.obj({{"parentRoleId", rid}}), f.admin_token).status, 400);
    CHECK_EQ(f.api.del("/services/data/v1/tooling/roles/" + rid, f.admin_token).status, 204);

    auto settings = f.api.patch("/services/data/v1/tooling/settings", f.obj({{"timezone", "Asia/Tokyo"}}), f.admin_token);
    REQUIRE_EQ(settings.status, 200);
    CHECK_EQ(settings.json.get_string("timezone"), std::string("Asia/Tokyo"));
    CHECK_EQ(f.api.patch("/services/data/v1/tooling/settings", f.obj({{"timezone", "Moon/Base"}}), f.admin_token).status, 400);
    CHECK_EQ(f.api.patch("/services/data/v1/tooling/settings", f.obj({{"currencyRates", f.obj({{"EUR", -1}})}}), f.admin_token)
                 .status,
             400);

    // Standard users can't change setup.
    const std::string user = testing::address("std");
    f.api.create_user(f.admin_token, user, "Std", "Standard User", "Standard123");
    const std::string token = f.api.login(user, "Standard123");
    CHECK_EQ(f.api.post("/services/data/v1/tooling/objects", f.obj({{"name", "Nope__c"}}), token).status, 403);
    CHECK_EQ(f.api.get("/services/data/v1/tooling/settings", token).status, 403);
    CHECK_EQ(f.api.get("/services/data/v1/webhooks", token).status, 403);
}
