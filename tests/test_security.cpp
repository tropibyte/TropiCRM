// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Multi-factor authentication, queues as record owners, and TQL semi-joins.

#include "harness.hpp"
#include "auth/totp.hpp"
#include "util/crypto.hpp"
#include "util/time.hpp"
#include "util/url.hpp"

using namespace tcrm;
using testing::Fixture;

namespace {

const std::string kBase = "/services/data/v1";

testing::TestApp::Resp token_call(Fixture& f, const std::string& form) {
    return f.api.call("POST", "/services/oauth2/token", form, {},
                      {{"Content-Type", "application/x-www-form-urlencoded"}});
}

std::string password_form(const std::string& user, const std::string& extra = {}) {
    return "grant_type=password&username=" + url::percent_encode(user) + "&password=" +
           url::percent_encode(Fixture::kPassword) + extra;
}

/// The code an authenticator app shows `steps_ahead` steps from now.
std::string code_for(const std::string& secret_base32, int64_t steps_ahead = 0) {
    std::string secret;
    crypto::base32_decode(secret_base32, &secret);
    return auth::totp_code(secret, timeutil::now_ms() / auth::kTotpStepMs + steps_ahead);
}

/// Enrolls `token`'s user; returns the secret, and the recovery codes in
/// `recovery`.
std::string enroll(Fixture& f, const std::string& token, std::vector<std::string>* recovery = nullptr) {
    auto e = f.api.call("POST", "/services/auth/mfa/enroll", "{}", token);
    REQUIRE_EQ(e.status, 200);
    const std::string secret = e.json.get_string("secret");
    CHECK(e.json.get_string("otpauthUrl").find("secret=" + secret) != std::string::npos);
    auto v = f.api.call("POST", "/services/auth/mfa/verify", R"({"code":")" + code_for(secret) + R"("})", token);
    REQUIRE_EQ(v.status, 200);
    REQUIRE_EQ(v.json.at("recoveryCodes").size(), size_t{10});
    if (recovery) {
        recovery->clear();
        for (const json::Value& c : v.json.at("recoveryCodes").as_array()) recovery->push_back(c.as_string());
    }
    return secret;
}

int64_t count(Fixture& f, const std::string& tql, const std::string& token) {
    auto r = f.api.query(tql, token);
    if (r.status != 200) testing::record_failure(__FILE__, __LINE__, tql + ": " + r.body);
    return r.json.get_int("totalSize");
}

std::string error_code(const testing::TestApp::Resp& r) {
    if (r.json.is_array() && !r.json.empty()) return r.json[0].get_string("errorCode");
    return r.json.get_string("error");
}

}  // namespace

// ---- multi-factor authentication -----------------------------------------

