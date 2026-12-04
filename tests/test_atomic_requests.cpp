// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Every write request is a transaction: if any step fails -- a workflow
// action, the opportunity of a lead conversion, the outcome of an approval,
// a later part of a setup change -- nothing the request did remains, and
// none of its webhooks or email go out. The same holds for each row of a
// bulk job, each web form and each subrequest of a composite, while the
// rows and subrequests around a failed one keep their own results.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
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

bool wait_for(const std::function<bool()>& pred, int timeout_ms = 5000) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (Clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() / ("tropicrm-atomic-" + crypto::to_hex(crypto::random_bytes(6)));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

int64_t count(Fixture& f, const std::string& tql) {
    return f.api.query(tql, f.admin_token).json.get_int("totalSize");
}

std::string error_code(const testing::TestApp::Resp& r) {
    return r.json.is_array() && !r.json.empty() ? r.json[0].get_string("errorCode") : std::string();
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

size_t sent_with_subject(Fixture& f, const std::string& subject) {
    size_t n = 0;
    for (const auto& m : f.api.app.outbox().recent(f.org_id, 1000)) n += m.subject == subject;
    return n;
}

void add_rule(Fixture& f, const std::string& path, const json::Value& rule) {
    auto r = f.api.post("/services/data/v1/tooling/" + path, rule, f.admin_token);
    if (r.status != 201) throw testing::AbortTest(path + ": " + r.body);
}

/// A workflow on `object` creates that sends a webhook and an email, creates
/// a task and then stamps the record's Description -- which a validation
/// rule added by break_stamping() rejects, failing the save in its very
/// last step.
struct StampingWorkflow {
    Fixture& f;
    std::string object;
    StampingWorkflow(Fixture& fixture, const std::string& obj, Receiver& receiver) : f(fixture), object(obj) {
        json::Value hook = json::Value::object();
        hook.set("name", "Receiver " + object);
        hook.set("url", "http://127.0.0.1:" + std::to_string(receiver.server.port()) + "/");
        auto created = f.api.post("/services/data/v1/webhooks", hook, f.admin_token);
        if (created.status != 201) throw testing::AbortTest("webhook: " + created.body);
        json::Value rule = json::parse(R"J({"name":"Stamp","criteria":"true","onCreate":true,"onUpdate":false,
            "actions":[{"type":"Webhook"},{"type":"EmailAlert"},{"type":"CreateTask","subject":"Follow up"},
            {"type":"FieldUpdate","field":"Description","value":"\"stamped\""}]})J");
        rule.set("object", object);
        rule["actions"].as_array()[0].set("webhookId", created.json.get_string("id"));
        rule["actions"].as_array()[1].set("subject", "New " + object);
        add_rule(f, "workflowRules", rule);
    }
    void break_stamping() {
        json::Value rule = json::parse(R"J({"name":"No stamps","errorConditionFormula":"Description = \"stamped\"",
            "errorMessage":"Stamping is not allowed"})J");
        rule.set("object", object);
        add_rule(f, "validationRules", rule);
    }
    size_t alerts() { return sent_with_subject(f, "New " + object); }
    int64_t tasks() { return count(f, "SELECT Id FROM Task WHERE Subject = 'Follow up'"); }
};

}  // namespace

