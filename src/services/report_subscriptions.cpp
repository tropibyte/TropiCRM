// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "services/report_subscriptions.hpp"

#include <algorithm>
#include <shared_mutex>

#include "engine/transaction.hpp"
#include "model/errors.hpp"
#include "services/reports.hpp"
#include "util/log.hpp"
#include "util/strutil.hpp"

namespace tcrm::services {
namespace {

constexpr const char* kMetaKey = "reportSubscriptions";
constexpr size_t kMaxPerOrg = 200;
constexpr size_t kMaxRowsInEmail = 200;

engine::Principal principal_for_user(const std::shared_ptr<engine::Org>& org, const auth::User& u) {
    engine::Principal p;
    p.org = org;
    p.user_id = u.id;
    p.username = u.username;
    p.role_id = u.role_id;
    p.timezone = u.timezone;
    if (const security::Profile* prof = org->profiles.find(u.profile_id)) p.profile = *prof;
    return p;
}

}  // namespace

json::Value ReportSubscription::to_json() const {
    json::Value v = json::Value::object();
    v.set("id", id);
    v.set("reportId", report_id);
    v.set("ownerId", owner_id);
    v.set("frequency", frequency);
    v.set("hour", hour);
    if (frequency == "weekly") v.set("weekday", weekday);
    if (frequency == "monthly") v.set("dayOfMonth", day_of_month);
    json::Value r = json::Value::array();
    for (const std::string& u : recipients) r.push_back(u);
    v.set("recipients", std::move(r));
    v.set("nextRunAt", next_run_at);
    v.set("lastRunAt", last_run_at);
    v.set("active", active);
    return v;
}

ReportSubscription ReportSubscription::from_json(const json::Value& v) {
    ReportSubscription s;
    s.id = v.get_string("id");
    s.report_id = v.get_string("reportId");
    s.owner_id = v.get_string("ownerId");
    s.frequency = str::to_lower(v.get_string("frequency", "daily"));
    s.hour = static_cast<int>(v.get_int("hour", 8));
    s.weekday = static_cast<int>(v.get_int("weekday", 1));
    s.day_of_month = static_cast<int>(v.get_int("dayOfMonth", 1));
    if (const json::Value* r = v.find("recipients"); r && r->is_array()) {
        for (const json::Value& u : r->as_array()) {
            if (u.is_string()) s.recipients.push_back(u.as_string());
        }
    }
    s.next_run_at = v.get_int("nextRunAt");
    s.last_run_at = v.get_int("lastRunAt");
    s.active = v.get_bool("active", true);
    return s;
}

std::vector<ReportSubscription> load_subscriptions(const engine::Org& org) {
    std::vector<ReportSubscription> out;
    if (const json::Value* v = org.db.meta(kMetaKey); v && v->is_array()) {
        for (const json::Value& s : v->as_array()) out.push_back(ReportSubscription::from_json(s));
    }
    return out;
}

void store_subscriptions(engine::Org& org, const std::vector<ReportSubscription>& subs) {
    json::Value arr = json::Value::array();
    for (const ReportSubscription& s : subs) arr.push_back(s.to_json());
    org.db.put_meta(kMetaKey, arr);
}

int64_t next_subscription_run(const ReportSubscription& s, const timeutil::TimeZone& tz, int64_t after_ms) {
    // Walk forward a local day at a time (at most a few months) to the first
    // matching day whose run time is still ahead.
    const int64_t first_day = tz.local_date(after_ms);
    for (int64_t day = first_day; day < first_day + 400; ++day) {
        const timeutil::Civil c = timeutil::civil_from_days(day);
        if (s.frequency == "weekly" && timeutil::day_of_week(day) != s.weekday) continue;
        if (s.frequency == "monthly" && c.day != s.day_of_month) continue;
        const int64_t at = tz.start_of_day_utc(day) + int64_t{s.hour} * timeutil::kMsPerHour;
        if (at > after_ms) return at;
    }
    return after_ms + timeutil::kMsPerDay;  // unreachable with valid settings
}

void validate_subscription(const engine::Org& org, const engine::Principal& creator, ReportSubscription* s) {
    if (s->frequency != "daily" && s->frequency != "weekly" && s->frequency != "monthly") {
        throw errors::invalid_field("frequency", "frequency must be daily, weekly or monthly");
    }
    if (s->hour < 0 || s->hour > 23) throw errors::invalid_field("hour", "hour must be 0-23");
    if (s->weekday < 0 || s->weekday > 6) throw errors::invalid_field("weekday", "weekday must be 0 (Sunday) to 6");
    if (s->day_of_month < 1 || s->day_of_month > 28) {
        throw errors::invalid_field("dayOfMonth", "dayOfMonth must be 1-28 so that every month has it");
    }
    if (s->recipients.empty()) s->recipients.push_back(creator.user_id);
    if (s->recipients.size() > 50) throw errors::invalid_field("recipients", "At most 50 recipients");
    for (const std::string& id : s->recipients) {
        const auth::User* u = org.users.find(id);
        if (u == nullptr || !u->active) throw errors::invalid_field("recipients", "No such active user " + id);
        if (id != creator.user_id && !creator.profile.manage_users) {
            throw errors::forbidden("Subscribing other users needs Manage Users");
        }
    }
    std::sort(s->recipients.begin(), s->recipients.end());
    s->recipients.erase(std::unique(s->recipients.begin(), s->recipients.end()), s->recipients.end());
    if (load_subscriptions(org).size() >= kMaxPerOrg) {
        throw errors::limit_exceeded("The org has the maximum number of report subscriptions");
    }
    s->owner_id = creator.user_id;
    s->next_run_at = next_subscription_run(*s, org.tz(), timeutil::now_ms());
}

size_t run_due_subscriptions(const std::shared_ptr<engine::Org>& org, Outbox& outbox, int64_t now_ms) {
    struct Delivery {
        std::string subscription_id;
        ReportDef report;
        std::vector<engine::Principal> recipients;
        std::vector<std::string> addresses;
    };
    std::vector<Delivery> due;
    {
        engine::OrgReadLock lock(*org);
        const std::vector<ReportDef> reports = load_reports(*org);
        for (const ReportSubscription& s : load_subscriptions(*org)) {
            if (!s.active || s.next_run_at > now_ms) continue;
            auto report = std::find_if(reports.begin(), reports.end(),
                                       [&](const ReportDef& r) { return r.id == s.report_id; });
            if (report == reports.end()) continue;
            Delivery d;
            d.subscription_id = s.id;
            d.report = *report;
            for (const std::string& id : s.recipients) {
                const auth::User* u = org->users.find(id);
                if (u == nullptr || !u->active) continue;
                d.recipients.push_back(principal_for_user(org, *u));
                d.addresses.push_back(u->email);
            }
            due.push_back(std::move(d));
        }
    }
    if (due.empty()) return 0;
    // Run each report as each recipient, with no org lock held here (the
    // query takes the shared lock itself).
    for (const Delivery& d : due) {
        for (size_t i = 0; i < d.recipients.size(); ++i) {
            const engine::Principal& who = d.recipients[i];
            std::string body;
            try {
                const json::Value run = run_report(who, d.report);
                const std::string csv = report_to_csv(d.report, run);
                size_t rows = 0;
                size_t cut = std::string::npos;
                for (size_t pos = csv.find('\n'); pos != std::string::npos; pos = csv.find('\n', pos + 1)) {
                    if (++rows == kMaxRowsInEmail + 1) {
                        cut = pos + 1;
                        break;
                    }
                }
                body = "Report: " + d.report.name + "\nRows: " + std::to_string(run.get_int("totalSize")) + "\n";
                if (run.find("grandTotal") != nullptr) {
                    body += "Grand total: " + str::format_double(run.get_double("grandTotal"), 2) + "\n";
                }
                if (who.profile.export_reports || who.profile.modify_all_data) {
                    body += "\n" + csv.substr(0, cut);
                    if (cut != std::string::npos) {
                        body += "\n(First " + std::to_string(kMaxRowsInEmail) + " rows shown.)\n";
                    }
                } else {
                    // Rows in an email are an export; without that permission
                    // the recipient gets the totals only.
                    body += "\nOpen the report in TropiCRM to see its rows.\n";
                }
            } catch (const ApiError& e) {
                // Their access changed, or the report broke: say so rather
                // than skip silently.
                body = "Report: " + d.report.name + "\nThe report couldn't run for you: " + e.what() + "\n";
            }
            outbox.send(org->id(), who.user_id, d.addresses[i], "Report: " + d.report.name, body);
        }
    }
    {
        engine::OrgWriteLock lock(*org);
        std::vector<ReportSubscription> subs = load_subscriptions(*org);
        for (ReportSubscription& s : subs) {
            for (const Delivery& d : due) {
                if (s.id != d.subscription_id) continue;
                s.last_run_at = now_ms;
                s.next_run_at = next_subscription_run(s, org->tz(), now_ms);
            }
        }
        store_subscriptions(*org, subs);
    }
    log::info("reports", org->id(), ": sent ", due.size(), " report subscriptions");
    return due.size();
}

}  // namespace tcrm::services
