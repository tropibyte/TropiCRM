// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Checks shared by the setup routes and metadata deploys. Each throws
// ApiError (400) naming the offending field.

#pragma once

#include <string>

#include "engine/org.hpp"

namespace tcrm::api {

const meta::ObjectDef& require_object(const engine::Org& org, const std::string& name);
void check_formula(const std::string& source, const std::string& field);

/// Check a rule against the org's schema and users, and canonicalize its
/// object and field names.
void validate_validation_rule(const engine::Org& org, engine::ValidationRule* rule);
void validate_workflow_rule(const engine::Org& org, engine::WorkflowRule* rule);
void validate_assignment_rule(const engine::Org& org, engine::AssignmentRule* rule);

}  // namespace tcrm::api