TEST(atomic_requests, a_failing_workflow_step_undoes_the_whole_save) {
    Fixture f;
    Receiver receiver;
    StampingWorkflow wf(f, "Account", receiver);

    // Control: with nothing failing, every action happens.
    const std::string control = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Control"}}));
    CHECK_EQ(f.api.get("/services/data/v1/sobjects/Account/" + control, f.admin_token).json.get_string("Description"),
             std::string("stamped"));
    REQUIRE(wait_for([&] { return receiver.hits.load() == 1; }));
    CHECK_EQ(wf.alerts(), size_t{1});
    CHECK_EQ(wf.tasks(), int64_t{1});

    // The field update, the workflow's last action, now fails.
    wf.break_stamping();
    auto r = f.api.post("/services/data/v1/sobjects/Account", f.obj({{"Name", "Doomed"}}), f.admin_token);
    CHECK_EQ(r.status, 400);
    CHECK_EQ(error_code(r), std::string("FIELD_CUSTOM_VALIDATION_EXCEPTION"));
    // The account was saved before its workflow ran, and the task, webhook
    // and email came before the failing step. None of it remains.
    CHECK_EQ(count(f, "SELECT Id FROM Account WHERE Name = 'Doomed'"), int64_t{0});
    CHECK_EQ(wf.tasks(), int64_t{1});
    CHECK_EQ(wf.alerts(), size_t{1});
    auto found = f.api.get("/services/data/v1/search?q=Doomed", f.admin_token);
    CHECK_EQ(found.json.at("searchRecords").size(), size_t{0});
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_EQ(receiver.hits.load(), 1);

    // An update whose workflow fails leaves the record as it was. (The
    // workflow above only runs on create; this one runs on update.)
    json::Value on_update = json::parse(R"J({"name":"Restamp","object":"Account","criteria":"Phone = \"1\"",
        "onCreate":false,"onUpdate":true,"actions":[{"type":"FieldUpdate","field":"Description","value":"\"stamped\""}]})J");
    add_rule(f, "workflowRules", on_update);
    const std::string before_etag =
        f.api.get("/services/data/v1/sobjects/Account/" + control, f.admin_token).headers.get("ETag");
    // (Description is "stamped" already, so the control account would fail
    // its own validation rule; give it another description first.)
    REQUIRE_EQ(f.api.patch("/services/data/v1/sobjects/Account/" + control, f.obj({{"Description", "plain"}}),
                           f.admin_token)
                   .status,
               204);
    const std::string plain_etag =
        f.api.get("/services/data/v1/sobjects/Account/" + control, f.admin_token).headers.get("ETag");
    CHECK(plain_etag != before_etag);
    CHECK_EQ(f.api.patch("/services/data/v1/sobjects/Account/" + control, f.obj({{"Phone", "1"}}), f.admin_token).status,
             400);
    auto after = f.api.get("/services/data/v1/sobjects/Account/" + control, f.admin_token);
    CHECK_EQ(after.headers.get("ETag"), plain_etag);
    CHECK_EQ(after.json.get_string("Phone"), std::string());
    CHECK_EQ(after.json.get_string("Description"), std::string("plain"));
    auto history = f.api.get("/services/data/v1/sobjects/Account/" + control + "/history", f.admin_token);
    for (const json::Value& h : history.json.at("records").as_array()) CHECK(h.get_string("Field") != "Phone");
}