TEST(mfa, totp_and_hash_vectors) {
    // RFC 3174 / 2202 / 6238 test vectors.
    CHECK_EQ(crypto::to_hex(crypto::sha1("abc")), "a9993e364706816aba3e25717850c26c9cd0d89d");
    CHECK_EQ(crypto::to_hex(crypto::sha1("")), "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    CHECK_EQ(crypto::to_hex(crypto::sha1(std::string(1000, 'a'))), "291e9a6c66994949b57ba5e650361e98fc36b1ba");
    CHECK_EQ(crypto::to_hex(crypto::hmac_sha1(std::string(20, '\x0b'), "Hi There")),
             "b617318655057264e28bc0b6fb378c8ef146be00");
    const std::string secret = "12345678901234567890";
    CHECK_EQ(auth::totp_code(secret, 59 / 30), "287082");
    CHECK_EQ(auth::totp_code(secret, 1111111109 / 30), "081804");
    CHECK_EQ(auth::totp_code(secret, 1234567890 / 30), "005924");
    CHECK_EQ(auth::totp_code(secret, 2000000000 / 30), "279037");
    CHECK_EQ(auth::totp_match(secret, "081804", 1111111109000), int64_t{1111111109 / 30});
    CHECK_EQ(auth::totp_match(secret, "081 804", 1111111109000 + 30000), int64_t{1111111109 / 30});  // one step late
    CHECK_EQ(auth::totp_match(secret, "081804", 1111111109000 + 90000), int64_t{-1});            // too late
    CHECK_EQ(auth::totp_match(secret, "08180x", 1111111109000), int64_t{-1});
    CHECK_EQ(crypto::base32_encode("foobar"), "MZXW6YTBOI");
    std::string back;
    REQUIRE(crypto::base32_decode("mzxw 6ytb oi==", &back));
    CHECK_EQ(back, "foobar");
    CHECK(!crypto::base32_decode("MZXW1", &back));
}

TEST(mfa, enrolled_users_sign_in_with_a_second_factor) {
    Fixture f;
    std::vector<std::string> recovery;
    const std::string secret = enroll(f, f.admin_token, &recovery);
    CHECK(f.api.get("/services/auth/mfa", f.admin_token).json.get_bool("mfaEnabled"));
    // The secret never comes back out.
    const auto me = f.api.get(kBase + "/users", f.admin_token);
    CHECK(me.body.find(secret) == std::string::npos);
    CHECK(me.body.find("mfaSecret") == std::string::npos);
    CHECK(me.body.find("\"mfaEnabled\":true") != std::string::npos);

    // Password alone: a step-up token, no session.
    auto first = token_call(f, password_form(f.admin_user));
    REQUIRE_EQ(first.status, 401);
    CHECK_EQ(first.json.get_string("error"), "mfa_required");
    CHECK(!first.json.contains("access_token"));
    CHECK(first.headers.get("Set-Cookie").empty());
    const std::string mfa_token = first.json.get_string("mfa_token");
    // It isn't a session.
    CHECK_EQ(f.api.get(kBase + "/sobjects", mfa_token).status, 401);
    // A wrong code fails; the right one (not the one used to enroll) works once.
    CHECK_EQ(token_call(f, "grant_type=mfa&mfa_token=" + mfa_token + "&mfa_code=000000").status, 400);
    const std::string next = code_for(secret, 1);
    auto ok = token_call(f, "grant_type=mfa&mfa_token=" + mfa_token + "&mfa_code=" + next);
    REQUIRE_EQ(ok.status, 200);
    CHECK_EQ(f.api.get(kBase + "/sobjects", ok.json.get_string("access_token")).status, 200);
    CHECK_EQ(token_call(f, "grant_type=mfa&mfa_token=" + mfa_token + "&mfa_code=" + next).status, 400);
    // A code can't be replayed, even in a new login.
    CHECK_EQ(token_call(f, password_form(f.admin_user, "&mfa_code=" + next)).status, 400);
    // A recovery code works once, in one step with the password.
    auto rec = token_call(f, password_form(f.admin_user, "&mfa_code=" + url::percent_encode(recovery[0])));
    REQUIRE_EQ(rec.status, 200);
    CHECK_EQ(token_call(f, password_form(f.admin_user, "&mfa_code=" + url::percent_encode(recovery[0]))).status, 400);
    CHECK_EQ(f.api.get("/services/auth/mfa", f.admin_token).json.get_int("recoveryCodesLeft"), int64_t{9});
    // Enrolling again needs MFA off first.
    CHECK_EQ(f.api.call("POST", "/services/auth/mfa/enroll", "{}", f.admin_token).status, 409);
    // API keys are machine credentials and aren't asked for a code.
    auto key = f.api.post(kBase + "/users/me/apikeys", f.obj({{"label", "ci"}}), f.admin_token);
    REQUIRE_EQ(key.status, 201);
    CHECK_EQ(f.api.call("GET", kBase + "/sobjects", {}, {}, {{"Authorization", "ApiKey " + key.json.get_string("key")}})
                 .status,
             200);
    // Turning it off takes a current code (or a recovery code).
    CHECK_EQ(f.api.call("POST", "/services/auth/mfa/disable", R"({"code":"123456"})", f.admin_token).status, 400);
    CHECK_EQ(f.api.call("POST", "/services/auth/mfa/disable", R"({"code":")" + recovery[1] + R"("})", f.admin_token)
                 .status,
             204);
    CHECK_EQ(token_call(f, password_form(f.admin_user)).status, 200);
}

TEST(mfa, wrong_codes_lock_the_account) {
    Fixture f;
    const std::string secret = enroll(f, f.admin_token);
    for (int i = 0; i < 5; ++i) {
        const std::string t = token_call(f, password_form(f.admin_user)).json.get_string("mfa_token");
        CHECK_EQ(token_call(f, "grant_type=mfa&mfa_token=" + t + "&mfa_code=111111").status, 400);
    }
    // Locked: even both factors fail now.
    auto locked = token_call(f, password_form(f.admin_user, "&mfa_code=" + code_for(secret, 1)));
    CHECK_EQ(locked.status, 400);
    CHECK(locked.body.find("locked") != std::string::npos);
}

TEST(mfa, an_org_can_require_it) {
    Fixture f;
    const std::string rep_id =
        f.api.create_user(f.admin_token, testing::address("rep"), "Rep", "Standard User", Fixture::kPassword);
    REQUIRE_EQ(f.api.patch(kBase + "/tooling/settings", f.obj({{"requireMfa", true}}), f.admin_token).status, 200);

    auto login = token_call(f, password_form(testing::address("rep")));
    REQUIRE_EQ(login.status, 401);
    CHECK_EQ(login.json.get_string("error"), "mfa_enrollment_required");
    const std::string enrollment = login.json.get_string("enrollment_token");
    // Only good for enrolling.
    CHECK_EQ(f.api.get(kBase + "/sobjects", enrollment).status, 401);
    CHECK_EQ(f.api.get(kBase + "/users/me/apikeys", enrollment).status, 401);
    auto e = f.api.call("POST", "/services/auth/mfa/enroll", "{}", enrollment);
    REQUIRE_EQ(e.status, 200);
    const std::string secret = e.json.get_string("secret");
    CHECK_EQ(f.api.call("POST", "/services/auth/mfa/verify", R"({"code":"000000"})", enrollment).status, 400);
    auto v = f.api.call("POST", "/services/auth/mfa/verify", R"({"code":")" + code_for(secret) + R"("})", enrollment);
    REQUIRE_EQ(v.status, 200);
    // Verifying finishes the sign-in.
    const std::string session = v.json.get_string("access_token");
    REQUIRE(!session.empty());
    CHECK_EQ(v.json.at("recoveryCodes").size(), size_t{10});
    CHECK_EQ(f.api.get(kBase + "/sobjects", session).status, 200);
    // The enrollment token is spent.
    CHECK_EQ(f.api.call("POST", "/services/auth/mfa/enroll", "{}", enrollment).status, 401);
    // It can't be turned off while the org requires it.
    CHECK_EQ(f.api.call("POST", "/services/auth/mfa/disable", R"({"code":")" + code_for(secret, 1) + R"("})", session)
                 .status,
             400);
    // A standard user can't reset anyone's.
    CHECK_EQ(f.api.call("POST", kBase + "/users/" + rep_id + "/mfa/reset", "{}", session).status, 403);
    // An administrator resets it (lost phone): sessions end, enrollment again.
    // (The admin's own session predates the requirement and still works.)
    CHECK_EQ(f.api.call("POST", kBase + "/users/" + rep_id + "/mfa/reset", "{}", f.admin_token).status, 204);
    CHECK_EQ(f.api.get(kBase + "/sobjects", session).status, 401);
    CHECK_EQ(token_call(f, password_form(testing::address("rep"))).json.get_string("error"), "mfa_enrollment_required");
}

// ---- queues ------------------------------------------------------------------

TEST(queues, records_owned_by_a_queue_are_its_members_to_take) {
    Fixture f;
    const std::string a_id = f.api.create_user(f.admin_token, testing::address("ana"), "Ana", "Standard User", Fixture::kPassword);
    const std::string b_id = f.api.create_user(f.admin_token, testing::address("ben"), "Ben", "Standard User", Fixture::kPassword);
    f.api.create_user(f.admin_token, testing::address("cy"), "Cy", "Standard User", Fixture::kPassword);
    const std::string ana = f.api.login(testing::address("ana"), Fixture::kPassword);
    const std::string ben = f.api.login(testing::address("ben"), Fixture::kPassword);
    const std::string cy = f.api.login(testing::address("cy"), Fixture::kPassword);

    json::Value q = json::parse(R"({"name":"Tier 1 Support","objects":["Case"],"memberIds":[")" + a_id + R"(",")" + b_id + R"("]})");
    auto created = f.api.post(kBase + "/tooling/queues", q, f.admin_token);
    REQUIRE_EQ(created.status, 201);
    const std::string queue = created.json.get_string("id");
    CHECK(queue.rfind("00G", 0) == 0);
    CHECK_EQ(f.api.post(kBase + "/tooling/queues", q, f.admin_token).status, 400);  // same name
    CHECK_EQ(f.api.post(kBase + "/tooling/queues", json::parse(R"({"name":"Accts","objects":["Account"]})"), f.admin_token)
                 .status,
             400);
    CHECK_EQ(f.api.post(kBase + "/tooling/queues", json::parse(R"({"name":"X","objects":["Case"]})"), ana).status, 403);

    const std::string kase = f.api.create(f.admin_token, "Case", f.obj({{"Subject", "Printer"}, {"OwnerId", queue}}));
    // Members were told.
    int told = 0;
    for (const auto& m : f.api.app.outbox().recent(f.org_id, 10)) told += m.subject.find("is in queue Tier 1 Support") != std::string::npos;
    CHECK_EQ(told, 2);
    // Members see and can work it; others can't see it (cases are private).
    CHECK_EQ(f.api.get(kBase + "/sobjects/Case/" + kase, ana).status, 200);
    CHECK_EQ(f.api.patch(kBase + "/sobjects/Case/" + kase, f.obj({{"Priority", "High"}}), ben).status, 204);
    CHECK_EQ(f.api.get(kBase + "/sobjects/Case/" + kase, cy).status, 404);
    CHECK_EQ(count(f, "SELECT Id FROM Case WHERE OwnerId = '" + queue + "'", ana), int64_t{1});
    // A queue can only own what it's for.
    CHECK_EQ(f.api.post(kBase + "/sobjects/Account", f.obj({{"Name", "Q"}, {"OwnerId", queue}}), f.admin_token).status,
             400);

    // Ana takes it; then it's hers alone.
    json::Value take = json::Value::object();
    json::Value ids = json::Value::array();
    ids.push_back(json::Value(kase));
    take.set("recordIds", ids);
    CHECK_EQ(f.api.post(kBase + "/actions/queues/" + queue + "/accept", take, cy).status, 403);
    auto accepted = f.api.post(kBase + "/actions/queues/" + queue + "/accept", take, ana);
    REQUIRE_EQ(accepted.status, 200);
    auto c = f.api.get(kBase + "/sobjects/Case/" + kase, ana);
    CHECK_EQ(c.json.get_string("OwnerId"), a_id);
    auto late = f.api.post(kBase + "/actions/queues/" + queue + "/accept", take, ben);
    CHECK_EQ(late.status, 400);
    CHECK_EQ(error_code(late), "NOT_IN_QUEUE");
    CHECK_EQ(f.api.get(kBase + "/sobjects/Case/" + kase, ben).status, 404);

    // A queue that owns records can't be deleted.
    const std::string second = f.api.create(f.admin_token, "Case", f.obj({{"Subject", "Fax"}, {"OwnerId", queue}}));
    CHECK_EQ(f.api.del(kBase + "/tooling/queues/" + queue, f.admin_token).status, 400);
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Case/" + second, f.obj({{"OwnerId", b_id}}), ben).status, 204);
    REQUIRE_EQ(f.api.del(kBase + "/sobjects/Case/" + second, f.admin_token).status, 204);
    // (It's in the recycle bin, owned by Ben now: nothing holds the queue.)
    CHECK_EQ(f.api.del(kBase + "/tooling/queues/" + queue, f.admin_token).status, 204);
}

TEST(queues, assignment_rules_workflows_and_managers) {
    Fixture f;
    auto role = [&](const std::string& name, const std::string& parent) {
        auto r = f.api.post(kBase + "/tooling/roles", f.obj({{"name", name}, {"parentRoleId", parent}}), f.admin_token);
        return r.json.get_string("id");
    };
    const std::string lead_role = role("Support Lead", "");
    const std::string agent_role = role("Agent", lead_role);
    const std::string agent = f.api.create_user(f.admin_token, testing::address("agent"), "Agent", "Standard User",
                                                Fixture::kPassword, agent_role);
    f.api.create_user(f.admin_token, testing::address("boss"), "Boss", "Standard User", Fixture::kPassword, lead_role);
    const std::string boss = f.api.login(testing::address("boss"), Fixture::kPassword);
    auto created = f.api.post(kBase + "/tooling/queues",
                              json::parse(R"({"name":"Inbound","objects":["Case","Lead"],"memberIds":[")" + agent + R"("]})"),
                              f.admin_token);
    const std::string queue = created.json.get_string("id");
    // New cases go to the queue.
    json::Value rule = json::parse(R"({"name":"All cases","object":"Case","criteria":"true","userIds":[")" + queue + R"("]})");
    REQUIRE_EQ(f.api.post(kBase + "/tooling/assignmentRules", rule, f.admin_token).status, 201);
    json::Value bad = json::parse(R"({"name":"Accts","object":"Lead","criteria":"true","userIds":["00G000000000999AAA"]})");
    CHECK_EQ(f.api.post(kBase + "/tooling/assignmentRules", bad, f.admin_token).status, 400);
    // Alerts to the owner reach the queue's members; a task "for the owner"
    // goes to whoever saved the record (a queue can't own a task).
    json::Value wf = json::parse(R"({"name":"New case","object":"Case","criteria":"true","onUpdate":false,
        "actions":[{"type":"EmailAlert","recipient":"owner","subject":"Case alert"},{"type":"CreateTask","subject":"Triage"}]})");
    REQUIRE_EQ(f.api.post(kBase + "/tooling/workflowRules", wf, f.admin_token).status, 201);
    const std::string kase = f.api.create(f.admin_token, "Case", f.obj({{"Subject", "Help"}}));
    auto c = f.api.get(kBase + "/sobjects/Case/" + kase, f.admin_token);
    CHECK_EQ(c.json.get_string("OwnerId"), queue);
    bool alerted = false;
    for (const auto& m : f.api.app.outbox().recent(f.org_id, 10)) alerted = alerted || (m.to_user_id == agent && m.subject == "Case alert");
    CHECK(alerted);
    CHECK_EQ(count(f, "SELECT Id FROM Task WHERE Subject = 'Triage'", f.admin_token), int64_t{1});
    // The agent's manager sees what the agent's queue holds.
    CHECK_EQ(f.api.get(kBase + "/sobjects/Case/" + kase, boss).status, 200);
    // A queued lead converts to the converting user's records.
    const std::string lead = f.api.create(f.admin_token, "Lead",
                                          f.obj({{"LastName", "Queued"}, {"Company", "QCo"}, {"OwnerId", queue}}));
    auto conv = f.api.post(kBase + "/actions/convertLead", f.obj({{"leadId", lead}, {"doNotCreateOpportunity", true}}),
                           f.admin_token);
    CHECK_EQ(conv.status, 200);
}

