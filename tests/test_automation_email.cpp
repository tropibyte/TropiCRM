// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Time-based workflow actions, report subscriptions, SMTP delivery and
// Email-to-Case.

#include <atomic>
#include <mutex>
#include <thread>

#include "harness.hpp"
#include "engine/transaction.hpp"
#include "http/socket.hpp"
#include "services/email_to_case.hpp"
#include "services/report_subscriptions.hpp"
#include "services/smtp.hpp"
#include "util/crypto.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"

using namespace tcrm;
using testing::Fixture;

namespace {

const std::string kBase = "/services/data/v1";

json::Value get(Fixture& f, const std::string& object, const std::string& id) {
    auto r = f.api.get(kBase + "/sobjects/" + object + "/" + id, f.admin_token);
    if (r.status != 200) testing::record_failure(__FILE__, __LINE__, "get " + object + " failed: " + r.body);
    return r.json;
}

std::shared_ptr<engine::Org> org_of(Fixture& f) {
    return f.api.app.registry().find(f.org_id);
}

size_t queue_size(Fixture& f) {
    return f.api.get(kBase + "/tooling/workflowQueue", f.admin_token).json.at("records").size();
}

json::Value task_action(const std::string& subject) {
    json::Value a = json::Value::object();
    a.set("type", "CreateTask");
    a.set("subject", subject);
    json::Value arr = json::Value::array();
    arr.push_back(a);
    return arr;
}

json::Value rule_with_trigger(const std::string& criteria, int offset_days, const std::string& date_field,
                              const json::Value& actions) {
    json::Value rule = json::Value::object();
    rule.set("name", "Follow up");
    rule.set("object", "Opportunity");
    rule.set("criteria", criteria);
    rule.set("onUpdate", true);
    rule.set("onlyWhenNewlyTrue", true);
    rule.set("actions", json::Value::array());
    json::Value trigger = json::Value::object();
    trigger.set("offsetDays", offset_days);
    if (!date_field.empty()) trigger.set("dateField", date_field);
    trigger.set("actions", actions);
    json::Value triggers = json::Value::array();
    triggers.push_back(trigger);
    rule.set("timeTriggers", triggers);
    return rule;
}

std::string opportunity(Fixture& f, double amount, const std::string& close_date = "2026-12-31") {
    return f.api.create(f.admin_token, "Opportunity",
                        f.obj({{"Name", "Deal"}, {"StageName", "Prospecting"}, {"CloseDate", close_date},
                               {"Amount", amount}}));
}

int64_t tasks_with_subject(Fixture& f, const std::string& subject) {
    return f.api.query("SELECT Id FROM Task WHERE Subject = '" + subject + "'", f.admin_token).json.get_int("totalSize");
}

/// A minimal SMTP server: answers each command, records the dialogue and
/// the DATA, and can refuse RCPT with a given code.
class FakeSmtp {
public:
    explicit FakeSmtp(int rcpt_code = 250) : rcpt_code_(rcpt_code) {
        std::string err;
        listener_ = net::listen_tcp("127.0.0.1", 0, 8, &err, &port_);
        if (!listener_.valid()) throw std::runtime_error("listen failed: " + err);
        thread_ = std::thread([this] { serve(); });
    }
    ~FakeSmtp() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
    }
    int port() const { return port_; }
    int connections() const { return connections_.load(); }
    std::vector<std::string> commands() {
        std::lock_guard<std::mutex> lock(mu_);
        return commands_;
    }
    std::vector<std::string> messages() {
        std::lock_guard<std::mutex> lock(mu_);
        return messages_;
    }

private:
    void serve() {
        while (!stop_) {
            if (net::wait_readable(listener_, 50) <= 0) continue;
            std::string remote;
            net::Socket s = net::accept_connection(listener_, &remote);
            if (!s.valid()) continue;
            ++connections_;
            s.set_recv_timeout(2000);
            handle(s);
        }
    }
    bool read_line(net::Socket& s, std::string& buf, std::string* line) {
        for (;;) {
            const size_t nl = buf.find("\r\n");
            if (nl != std::string::npos) {
                *line = buf.substr(0, nl);
                buf.erase(0, nl + 2);
                return true;
            }
            char chunk[512];
            const long n = s.recv(chunk, sizeof chunk);
            if (n <= 0) return false;
            buf.append(chunk, static_cast<size_t>(n));
        }
    }
    void handle(net::Socket& s) {
        std::string buf;
        s.send_all("220 fake.example ESMTP\r\n");
        std::string line;
        while (read_line(s, buf, &line)) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                commands_.push_back(line);
            }
            const std::string cmd = str::to_upper(line.substr(0, 4));
            if (cmd == "EHLO") {
                s.send_all("250-fake.example\r\n250-AUTH PLAIN\r\n250 8BITMIME\r\n");
            } else if (cmd == "AUTH") {
                s.send_all("235 ok\r\n");
            } else if (cmd == "MAIL") {
                s.send_all("250 ok\r\n");
            } else if (cmd == "RCPT") {
                s.send_all(std::to_string(rcpt_code_) + (rcpt_code_ < 300 ? " ok\r\n" : " no thanks\r\n"));
            } else if (cmd == "DATA") {
                s.send_all("354 go ahead\r\n");
                std::string data;
                while (read_line(s, buf, &line) && line != ".") data += line + "\r\n";
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    messages_.push_back(data);
                }
                s.send_all("250 queued\r\n");
            } else if (cmd == "QUIT") {
                s.send_all("221 bye\r\n");
                return;
            } else {
                s.send_all("250 ok\r\n");
            }
        }
    }

    int rcpt_code_;
    net::Socket listener_;
    int port_ = 0;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<int> connections_{0};
    std::mutex mu_;
    std::vector<std::string> commands_;
    std::vector<std::string> messages_;
};