TEST(atomic_requests, web_forms_bulk_rows_and_composite_subrequests_fail_alone) {
    Fixture f;
    Receiver receiver;
    StampingWorkflow wf(f, "Lead", receiver);
    wf.break_stamping();

    // Web-to-Lead.
    auto form = f.api.call("POST", "/services/web2lead?oid=" + f.org_id, "LastName=Webby&Company=Web Co", {},
                           {{"Content-Type", "application/x-www-form-urlencoded"}});
    CHECK_EQ(form.status, 400);
    CHECK_EQ(count(f, "SELECT Id FROM Lead WHERE LastName = 'Webby'"), int64_t{0});

    // A bulk job: each failing row leaves nothing; the others are saved.
    auto job = f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", "Task"}, {"operation", "insert"}}),
                          f.admin_token);
    REQUIRE_EQ(job.status, 201);
    const std::string tasks_job = job.json.get_string("id");
    f.api.call("PUT", "/services/data/v1/jobs/ingest/" + tasks_job + "/batches", "Subject\nBulk one\nBulk two\n",
               f.admin_token, {{"Content-Type", "text/csv"}});
    f.api.patch("/services/data/v1/jobs/ingest/" + tasks_job, f.obj({{"state", "UploadComplete"}}), f.admin_token);
    job = f.api.post("/services/data/v1/jobs/ingest", f.obj({{"object", "Lead"}, {"operation", "insert"}}), f.admin_token);
    REQUIRE_EQ(job.status, 201);
    const std::string leads_job = job.json.get_string("id");
    f.api.call("PUT", "/services/data/v1/jobs/ingest/" + leads_job + "/batches",
               "LastName,Company\nBulk A,A Co\nBulk B,B Co\n", f.admin_token, {{"Content-Type", "text/csv"}});
    f.api.patch("/services/data/v1/jobs/ingest/" + leads_job, f.obj({{"state", "UploadComplete"}}), f.admin_token);
    auto done = [&](const std::string& id) {
        return f.api.get("/services/data/v1/jobs/ingest/" + id, f.admin_token).json.get_string("state") == "JobComplete";
    };
    REQUIRE(wait_for([&] { return done(tasks_job) && done(leads_job); }, 20000));
    auto info = f.api.get("/services/data/v1/jobs/ingest/" + leads_job, f.admin_token);
    CHECK_EQ(info.json.get_int("numberRecordsFailed"), int64_t{2});
    CHECK_EQ(count(f, "SELECT Id FROM Lead WHERE LastName LIKE 'Bulk%'"), int64_t{0});
    CHECK_EQ(count(f, "SELECT Id FROM Task WHERE Subject LIKE 'Bulk%'"), int64_t{2});

    // A composite without allOrNone: the failing subrequest is undone, the
    // others stay.
    auto comp = f.api.post("/services/data/v1/composite", json::parse(R"({"allOrNone": false, "compositeRequest": [
        {"method":"POST","url":"/services/data/v1/sobjects/Account","referenceId":"a","body":{"Name":"Kept Co"}},
        {"method":"POST","url":"/services/data/v1/sobjects/Lead","referenceId":"l","body":{"LastName":"Gone","Company":"X"}},
        {"method":"POST","url":"/services/data/v1/sobjects/Contact","referenceId":"c","body":{"LastName":"Kept"}}]})"),
                           f.admin_token);
    REQUIRE_EQ(comp.status, 200);
    const json::Value& results = comp.json.at("compositeResponse");
    CHECK_EQ(results[0].get_int("httpStatusCode"), int64_t{201});
    CHECK_EQ(results[1].get_int("httpStatusCode"), int64_t{400});
    CHECK_EQ(results[2].get_int("httpStatusCode"), int64_t{201});
    CHECK_EQ(count(f, "SELECT Id FROM Account WHERE Name = 'Kept Co'"), int64_t{1});
    CHECK_EQ(count(f, "SELECT Id FROM Contact WHERE LastName = 'Kept'"), int64_t{1});
    CHECK_EQ(count(f, "SELECT Id FROM Lead"), int64_t{0});

    // Nothing of any failed lead was kept or sent.
    CHECK_EQ(wf.tasks(), int64_t{0});
    CHECK_EQ(wf.alerts(), size_t{0});
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_EQ(receiver.hits.load(), 0);
}

TEST(atomic_requests, lead_conversion_is_all_or_nothing) {
    Fixture f;
    const std::string lead = f.api.create(f.admin_token, "Lead", f.obj({{"LastName", "Gibbons"}, {"Company", "Initrode"}}));
    // Opportunities can't be saved, so the conversion fails at its third
    // record, after creating the account and the contact.
    add_rule(f, "validationRules", json::parse(R"J({"name":"Frozen","object":"Opportunity",
        "errorConditionFormula":"true","errorMessage":"Opportunities are frozen"})J"));
    auto r = f.api.post("/services/data/v1/actions/convertLead", f.obj({{"leadId", lead}}), f.admin_token);
    CHECK_EQ(r.status, 400);
    CHECK_EQ(count(f, "SELECT Id FROM Account"), int64_t{0});
    CHECK_EQ(count(f, "SELECT Id FROM Contact"), int64_t{0});
    auto still = f.api.get("/services/data/v1/sobjects/Lead/" + lead, f.admin_token);
    CHECK_EQ(still.json.get_bool("IsConverted", true), false);

    // Without an opportunity it goes through, and only then do the records
    // exist.
    auto ok = f.api.post("/services/data/v1/actions/convertLead",
                         f.obj({{"leadId", lead}, {"doNotCreateOpportunity", true}}), f.admin_token);
    REQUIRE_EQ(ok.status, 200);
    CHECK_EQ(count(f, "SELECT Id FROM Account"), int64_t{1});
    CHECK_EQ(count(f, "SELECT Id FROM Contact"), int64_t{1});
}