// ---- semi-joins ----------------------------------------------------------------

TEST(semi_joins, in_and_not_in_subqueries) {
    Fixture f;
    const std::string a = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Won Co"}, {"Industry", "Energy"}}));
    const std::string b = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Open Co"}}));
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "Idle Co"}}));
    f.api.create(f.admin_token, "Opportunity", f.obj({{"Name", "W"}, {"StageName", "Closed Won"}, {"CloseDate", "2026-12-01"}, {"AccountId", a}}));
    f.api.create(f.admin_token, "Opportunity", f.obj({{"Name", "O"}, {"StageName", "Prospecting"}, {"CloseDate", "2026-12-01"}, {"AccountId", b}}));
    f.api.create(f.admin_token, "Contact", f.obj({{"LastName", "Energetic"}, {"AccountId", a}}));
    f.api.create(f.admin_token, "Contact", f.obj({{"LastName", "Other"}, {"AccountId", b}}));

    auto won = f.api.query("SELECT Name FROM Account WHERE Id IN (SELECT AccountId FROM Opportunity WHERE IsWon = true)",
                           f.admin_token);
    REQUIRE_EQ(won.status, 200);
    REQUIRE_EQ(won.json.get_int("totalSize"), int64_t{1});
    CHECK_EQ(won.json.at("records")[0].get_string("Name"), "Won Co");
    CHECK_EQ(count(f, "SELECT Id FROM Account WHERE Id NOT IN (SELECT AccountId FROM Opportunity)", f.admin_token),
             int64_t{1});
    CHECK_EQ(count(f, "SELECT Id FROM Account WHERE Id NOT IN (SELECT AccountId FROM Opportunity WHERE IsWon = true)",
                   f.admin_token),
             int64_t{2});
    CHECK_EQ(count(f, "SELECT Id FROM Contact WHERE AccountId IN (SELECT Id FROM Account WHERE Industry = 'Energy')",
                   f.admin_token),
             int64_t{1});
    // Combined with other conditions.
    CHECK_EQ(count(f, "SELECT Id FROM Account WHERE Name = 'Idle Co' OR Id IN (SELECT AccountId FROM Opportunity)",
                   f.admin_token),
             int64_t{3});
    CHECK_EQ(count(f, "SELECT Id FROM Account WHERE Name LIKE '%Co' AND Id IN (SELECT AccountId FROM Contact WHERE LastName = 'Other')",
                   f.admin_token),
             int64_t{1});
    // With aggregates outside.
    auto agg = f.api.query("SELECT COUNT() FROM Account WHERE Id IN (SELECT AccountId FROM Contact)", f.admin_token);
    CHECK_EQ(agg.json.get_int("totalSize"), int64_t{2});

    for (const char* bad : {
             "SELECT Id FROM Account WHERE Id IN (SELECT AccountId, Name FROM Opportunity)",
             "SELECT Id FROM Account WHERE Id IN (SELECT Name FROM Opportunity)",
             "SELECT Id FROM Account WHERE Name IN (SELECT AccountId FROM Opportunity)",
             "SELECT Id FROM Account WHERE Id IN (SELECT AccountId FROM Opportunity ORDER BY Name)",
             "SELECT Id FROM Account WHERE Id IN (SELECT AccountId FROM Opportunity LIMIT 5)",
             "SELECT Id FROM Account WHERE Id IN (SELECT AccountId FROM Nope__c)",
             "SELECT Id FROM Account WHERE Id IN (SELECT AccountId FROM Contact WHERE Id IN (SELECT ContactId FROM Case))",
             "SELECT Id FROM Account WHERE Id IN (SELECT AccountId FROM Opportunity",
         }) {
        auto r = f.api.query(bad, f.admin_token);
        if (r.status != 400) testing::record_failure(__FILE__, __LINE__, std::string("accepted: ") + bad + " -> " + r.body);
    }
}