Config smtp_config(int port, int max_attempts = 3) {
    Config c = testing::test_config();
    c.set("email.smtp_host", "127.0.0.1");
    c.set("email.smtp_port", std::to_string(port));
    c.set("email.from_address", "crm@acme.example");
    c.set("email.reply_to", "support@acme.example");
    c.set("email.max_attempts", std::to_string(max_attempts));
    c.set("email.retry_base_ms", "20");
    c.set("email.timeout_ms", "2000");
    return c;
}

/// The decoded text body of a message the fake server received.
std::string body_of(const std::string& data) {
    const size_t blank = data.find("\r\n\r\n");
    std::string b64;
    for (char c : data.substr(blank + 4)) {
        if (c != '\r' && c != '\n') b64 += c;
    }
    std::string out;
    crypto::base64_decode(b64, &out);
    return out;
}

const services::OutgoingEmail* find_mail(const std::vector<services::OutgoingEmail>& mails, const std::string& to) {
    for (const auto& m : mails) {
        if (m.to_address == to) return &m;
    }
    return nullptr;
}

// ---- Email-to-Case helpers --------------------------------------------------

std::string enable_email_to_case(Fixture& f) {
    REQUIRE_EQ(f.api.patch(kBase + "/tooling/emailToCase", f.obj({{"enabled", true}}), f.admin_token).status, 200);
    auto t = f.api.post(kBase + "/tooling/emailToCase/token", json::Value::object(), f.admin_token);
    REQUIRE_EQ(t.status, 201);
    return t.json.get_string("token");
}

testing::TestApp::Resp post_email(Fixture& f, const std::string& token, const std::string& raw) {
    return f.api.call("POST", "/services/email2case?oid=" + f.org_id, raw, {},
                      {{"Content-Type", "message/rfc822"}, {"X-Email-Token", token}});
}

std::string simple_email(const std::string& message_id, const std::string& subject, const std::string& body,
                         const std::string& extra_headers = {}) {
    return "From: Jane Customer <jane@customer.example>\r\n"
           "To: support@acme.example\r\n"
           "Subject: " + subject + "\r\n"
           "Message-ID: " + message_id + "\r\n" + extra_headers +
           "Content-Type: text/plain; charset=utf-8\r\n"
           "\r\n" + body + "\r\n";
}

int64_t email_count(Fixture& f, const std::string& case_id) {
    return f.api.query("SELECT Id FROM EmailMessage WHERE ParentId = '" + case_id + "'", f.admin_token)
        .json.get_int("totalSize");
}

}  // namespace

// ---- time-based workflow ----------------------------------------------------

TEST(time_workflows, actions_run_after_their_offset) {
    Fixture f;
    auto created = f.api.post(kBase + "/tooling/workflowRules",
                              rule_with_trigger("Amount > 1000", 2, "", task_action("Check in on deal")), f.admin_token);
    REQUIRE_EQ(created.status, 201);
    REQUIRE_EQ(created.json.at("timeTriggers").size(), size_t{1});
    CHECK_EQ(created.json.at("timeTriggers")[0].get_int("offsetDays"), int64_t{2});

    opportunity(f, 50);  // doesn't match: nothing waits
    CHECK_EQ(queue_size(f), size_t{0});
    const std::string opp = opportunity(f, 5000);
    REQUIRE_EQ(queue_size(f), size_t{1});
    CHECK_EQ(f.api.get(kBase + "/tooling/workflowQueue", f.admin_token).json.at("records")[0].get_string("recordId"),
             opp);

    const int64_t now = timeutil::now_ms();
    CHECK_EQ(f.api.app.records().run_time_triggers(org_of(f), now), size_t{0});
    CHECK_EQ(tasks_with_subject(f, "Check in on deal"), int64_t{0});
    CHECK_EQ(f.api.app.records().run_time_triggers(org_of(f), now + 3 * timeutil::kMsPerDay), size_t{1});
    auto tasks = f.api.query("SELECT Id, WhatId FROM Task WHERE Subject = 'Check in on deal'", f.admin_token);
    REQUIRE_EQ(tasks.json.get_int("totalSize"), int64_t{1});
    CHECK_EQ(tasks.json.at("records")[0].get_string("WhatId"), opp);
    CHECK_EQ(queue_size(f), size_t{0});
    // Ran once: saving the record again doesn't queue it again.
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Opportunity/" + opp, f.obj({{"Name", "Deal 2"}}), f.admin_token).status,
               204);
    CHECK_EQ(queue_size(f), size_t{0});
}

