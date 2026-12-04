// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#pragma once

#include <string>
#include <vector>

#include "json/json.hpp"

namespace tcrm::engine {

/// Blocks a save when `condition` evaluates to true.
struct ValidationRule {
    std::string id;
    std::string name;
    std::string object;
    std::string condition;
    std::string error_message;
    std::string error_field;  // optional: report the error against this field
    bool active = true;
};

struct WorkflowAction {
    enum class Type { FieldUpdate, CreateTask, Webhook, EmailAlert };
    Type type = Type::FieldUpdate;
    std::string field;          // FieldUpdate: field to set
    std::string value_formula;  // FieldUpdate: new value (a formula)
    std::string subject;        // CreateTask / EmailAlert
    int due_in_days = 0;        // CreateTask
    std::string webhook_id;     // Webhook
    std::string recipient = "owner";  // CreateTask / EmailAlert: owner, creator or a user id
};

/// Runs `actions` after a save when `criteria` is true. With
/// `only_when_newly_true`, edits trigger only if the criteria was false
/// before the edit.
/// Actions a workflow rule runs later: `offset_days` and `offset_hours`
/// after the value of `date_field` (a Date or DateTime field of the record),
/// or after the rule fired when `date_field` is empty. Negative offsets run
/// before the date ("7 days before CloseDate").
struct TimeTrigger {
    int offset_days = 0;
    int offset_hours = 0;
    std::string date_field;
    std::vector<WorkflowAction> actions;
};

struct WorkflowRule {
    std::string id;
    std::string name;
    std::string object;
    std::string criteria;
    bool on_create = true;
    bool on_update = true;
    bool only_when_newly_true = false;
    std::vector<WorkflowAction> actions;
    std::vector<TimeTrigger> time_triggers;
    bool active = true;
};

/// A time-based workflow action waiting for its time. Stored in the org's
/// "workflowQueue" metadata, so it is part of transactions and survives
/// restarts.
struct QueuedWorkflowAction {
    std::string id;
    std::string rule_id;
    size_t trigger = 0;  // index into the rule's time_triggers
    std::string object;
    std::string record_id;
    int64_t due_at = 0;  // ms since the epoch
    int64_t queued_at = 0;

    json::Value to_json() const;
    static QueuedWorkflowAction from_json(const json::Value& v);
};

/// Assigns new Leads or Cases that match `criteria` to the next user in
/// `user_ids`, round robin.
struct AssignmentRule {
    std::string id;
    std::string name;
    std::string object;
    std::string criteria;
    std::vector<std::string> user_ids;
    int sort_order = 0;
    bool active = true;
};

/// A queue: a pool of users that can own records (Leads, Cases, Orders and
/// custom objects) until one of them takes the record. Its members, and
/// users above them in the role hierarchy, get access to what it owns.
struct Queue {
    std::string id;  // 00G...
    std::string name;
    std::vector<std::string> objects;     // what it can own
    std::vector<std::string> member_ids;  // users
    bool notify_members = true;           // email them when a record arrives

    bool has_member(const std::string& user_id) const;
    bool supports(const std::string& object) const;
    json::Value to_json() const;
    static Queue from_json(const json::Value& v);
};

/// Queue ids start with 00G (user ids with 005).
inline bool is_queue_id(const std::string& id) {
    return id.size() >= 3 && id.compare(0, 3, "00G") == 0;
}

struct AutomationConfig {
    std::vector<ValidationRule> validation_rules;
    std::vector<WorkflowRule> workflow_rules;
    std::vector<AssignmentRule> assignment_rules;

    json::Value to_json() const;
    static AutomationConfig from_json(const json::Value& v);

    static json::Value validation_rule_to_json(const ValidationRule& r);
    static ValidationRule validation_rule_from_json(const json::Value& v);
    static json::Value workflow_rule_to_json(const WorkflowRule& r);
    static WorkflowRule workflow_rule_from_json(const json::Value& v);
    static json::Value assignment_rule_to_json(const AssignmentRule& r);
    static AssignmentRule assignment_rule_from_json(const json::Value& v);
};

}  // namespace tcrm::engine