TEST(semi_joins, the_subquery_sees_only_what_the_user_can) {
    Fixture f;
    f.api.create_user(f.admin_token, testing::address("rep"), "Rep", "Standard User", Fixture::kPassword);
    const std::string rep = f.api.login(testing::address("rep"), Fixture::kPassword);
    const std::string mine = f.api.create(rep, "Account", f.obj({{"Name", "Rep Co"}}));
    // The admin's private opportunity on the rep's account.
    f.api.create(f.admin_token, "Opportunity",
                 f.obj({{"Name", "Secret"}, {"StageName", "Prospecting"}, {"CloseDate", "2026-12-01"}, {"AccountId", mine}}));
    const std::string tql = "SELECT Id FROM Account WHERE Id IN (SELECT AccountId FROM Opportunity)";
    CHECK_EQ(count(f, tql, f.admin_token), int64_t{1});
    // The rep can't see the opportunity, so it can't tell them it exists.
    CHECK_EQ(count(f, tql, rep), int64_t{0});
    // Nor read fields through a subquery that field-level security hides.
    REQUIRE_EQ(f.api.post(kBase + "/tooling/objects/Opportunity/fields",
                          json::parse(R"({"name":"Partner__c","label":"Partner","type":"lookup","referenceTo":"Account",
                                          "relationshipName":"Partner","fieldPermissions":{"Standard User":{"read":false}}})"),
                          f.admin_token)
                   .status,
               201);
    auto hidden = f.api.query("SELECT Id FROM Account WHERE Id IN (SELECT Partner__c FROM Opportunity)", rep);
    CHECK_EQ(hidden.status, 400);
}