TEST(time_workflows, waiting_actions_drop_when_criteria_stop_matching) {
    Fixture f;
    REQUIRE_EQ(f.api.post(kBase + "/tooling/workflowRules",
                          rule_with_trigger("Amount > 1000", 1, "", task_action("Never")), f.admin_token)
                   .status,
               201);
    const std::string opp = opportunity(f, 5000);
    REQUIRE_EQ(queue_size(f), size_t{1});
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Opportunity/" + opp, f.obj({{"Amount", 10}}), f.admin_token).status,
               204);
    CHECK_EQ(queue_size(f), size_t{0});
    f.api.app.records().run_time_triggers(org_of(f), timeutil::now_ms() + 5 * timeutil::kMsPerDay);
    CHECK_EQ(tasks_with_subject(f, "Never"), int64_t{0});

    // Matching again queues it again (onlyWhenNewlyTrue).
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Opportunity/" + opp, f.obj({{"Amount", 9000}}), f.admin_token).status,
               204);
    CHECK_EQ(queue_size(f), size_t{1});
    // An administrator can take one off the queue.
    const std::string qid =
        f.api.get(kBase + "/tooling/workflowQueue", f.admin_token).json.at("records")[0].get_string("id");
    CHECK_EQ(f.api.del(kBase + "/tooling/workflowQueue/" + qid, f.admin_token).status, 204);
    CHECK_EQ(queue_size(f), size_t{0});
    CHECK_EQ(f.api.del(kBase + "/tooling/workflowQueue/" + qid, f.admin_token).status, 404);

    // Deleting the rule drops what it had waiting.
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Opportunity/" + opp, f.obj({{"Amount", 1}}), f.admin_token).status, 204);
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Opportunity/" + opp, f.obj({{"Amount", 5000}}), f.admin_token).status,
               204);
    REQUIRE_EQ(queue_size(f), size_t{1});
    const std::string rule_id =
        f.api.get(kBase + "/tooling/workflowRules", f.admin_token).json.at("records")[0].get_string("id");
    CHECK_EQ(f.api.del(kBase + "/tooling/workflowRules/" + rule_id, f.admin_token).status, 204);
    CHECK_EQ(queue_size(f), size_t{0});
}

TEST(time_workflows, timed_from_a_date_field_follows_it) {
    Fixture f;
    json::Value update = json::Value::array();
    json::Value a = json::Value::object();
    a.set("type", "FieldUpdate");
    a.set("field", "NextStep");
    a.set("value", "\"Closing soon\"");
    update.push_back(a);
    REQUIRE_EQ(f.api.post(kBase + "/tooling/workflowRules", rule_with_trigger("Amount > 0", -7, "CloseDate", update),
                          f.admin_token)
                   .status,
               201);
    const int64_t today = timeutil::today_utc();
    const std::string opp = opportunity(f, 100, timeutil::format_date(today + 30));
    REQUIRE_EQ(queue_size(f), size_t{1});
    const auto org = org_of(f);
    int64_t due = 0;
    {
        engine::OrgReadLock lock(*org);
        due = engine::RecordService::workflow_queue(*org).at(0).due_at;
    }
    CHECK_EQ(due, org->tz().start_of_day_utc(today + 30) - 7 * timeutil::kMsPerDay);

    // Moving the close date moves the action.
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Opportunity/" + opp,
                           f.obj({{"CloseDate", timeutil::format_date(today + 60)}}), f.admin_token)
                   .status,
               204);
    REQUIRE_EQ(queue_size(f), size_t{1});
    const int64_t now = timeutil::now_ms();
    f.api.app.records().run_time_triggers(org, now + 50 * timeutil::kMsPerDay);
    CHECK(get(f, "Opportunity", opp).at("NextStep").is_null());
    f.api.app.records().run_time_triggers(org, now + 54 * timeutil::kMsPerDay);
    CHECK_EQ(get(f, "Opportunity", opp).get_string("NextStep"), "Closing soon");
    CHECK_EQ(queue_size(f), size_t{0});
}

TEST(time_workflows, rules_with_time_triggers_are_checked) {
    Fixture f;
    json::Value every_edit = rule_with_trigger("Amount > 0", 1, "", task_action("x"));
    every_edit.set("onlyWhenNewlyTrue", false);
    CHECK_EQ(f.api.post(kBase + "/tooling/workflowRules", every_edit, f.admin_token).status, 400);
    CHECK_EQ(f.api.post(kBase + "/tooling/workflowRules", rule_with_trigger("Amount > 0", 1, "Name", task_action("x")),
                        f.admin_token)
                 .status,
             400);
    CHECK_EQ(f.api.post(kBase + "/tooling/workflowRules",
                        rule_with_trigger("Amount > 0", 1, "", json::Value::array()), f.admin_token)
                 .status,
             400);
    CHECK_EQ(f.api.post(kBase + "/tooling/workflowRules",
                        rule_with_trigger("Amount > 0", 99999, "", task_action("x")), f.admin_token)
                 .status,
             400);
    // Create-only rules are fine without onlyWhenNewlyTrue.
    json::Value create_only = rule_with_trigger("Amount > 0", 1, "", task_action("x"));
    create_only.set("onUpdate", false);
    create_only.set("onlyWhenNewlyTrue", false);
    CHECK_EQ(f.api.post(kBase + "/tooling/workflowRules", create_only, f.admin_token).status, 201);
    // A standard user can't read the queue.
    f.api.create_user(f.admin_token, testing::address("rep"), "Rep", "Standard User", Fixture::kPassword);
    const std::string rep = f.api.login(testing::address("rep"), Fixture::kPassword);
    CHECK_EQ(f.api.get(kBase + "/tooling/workflowQueue", rep).status, 403);
}

