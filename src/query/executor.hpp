// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "engine/access.hpp"
#include "engine/org.hpp"
#include "json/json.hpp"
#include "query/ast.hpp"
#include "util/time.hpp"

namespace tcrm::query {

struct ExecOptions {
    int64_t batch_size = 2000;
    bool include_deleted = false;  // queryAll
};

struct QueryResult {
    int64_t total_size = 0;
    bool done = true;
    std::string next_cursor;
    json::Value records = json::Value::array();

    json::Value to_json() const;
};

/// Server-side cursors for results larger than one batch. Each holds the
/// rest of a result in memory, so they are bounded: a cursor expires after
/// kIdleMs without being read, and a user has at most kMaxPerUser open (the
/// least recently used goes first).
class CursorStore {
public:
    static constexpr int64_t kIdleMs = 15 * 60 * 1000;
    static constexpr size_t kMaxPerUser = 10;

    std::string open(const std::string& org_id, const std::string& user_id, std::deque<json::Value> rows,
                     int64_t total, int64_t delivered, int64_t now_ms = timeutil::now_ms());

    /// Fills the next batch of `cursor` into `out`. Returns false for an
    /// unknown or expired cursor or one opened by a different user (the
    /// cases are indistinguishable to the caller).
    bool next(const std::string& cursor, const std::string& org_id, const std::string& user_id, int64_t batch_size,
              QueryResult* out, int64_t now_ms = timeutil::now_ms());

    /// Drops expired cursors; returns how many.
    size_t prune(int64_t now_ms);

    size_t open_cursors() const;

private:
    struct Cursor {
        std::string org_id;
        std::string user_id;
        std::deque<json::Value> rows;
        int64_t total = 0;
        int64_t delivered = 0;
        int64_t last_used = 0;
    };

    size_t prune_locked(int64_t now_ms);

    mutable std::mutex mu_;
    std::unordered_map<std::string, Cursor> cursors_;
};

/// Runs a parsed query for one principal. The caller holds the org's lock
/// (shared is enough).
class Executor {
public:
    Executor(const engine::Org& org, const engine::Principal& who);

    QueryResult run(const Query& q, const ExecOptions& options, CursorStore* cursors);

    /// The ids of matching records, after filtering and sharing, in query
    /// order. LIMIT/OFFSET are applied.
    std::vector<std::string> matching_ids(const Query& q, bool include_deleted);

private:
    struct Resolved {
        std::vector<const meta::FieldDef*> lookups;
        const meta::FieldDef* field = nullptr;
        const meta::ObjectDef* object = nullptr;  // owner of `field`
        bool polymorphic = false;
        std::string polymorphic_field;  // "Id" or "Name"
    };

    const Resolved& resolve(const meta::ObjectDef& base, const FieldPath& path, bool check_fls);
    FieldValue value_of(const Record& r, const Resolved& rp) const;
    void check_operand_types(const Resolved& rp, const Condition& c) const;
    void bind_condition(const meta::ObjectDef& base, const Condition& c, bool having);

    bool eval(const meta::ObjectDef& base, const Condition& c, const Record& r);
    bool compare(const FieldValue& lhs, const std::string& op, const Operand& rhs, const meta::FieldDef* field) const;

    std::vector<const Record*> candidates(const meta::ObjectDef& obj, const Query& q);
    std::vector<const Record*> filter(const meta::ObjectDef& obj, const Query& q, bool include_deleted);
    void sort(const meta::ObjectDef& obj, const std::vector<OrderItem>& order, std::vector<const Record*>* rows);

    json::Value build_row(const meta::ObjectDef& obj, const Record& r, const Query& q);
    const meta::ChildRelationship& child_relationship(const meta::ObjectDef& parent, const Query& sub) const;
    void bind_subqueries(const meta::ObjectDef& obj, const Query& q);
    json::Value child_rows(const meta::ObjectDef& parent, const Record& r, const Query& sub);
    QueryResult run_aggregate(const meta::ObjectDef& obj, const Query& q, bool include_deleted);

    std::pair<int64_t, int64_t> date_range(const std::string& literal) const;

    const engine::Org& org_;
    const engine::Principal& who_;
    engine::AccessChecker access_;
    std::map<std::string, Resolved> resolved_;  // by "Object|path|fls"
    std::vector<Record> user_rows_;
    /// Each semi-join's subquery runs once, when bound: the ids it returned.
    std::unordered_map<const Condition*, std::unordered_set<std::string>> semi_joins_;
    void bind_semi_join(const meta::ObjectDef& base, const Condition& c, const Resolved& outer);
};

/// Parses and runs `tql` for `who`, taking the org's shared lock.
QueryResult execute(const std::string& tql, const engine::Principal& who, const ExecOptions& options,
                    CursorStore* cursors);

/// LIKE matching: % is any run of characters, _ is one character,
/// backslash escapes. Case-insensitive.
bool like_match(const std::string& text, const std::string& pattern);

}  // namespace tcrm::query
