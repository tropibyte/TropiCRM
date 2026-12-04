// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Report subscriptions: a report emailed on a schedule. Each recipient gets
// the report as it runs for them, so a subscription never shows anyone data
// they couldn't see by running the report themselves.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "engine/access.hpp"
#include "engine/org.hpp"
#include "json/json.hpp"
#include "services/outbox.hpp"
#include "util/time.hpp"

namespace tcrm::services {

struct ReportSubscription {
    std::string id;
    std::string report_id;
    std::string owner_id;               // who created it
    std::string frequency = "daily";    // daily, weekly or monthly
    int hour = 8;                       // 0-23, in the org's time zone
    int weekday = 1;                    // weekly: 0 = Sunday ... 6 = Saturday
    int day_of_month = 1;               // monthly: 1-28
    std::vector<std::string> recipients;  // user ids; the owner when empty
    int64_t next_run_at = 0;
    int64_t last_run_at = 0;
    bool active = true;

    json::Value to_json() const;
    static ReportSubscription from_json(const json::Value& v);
};

std::vector<ReportSubscription> load_subscriptions(const engine::Org& org);
void store_subscriptions(engine::Org& org, const std::vector<ReportSubscription>& subs);

/// The first scheduled time strictly after `after_ms`.
int64_t next_subscription_run(const ReportSubscription& s, const timeutil::TimeZone& tz, int64_t after_ms);

/// Checks a new subscription's schedule and recipients and fills in its
/// first run. Subscribing other users needs Manage Users. Throws ApiError.
void validate_subscription(const engine::Org& org, const engine::Principal& creator, ReportSubscription* s);

/// Emails every subscription that is due, then schedules its next run.
/// Takes the org's lock itself (never held while a report runs). Returns how
/// many subscriptions were sent.
size_t run_due_subscriptions(const std::shared_ptr<engine::Org>& org, Outbox& outbox, int64_t now_ms);

}  // namespace tcrm::services