TEST(time_workflows, a_failing_action_does_not_block_the_rest) {
    Fixture f;
    // A validation rule makes the field update fail for one record.
    json::Value vr = json::Value::object();
    vr.set("name", "No blocked next step");
    vr.set("object", "Opportunity");
    vr.set("errorConditionFormula", "AND(NextStep = \"Closing soon\", Name = \"Blocked\")");
    vr.set("errorMessage", "blocked");
    REQUIRE_EQ(f.api.post(kBase + "/tooling/validationRules", vr, f.admin_token).status, 201);
    json::Value update = json::Value::array();
    json::Value a = json::Value::object();
    a.set("type", "FieldUpdate");
    a.set("field", "NextStep");
    a.set("value", "\"Closing soon\"");
    update.push_back(a);
    REQUIRE_EQ(f.api.post(kBase + "/tooling/workflowRules", rule_with_trigger("Amount > 0", 1, "", update),
                          f.admin_token)
                   .status,
               201);
    const std::string blocked = f.api.create(
        f.admin_token, "Opportunity",
        f.obj({{"Name", "Blocked"}, {"StageName", "Prospecting"}, {"CloseDate", "2026-12-31"}, {"Amount", 5}}));
    const std::string fine = opportunity(f, 5);
    REQUIRE_EQ(queue_size(f), size_t{2});
    CHECK_EQ(f.api.app.records().run_time_triggers(org_of(f), timeutil::now_ms() + 2 * timeutil::kMsPerDay),
             size_t{1});
    CHECK(get(f, "Opportunity", blocked).at("NextStep").is_null());
    CHECK_EQ(get(f, "Opportunity", fine).get_string("NextStep"), "Closing soon");
    CHECK_EQ(queue_size(f), size_t{0});
}

// ---- report subscriptions -------------------------------------------------

TEST(report_subscriptions, schedules) {
    services::ReportSubscription s;
    const timeutil::TimeZone utc = timeutil::TimeZone::utc();
    const int64_t base = timeutil::days_from_civil(2026, 12, 2) * timeutil::kMsPerDay;  // a Wednesday
    s.hour = 8;
    CHECK_EQ(services::next_subscription_run(s, utc, base), base + 8 * timeutil::kMsPerHour);
    CHECK_EQ(services::next_subscription_run(s, utc, base + 9 * timeutil::kMsPerHour),
             base + timeutil::kMsPerDay + 8 * timeutil::kMsPerHour);
    s.frequency = "weekly";
    s.weekday = 1;  // Monday
    CHECK_EQ(services::next_subscription_run(s, utc, base), base + 5 * timeutil::kMsPerDay + 8 * timeutil::kMsPerHour);
    s.frequency = "monthly";
    s.day_of_month = 1;
    CHECK_EQ(services::next_subscription_run(s, utc, base),
             timeutil::days_from_civil(2027, 1, 1) * timeutil::kMsPerDay + 8 * timeutil::kMsPerHour);
    // In the org's zone: 8:00 in New York is 13:00 UTC in winter.
    timeutil::TimeZone ny;
    REQUIRE(timeutil::TimeZone::lookup("America/New_York", &ny));
    s.frequency = "daily";
    CHECK_EQ(services::next_subscription_run(s, ny, base + 12 * timeutil::kMsPerHour),
             base + 13 * timeutil::kMsPerHour);
}