TEST(atomic_requests, an_approval_whose_outcome_fails_stays_pending) {
    Fixture f;
    add_rule(f, "approvalProcesses", json::parse(R"J({"name":"Any deal","object":"Opportunity",
        "entryCriteria":"true","steps":[{"name":"Self","approver":"manager"}],
        "approvedField":"NextStep","approvedValue":"\"Approved\""})J"));
    add_rule(f, "validationRules", json::parse(R"J({"name":"No approvals","object":"Opportunity",
        "errorConditionFormula":"NextStep = \"Approved\"","errorMessage":"Not now"})J"));
    const std::string opp = f.api.create(
        f.admin_token, "Opportunity", f.obj({{"Name", "Deal"}, {"StageName", "Prospecting"}, {"CloseDate", "2026-12-01"}}));
    auto submitted = f.api.post("/services/data/v1/process/approvals", f.obj({{"recordId", opp}}), f.admin_token);
    REQUIRE_EQ(submitted.status, 201);
    const std::string request_id = submitted.json.get_string("id");
    // The admin has no manager, so the request comes back to them.
    auto approved = f.api.post("/services/data/v1/process/approvals/" + request_id, f.obj({{"action", "Approve"}}),
                               f.admin_token);
    CHECK_EQ(approved.status, 400);
    // The request was marked approved before its outcome was applied; now
    // the failure undoes that too, so it can still be acted on.
    auto pending = f.api.get("/services/data/v1/process/approvals", f.admin_token);
    CHECK_EQ(pending.json.get_int("totalSize"), int64_t{1});
    CHECK_EQ(f.api.get("/services/data/v1/sobjects/Opportunity/" + opp, f.admin_token).json.get_string("NextStep"),
             std::string());
    auto rejected = f.api.post("/services/data/v1/process/approvals/" + request_id, f.obj({{"action", "Reject"}}),
                               f.admin_token);
    CHECK_EQ(rejected.status, 200);
}

TEST(atomic_requests, setup_changes_are_all_or_nothing) {
    Fixture f;
    // An invalid sharing model used to be noticed after the object had been
    // added to the in-memory schema (but not saved), so the name stayed
    // taken and the next schema change saved the half-made object.
    auto bad = f.api.post("/services/data/v1/tooling/objects",
                          f.obj({{"name", "Widget__c"}, {"label", "Widget"}, {"sharingModel", "Bogus"}}), f.admin_token);
    CHECK_EQ(bad.status, 400);
    auto objects = f.api.get("/services/data/v1/tooling/objects", f.admin_token);
    for (const json::Value& o : objects.json.at("records").as_array()) CHECK(o.get_string("name") != "Widget__c");
    auto good = f.api.post("/services/data/v1/tooling/objects",
                           f.obj({{"name", "Widget__c"}, {"label", "Widget"}, {"sharingModel", "Read"}}), f.admin_token);
    CHECK_EQ(good.status, 201);

}

TEST(atomic_requests, failed_saves_leave_no_gaps_or_stale_configuration) {
    Fixture f;
    const std::string first = f.api.create(f.admin_token, "Case", f.obj({{"Subject", "First"}}));
    const int64_t n1 =
        std::stoll(f.api.get("/services/data/v1/sobjects/Case/" + first, f.admin_token).json.get_string("CaseNumber"));
    add_rule(f, "validationRules", json::parse(R"J({"name":"No spam","object":"Case",
        "errorConditionFormula":"Subject = \"spam\"","errorMessage":"No spam"})J"));
    // Drew the next case number, then failed validation.
    CHECK_EQ(f.api.post("/services/data/v1/sobjects/Case", f.obj({{"Subject", "spam"}}), f.admin_token).status, 400);
    const std::string second = f.api.create(f.admin_token, "Case", f.obj({{"Subject", "Second"}}));
    const int64_t n2 =
        std::stoll(f.api.get("/services/data/v1/sobjects/Case/" + second, f.admin_token).json.get_string("CaseNumber"));
    CHECK_EQ(n2, n1 + 1);
}