TEST(report_subscriptions, each_recipient_gets_their_own_rows) {
    Fixture f;
    f.api.create(f.admin_token, "Account", f.obj({{"Name", "Admin Secret Co"}}));
    const std::string rep_id =
        f.api.create_user(f.admin_token, testing::address("rep"), "Rep", "Standard User", Fixture::kPassword);
    const std::string rep = f.api.login(testing::address("rep"), Fixture::kPassword);
    f.api.create(rep, "Account", f.obj({{"Name", "Rep Visible Co"}}));

    auto report = f.api.post(kBase + "/analytics/reports",
                             json::parse(R"J({"name":"All accounts","object":"Account","columns":["Name"]})J"),
                             f.admin_token);
    REQUIRE_EQ(report.status, 201);
    const std::string report_id = report.json.get_string("id");
    const std::string subs = kBase + "/analytics/reports/" + report_id + "/subscriptions";

    // Subscribing someone else needs Manage Users.
    json::Value other = json::Value::object();
    json::Value list = json::Value::array();
    list.push_back(json::Value(f.api.query("SELECT Id FROM User WHERE LastName = 'Admin'", f.admin_token)
                                   .json.at("records")[0]
                                   .get_string("Id")));
    other.set("recipients", list);
    CHECK_EQ(f.api.post(subs, other, rep).status, 403);
    CHECK_EQ(f.api.post(subs, f.obj({{"frequency", "hourly"}}), f.admin_token).status, 400);

    json::Value body = json::Value::object();
    body.set("frequency", "daily");
    body.set("hour", 7);
    json::Value both = json::Value::array();
    both.push_back(json::Value(rep_id));
    both.push_back(list[0]);
    body.set("recipients", both);
    auto created = f.api.post(subs, body, f.admin_token);
    REQUIRE_EQ(created.status, 201);
    CHECK_EQ(f.api.get(subs, f.admin_token).json.at("records").size(), size_t{1});
    CHECK_EQ(f.api.get(subs, rep).json.at("records").size(), size_t{1});  // a recipient sees it

    const auto org = org_of(f);
    int64_t next = 0;
    {
        engine::OrgReadLock lock(*org);
        next = services::load_subscriptions(*org).at(0).next_run_at;
    }
    CHECK_EQ(services::run_due_subscriptions(org, f.api.app.outbox(), next - 1), size_t{0});
    CHECK_EQ(services::run_due_subscriptions(org, f.api.app.outbox(), next), size_t{1});
    const auto mails = f.api.app.outbox().recent(f.org_id, 20);
    const services::OutgoingEmail* to_rep = nullptr;  // the rep has no email address: logged for the user id
    for (const auto& m : mails) {
        if (m.to_user_id == rep_id) to_rep = &m;
    }
    const services::OutgoingEmail* to_admin = find_mail(mails, f.admin_user);
    REQUIRE(to_rep != nullptr);
    REQUIRE(to_admin != nullptr);
    CHECK(to_rep->body.find("Rep Visible Co") != std::string::npos);
    CHECK(to_rep->body.find("Admin Secret Co") == std::string::npos);
    CHECK(to_admin->body.find("Admin Secret Co") != std::string::npos);
    CHECK_EQ(to_rep->subject, "Report: All accounts");
    // Not sent again until the next day.
    CHECK_EQ(services::run_due_subscriptions(org, f.api.app.outbox(), next + 1000), size_t{0});
    {
        engine::OrgReadLock lock(*org);
        CHECK_EQ(services::load_subscriptions(*org).at(0).next_run_at, next + timeutil::kMsPerDay);
    }

    // Deleting the report takes its subscriptions with it.
    CHECK_EQ(f.api.del(kBase + "/analytics/reports/" + report_id, f.admin_token).status, 204);
    engine::OrgReadLock lock(*org);
    CHECK(services::load_subscriptions(*org).empty());
}

// ---- SMTP ------------------------------------------------------------------

TEST(smtp, messages_are_built_safely) {
    services::SmtpSettings s;
    s.from_address = "crm@acme.example";
    services::OutgoingEmail m;
    m.id = "abc123";
    m.to_address = "jane@customer.example";
    m.subject = "Hello\r\nBcc: victim@evil.example";
    m.body = "line one\r\n.\r\nline three";
    const std::string msg = services::build_mime_message(s, m, 0);
    CHECK(msg.find("\r\nBcc:") == std::string::npos);
    CHECK(msg.find("Message-ID: <abc123@acme.example>") != std::string::npos);
    CHECK(msg.find("Date: Thu, 1 Jan 1970 00:00:00 +0000") != std::string::npos);
    // A UTF-8 subject is encoded.
    m.subject = "Résumé ✓";
    const std::string enc = services::build_mime_message(s, m, 0);
    CHECK(enc.find("Subject: =?UTF-8?B?") != std::string::npos);
    CHECK(!services::valid_mail_address("a@b>\r\nRCPT TO:<c@d"));
    CHECK(!services::valid_mail_address("no-at-sign"));
    CHECK(services::valid_mail_address("first.last+tag@example.co.uk"));

    // Credentials never go over plain SMTP to another machine.
    s.host = "mail.example.com";
    s.username = "u";
    s.password = "p";
    std::string error;
    bool permanent = false;
    CHECK(!services::smtp_deliver(s, m, &error, &permanent));
    CHECK(permanent);
    CHECK(error.find("AUTH") != std::string::npos);
}

TEST(smtp, the_outbox_is_delivered_through_the_relay) {
    FakeSmtp server;
    testing::TestApp api(smtp_config(server.port()));
    const std::string admin = testing::address("admin");
    const std::string org_id = api.signup("Acme", admin, Fixture::kPassword);
    REQUIRE(api.app.smtp() != nullptr);
    services::OutgoingEmail m;
    m.org_id = org_id;
    m.to_address = "jane@customer.example";
    m.subject = "Your case ✓";
    m.body = "Héllo\n.\nBye";
    const std::string id = api.app.outbox().send(m);
    REQUIRE(api.app.smtp()->wait_idle(5000));
    const auto messages = server.messages();
    REQUIRE_EQ(messages.size(), size_t{1});
    CHECK_EQ(body_of(messages[0]), "Héllo\n.\nBye");
    CHECK(messages[0].find("Reply-To: <support@acme.example>") != std::string::npos);
    const auto cmds = server.commands();
    CHECK(std::find(cmds.begin(), cmds.end(), "MAIL FROM:<crm@acme.example>") != cmds.end());
    CHECK(std::find(cmds.begin(), cmds.end(), "RCPT TO:<jane@customer.example>") != cmds.end());
    bool found = false;
    for (const auto& sent : api.app.outbox().recent(org_id, 10)) {
        if (sent.id != id) continue;
        found = true;
        CHECK_EQ(sent.status, "sent");
        CHECK_EQ(sent.attempts, 1);
    }
    CHECK(found);
}

TEST(smtp, refusals_and_outages) {
    {
        FakeSmtp server(550);  // the relay refuses the recipient: no retry
        testing::TestApp api(smtp_config(server.port(), 3));
        const std::string org_id = api.signup("Acme", testing::address("admin"), Fixture::kPassword);
        services::OutgoingEmail m;
        m.org_id = org_id;
        m.to_address = "nobody@customer.example";
        m.subject = "x";
        api.app.outbox().send(m);
        REQUIRE(api.app.smtp()->wait_idle(5000));
        CHECK_EQ(server.connections(), 1);
        const auto sent = api.app.outbox().recent(org_id, 10);
        const services::OutgoingEmail* mail = find_mail(sent, "nobody@customer.example");
        REQUIRE(mail != nullptr);
        CHECK_EQ(mail->status, "failed");
        CHECK(mail->last_error.find("550") != std::string::npos);
    }
    {
        FakeSmtp server(451);  // temporary: retried up to max_attempts
        testing::TestApp api(smtp_config(server.port(), 3));
        const std::string org_id = api.signup("Acme", testing::address("admin"), Fixture::kPassword);
        services::OutgoingEmail m;
        m.org_id = org_id;
        m.to_address = "later@customer.example";
        m.subject = "x";
        api.app.outbox().send(m);
        REQUIRE(api.app.smtp()->wait_idle(10000));
        CHECK_EQ(server.connections(), 3);
        const auto sent = api.app.outbox().recent(org_id, 10);
        const services::OutgoingEmail* mail = find_mail(sent, "later@customer.example");
        REQUIRE(mail != nullptr);
        CHECK_EQ(mail->status, "failed");
        CHECK_EQ(mail->attempts, 3);
    }
    // Mail to a user with no address isn't handed to the relay.
    FakeSmtp server;
    testing::TestApp api(smtp_config(server.port()));
    const std::string org_id = api.signup("Acme", testing::address("admin"), Fixture::kPassword);
    api.app.outbox().send(org_id, "005x", "", "s", "b");
    REQUIRE(api.app.smtp()->wait_idle(2000));
    CHECK_EQ(server.connections(), 0);
    CHECK_EQ(api.app.outbox().recent(org_id, 1).at(0).status, "logged");
    // And without email.from_address the server won't start.
    Config bad = smtp_config(server.port());
    bad.set("email.from_address", "");
    Application app(bad);
    std::string err;
    CHECK(!app.init(&err));
    CHECK(err.find("from_address") != std::string::npos);
}

// ---- Email-to-Case ---------------------------------------------------------

TEST(email_to_case, mime_parsing) {
    services::ParsedEmail p;
    std::string error;
    const std::string multipart =
        "From: =?UTF-8?B?SsO8cmdlbg==?= <jurgen@customer.example>\r\n"
        "To: support@acme.example\r\n"
        "Subject: =?UTF-8?Q?Caf=C3=A9_order?=\r\n"
        "  =?UTF-8?B?IGlzIGxhdGU=?=\r\n"
        "Message-ID: <m1@customer.example>\r\n"
        "References: <a@x> <b@x>\r\n"
        "MIME-Version: 1.0\r\n"
        "Content-Type: multipart/mixed; boundary=\"outer;b\"\r\n"
        "\r\n"
        "preamble\r\n"
        "--outer;b\r\n"
        "Content-Type: multipart/alternative; boundary=inner\r\n"
        "\r\n"
        "--inner\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Transfer-Encoding: base64\r\n"
        "\r\n" +
        crypto::base64_encode("Where is my café order?") +
        "\r\n"
        "--inner\r\n"
        "Content-Type: text/html\r\n"
        "\r\n"
        "<p>ignored</p>\r\n"
        "--inner--\r\n"
        "--outer;b\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Disposition: attachment; filename=x.txt\r\n"
        "\r\n"
        "attachment text\r\n"
        "--outer;b--\r\n";
    REQUIRE(services::parse_email(multipart, &p, &error));
    CHECK_EQ(p.from_address, "jurgen@customer.example");
    CHECK_EQ(p.from_name, "Jürgen");
    CHECK_EQ(p.subject, "Café order is late");
    CHECK_EQ(p.text_body, "Where is my café order?");
    CHECK_EQ(p.message_id, "<m1@customer.example>");
    CHECK_EQ(p.references.size(), size_t{2});
    CHECK(!p.auto_generated);

    services::ParsedEmail q;
    REQUIRE(services::parse_email("From: bob@x.example (Bob)\n"
                                  "Subject: plain\n"
                                  "Content-Type: text/plain; charset=iso-8859-1\n"
                                  "Content-Transfer-Encoding: quoted-printable\n"
                                  "\n"
                                  "Gr=FC=DFe, a long line that is wrap=\n"
                                  "ped\n",
                                  &q, &error));
    CHECK_EQ(q.from_address, "bob@x.example");
    CHECK_EQ(q.from_name, "Bob");
    CHECK_EQ(q.text_body, "Grüße, a long line that is wrapped");

    services::ParsedEmail h;
    REQUIRE(services::parse_email("From: a@x.example\nAuto-Submitted: auto-replied\nContent-Type: text/html\n\n"
                                  "<html><style>p{}</style><p>Out of office &amp; away</p><br>Back Monday</html>",
                                  &h, &error));
    CHECK_EQ(h.text_body, "Out of office & away\n\nBack Monday");
    CHECK(h.auto_generated);

    services::ParsedEmail bad;
    CHECK(!services::parse_email("just some text", &bad, &error));
    CHECK(!services::parse_email("Subject: no sender\n\nbody", &bad, &error));
    // Invalid UTF-8 comes out valid.
    services::ParsedEmail junk;
    REQUIRE(services::parse_email("From: a@x.example\nSubject: \xff\xfe bad\n\nbody \xc3", &junk, &error));
    CHECK(json::Value(junk.subject).dump().find("\\ufffd") != std::string::npos ||
          junk.subject.find("\xef\xbf\xbd") != std::string::npos);
}