TEST(atomic_requests, database_savepoints) {
    TempDir dir;
    auto rec = [](const std::string& id, const std::string& name) {
        Record r;
        r.object = "Account";
        r.id = id;
        r.set("Name", FieldValue::string(name));
        return r;
    };
    {
        storage::Database db(dir.path.string());
        std::string err;
        REQUIRE(db.open(&err));
        db.put(rec("a", "A"));
        db.put_meta("k", json::Value(1));
        const uint64_t entries = db.log_entries();
        // A transaction that changes nothing leaves nothing in the log.
        db.begin();
        db.commit();
        db.begin();
        db.rollback();
        CHECK_EQ(db.log_entries(), entries);

        db.begin();
        db.put(rec("a", "A2"));
        const size_t sp = db.savepoint();
        db.put(rec("b", "B"));
        db.put(rec("a", "A3"));
        db.erase("Account", "a");
        db.put_meta("k", json::Value(2));
        db.put_meta("j", json::Value(3));
        CHECK_EQ(db.config_changed_since(sp).size(), size_t{2});
        CHECK_EQ(db.config_changed_since(0).size(), size_t{2});
        db.rollback_to(sp);
        CHECK(db.config_changed_since(0).empty());
        REQUIRE(db.table("Account").get("a") != nullptr);
        CHECK_EQ(db.table("Account").get("a")->text("Name"), std::string("A2"));
        CHECK(db.table("Account").get("b") == nullptr);
        CHECK_EQ(db.meta("k")->as_int(), int64_t{1});
        CHECK(db.meta("j") == nullptr);
        db.put(rec("c", "C"));
        db.commit();
        db.close();
    }
    // Replay of the log ends in the same state.
    storage::Database db(dir.path.string());
    std::string err;
    REQUIRE(db.open(&err));
    REQUIRE(db.table("Account").get("a") != nullptr);
    CHECK_EQ(db.table("Account").get("a")->text("Name"), std::string("A2"));
    CHECK(db.table("Account").get("b") == nullptr);
    CHECK(db.table("Account").get("c") != nullptr);
    CHECK_EQ(db.meta("k")->as_int(), int64_t{1});
    CHECK(db.meta("j") == nullptr);
}

TEST(atomic_requests, scopes_nest_and_self_deadlocks_throw) {
    Fixture f;
    auto org = f.api.app.registry().find(f.org_id);
    REQUIRE(org != nullptr);
    auto put = [&](const std::string& id) {
        Record r;
        r.object = "Note";
        r.id = id;
        org->db.put(r);
    };
    auto has = [&](const std::string& id) {
        engine::OrgReadLock lock(*org);
        const storage::Table* t = org->db.find_table("Note");
        return t != nullptr && t->get(id) != nullptr;
    };
    int delivered = 0;
    {
        engine::AtomicScope outer(*org, nullptr);
        put("n1");
        engine::after_commit([&] { ++delivered; });
        {
            engine::AtomicScope inner(*org, nullptr);  // a savepoint
            put("n2");
            engine::after_commit([&] { delivered += 10; });
            // destroyed uncommitted: only n2 and its action are undone
        }
        {
            engine::AtomicScope inner(*org, nullptr);
            put("n3");
            inner.commit();
        }
        outer.commit();
    }
    CHECK(has("n1"));
    CHECK(!has("n2"));
    CHECK(has("n3"));
    CHECK_EQ(delivered, 1);

    {
        // A failure in the outer scope undoes what committed inner scopes did.
        engine::AtomicScope outer(*org, nullptr);
        {
            engine::AtomicScope inner(*org, nullptr);
            put("n4");
            inner.commit();
        }
    }
    CHECK(!has("n4"));

    {
        // Locking the org again while holding it outside a transaction
        // would deadlock; it throws instead.
        engine::OrgWriteLock lock(*org);
        CHECK_THROWS_AS(engine::AtomicScope(*org, nullptr), std::logic_error);
        CHECK_THROWS_AS(engine::OrgReadLock{*org}, std::logic_error);
        CHECK_THROWS_AS(engine::OrgWriteLock{*org}, std::logic_error);
    }
    // ... and the failed attempts left nothing behind.
    { engine::AtomicScope ok(*org, nullptr); }
    CHECK(has("n1"));
}