TEST(email_to_case, new_mail_opens_a_case_and_replies_thread_onto_it) {
    Fixture f;
    const std::string token = enable_email_to_case(f);
    const std::string account = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Customer Co"}}));
    const std::string contact = f.api.create(
        f.admin_token, "Contact",
        f.obj({{"LastName", "Customer"}, {"Email", "Jane@Customer.example"}, {"AccountId", account}}));

    auto r = post_email(f, token, simple_email("<first@customer.example>", "Printer on fire", "It is on fire."));
    REQUIRE_EQ(r.status, 201);
    CHECK(r.json.get_bool("createdCase"));
    const std::string case_id = r.json.get_string("caseId");
    json::Value c = get(f, "Case", case_id);
    CHECK_EQ(c.get_string("Subject"), "Printer on fire");
    CHECK_EQ(c.get_string("Origin"), "Email");
    CHECK_EQ(c.get_string("Description"), "It is on fire.");
    CHECK_EQ(c.get_string("ContactId"), contact);
    CHECK_EQ(c.get_string("AccountId"), account);
    CHECK_EQ(c.get_string("SuppliedEmail"), "jane@customer.example");
    CHECK_EQ(email_count(f, case_id), int64_t{1});

    // The agent answers from the case.
    auto reply = f.api.post(kBase + "/sobjects/Case/" + case_id + "/emails", f.obj({{"body", "We're on it."}}),
                            f.admin_token);
    REQUIRE_EQ(reply.status, 201);
    const json::Value sent = get(f, "EmailMessage", reply.json.get_string("id"));
    CHECK(!sent.get_bool("Incoming"));
    CHECK_EQ(sent.get_string("ToAddress"), "Jane@Customer.example");
    CHECK_EQ(sent.get_string("InReplyTo"), "<first@customer.example>");
    const std::string our_id = sent.get_string("MessageIdentifier");
    CHECK(str::istarts_with(our_id, "<"));
    const auto mails = f.api.app.outbox().recent(f.org_id, 10);
    const services::OutgoingEmail* out = find_mail(mails, "Jane@Customer.example");
    REQUIRE(out != nullptr);
    CHECK(out->subject.find("Re: Printer on fire [ref:" + case_id + ".") == 0);
    CHECK_EQ(out->in_reply_to, "<first@customer.example>");

    // The customer's answer threads by In-Reply-To...
    auto again = post_email(f, token,
                            simple_email("<second@customer.example>", "Re: something else", "Thanks!",
                                         "In-Reply-To: " + our_id + "\r\n"));
    REQUIRE_EQ(again.status, 200);
    CHECK_EQ(again.json.get_string("caseId"), case_id);
    CHECK(!again.json.get_bool("createdCase"));
    // ...or by the token in the subject alone.
    const size_t ref = out->subject.find("[ref:");
    const std::string token_text = out->subject.substr(ref);
    auto by_token = post_email(f, token, simple_email("<third@customer.example>", "Fwd " + token_text, "More"));
    CHECK_EQ(by_token.json.get_string("caseId"), case_id);
    CHECK_EQ(email_count(f, case_id), int64_t{4});

    // A forged token opens a new case instead.
    auto forged = post_email(f, token,
                             simple_email("<fourth@customer.example>", "[ref:" + case_id + ".000000000000]", "x"));
    REQUIRE_EQ(forged.status, 201);
    CHECK(forged.json.get_string("caseId") != case_id);
}

TEST(email_to_case, gateway_token_duplicates_and_auto_replies) {
    Fixture f;
    const std::string raw = simple_email("<dup@customer.example>", "Help", "Please");
    // Off: refused whatever the token.
    CHECK_EQ(post_email(f, "anything", raw).status, 401);
    const std::string token = enable_email_to_case(f);
    CHECK_EQ(post_email(f, token + "x", raw).status, 401);
    CHECK_EQ(post_email(f, "", raw).status, 401);
    CHECK_EQ(f.api.call("POST", "/services/email2case?oid=00Dnope", raw, {}, {{"X-Email-Token", token}}).status, 401);
    CHECK_EQ(post_email(f, token, "not an email").status, 400);
    // The settings never show the token.
    auto settings = f.api.get(kBase + "/tooling/emailToCase", f.admin_token);
    CHECK(settings.json.get_bool("tokenSet"));
    CHECK(settings.body.find(token) == std::string::npos);
    CHECK(!settings.json.contains("tokenSha256"));

    auto first = post_email(f, token, raw);
    REQUIRE_EQ(first.status, 201);
    auto retry = post_email(f, token, raw);
    REQUIRE_EQ(retry.status, 200);
    CHECK(retry.json.get_bool("duplicate"));
    CHECK_EQ(retry.json.get_string("caseId"), first.json.get_string("caseId"));
    CHECK_EQ(email_count(f, first.json.get_string("caseId")), int64_t{1});

    // An out-of-office reply that answers no case is dropped.
    auto ooo = post_email(f, token,
                          simple_email("<ooo@customer.example>", "Out of office", "Away", "Auto-Submitted: auto-replied\r\n"));
    REQUIRE_EQ(ooo.status, 200);
    CHECK(ooo.json.get_bool("ignored"));
    CHECK_EQ(f.api.query("SELECT Id FROM Case", f.admin_token).json.get_int("totalSize"), int64_t{1});

    // A new token replaces the old one.
    const std::string fresh =
        f.api.post(kBase + "/tooling/emailToCase/token", json::Value::object(), f.admin_token).json.get_string("token");
    CHECK_EQ(post_email(f, token, simple_email("<n1@x>", "a", "b")).status, 401);
    CHECK_EQ(post_email(f, fresh, simple_email("<n2@x>", "a", "b")).status, 201);
    // Only administrators manage it.
    f.api.create_user(f.admin_token, testing::address("rep"), "Rep", "Standard User", Fixture::kPassword);
    const std::string rep = f.api.login(testing::address("rep"), Fixture::kPassword);
    CHECK_EQ(f.api.post(kBase + "/tooling/emailToCase/token", json::Value::object(), rep).status, 403);
    CHECK_EQ(f.api.patch(kBase + "/tooling/emailToCase", f.obj({{"enabled", false}}), rep).status, 403);
    CHECK_EQ(f.api.patch(kBase + "/tooling/emailToCase", f.obj({{"defaultPriority", "Urgent"}}), f.admin_token).status,
             400);
}

TEST(email_to_case, replies_reopen_closed_cases_and_tell_the_owner) {
    Fixture f;
    const std::string token = enable_email_to_case(f);
    auto r = post_email(f, token, simple_email("<c1@customer.example>", "Broken", "It broke"));
    REQUIRE_EQ(r.status, 201);
    const std::string case_id = r.json.get_string("caseId");
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Case/" + case_id, f.obj({{"Status", "Closed"}}), f.admin_token).status,
               204);
    CHECK(get(f, "Case", case_id).get_bool("IsClosed"));

    auto reply = post_email(f, token,
                            simple_email("<c2@customer.example>", "Re: Broken", "Still broken",
                                         "In-Reply-To: <c1@customer.example>\r\n"));
    REQUIRE_EQ(reply.status, 200);
    CHECK(reply.json.get_bool("reopened"));
    const json::Value c = get(f, "Case", case_id);
    CHECK_EQ(c.get_string("Status"), "Working");
    CHECK(!c.get_bool("IsClosed"));
    bool told = false;
    for (const auto& m : f.api.app.outbox().recent(f.org_id, 10)) {
        told = told || (m.to_address == f.admin_user && m.subject.find("New email on case") == 0);
    }
    CHECK(told);

    // With reopening off, the case stays closed.
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Case/" + case_id, f.obj({{"Status", "Closed"}}), f.admin_token).status,
               204);
    REQUIRE_EQ(f.api.patch(kBase + "/tooling/emailToCase", f.obj({{"reopenClosed", false}}), f.admin_token).status,
               200);
    auto third = post_email(f, token,
                            simple_email("<c3@customer.example>", "Re: Broken", "Hello?",
                                         "References: <c1@customer.example> <c2@customer.example>\r\n"));
    CHECK(!third.json.get_bool("reopened"));
    CHECK(get(f, "Case", case_id).get_bool("IsClosed"));
}

TEST(email_to_case, replying_needs_access_to_the_case) {
    Fixture f;
    const std::string token = enable_email_to_case(f);
    auto r = post_email(f, token, simple_email("<p1@customer.example>", "Private", "Secret"));
    const std::string case_id = r.json.get_string("caseId");
    f.api.create_user(f.admin_token, testing::address("rep"), "Rep", "Standard User", Fixture::kPassword);
    const std::string rep = f.api.login(testing::address("rep"), Fixture::kPassword);
    // Cases are private: the rep can't see this one or its emails.
    CHECK_EQ(f.api.post(kBase + "/sobjects/Case/" + case_id + "/emails", f.obj({{"body", "hi"}}), rep).status, 404);
    CHECK_EQ(f.api.query("SELECT Id FROM EmailMessage", rep).json.get_int("totalSize"), int64_t{0});
    // Bad input from someone who can.
    CHECK_EQ(f.api.post(kBase + "/sobjects/Case/" + case_id + "/emails", f.obj({{"body", ""}}), f.admin_token).status,
             400);
    CHECK_EQ(f.api.post(kBase + "/sobjects/Case/" + case_id + "/emails",
                        f.obj({{"body", "x"}, {"to", "a@b>\r\nBcc: c@d"}}), f.admin_token)
                 .status,
             400);
    // Deleting the case deletes its emails.
    CHECK_EQ(email_count(f, case_id), int64_t{1});
    CHECK_EQ(f.api.del(kBase + "/sobjects/Case/" + case_id, f.admin_token).status, 204);
    CHECK_EQ(email_count(f, case_id), int64_t{0});
}
