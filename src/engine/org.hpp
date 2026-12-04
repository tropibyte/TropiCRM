// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "auth/user.hpp"
#include "engine/automation_types.hpp"
#include "meta/schema.hpp"
#include "security/profile.hpp"
#include "security/sharing.hpp"
#include "storage/database.hpp"
#include "util/id.hpp"
#include "util/time.hpp"

namespace tcrm::engine {

struct BusinessHours {
    int start_minute = 9 * 60;
    int end_minute = 17 * 60;
    unsigned workdays = 0x3E;  // bit per day_of_week(): Monday..Friday
    std::map<std::string, int> sla_hours = {{"High", 4}, {"Medium", 24}, {"Low", 72}};
};

struct OrgSettings {
    std::string timezone = "America/New_York";
    std::string currency = "USD";  // corporate currency
    std::string locale = "en_US";
    std::map<std::string, double> currency_rates;  // units of the currency per 1 corporate unit
    int64_t api_calls_per_day = 15000;
    int64_t storage_mb = 1024;
    int64_t max_query_rows = 2000;
    int recycle_bin_days = 15;
    bool duplicate_rules = true;
    bool web_forms = true;  // public web-to-lead / web-to-case endpoints
    /// Hosts a web form's retURL may redirect to ("example.com", or
    /// "*.example.com" for its subdomains). Empty: no redirects.
    std::vector<std::string> web_form_return_hosts;
    BusinessHours hours;
    /// Every user must sign in with a second factor (TOTP); those without
    /// one are made to enroll at their next password login.
    bool require_mfa = false;

    json::Value to_json() const;
    static OrgSettings from_json(const json::Value& v);
};

/// Daily API call accounting for one org. Lock-free: the day and the count
/// share one atomic word, so the first call of a new day resets the count
/// and counts itself in a single step. (As two atomics, concurrent calls at
/// midnight could interleave the reset with increments.)
class ApiUsage {
public:
    /// Counts a call made on `day` (days since the epoch, UTC) if fewer than
    /// `limit` calls have been counted that day. Once the allowance is used
    /// up, returns false and counts nothing. `*used` receives the day's count
    /// afterwards.
    bool try_count(int64_t day, int64_t limit, uint32_t* used = nullptr);

    /// Calls counted on `day`.
    uint32_t calls_on(int64_t day) const;

private:
    std::atomic<uint64_t> state_{0};  // (day << 32) | calls
};

/// One tenant. Everything here is guarded by mutex(): take it shared to
/// read and exclusive to change anything.
class Org {
public:
    Org(std::string id, std::string name, std::string pod, std::string dir);

    const std::string& id() const { return id_; }
    const std::string& name() const { return name_; }
    const std::string& pod() const { return pod_; }
    int64_t created_at() const { return created_at_; }
    /// Atomic, so it can be checked without the org lock (logins and web
    /// forms check it before locking).
    bool active() const { return active_.load(); }
    void set_active(bool on);
    void set_name(const std::string& name);

    std::shared_mutex& mutex() const { return mu_; }

    /// Loads persisted state, or reports that the org has none yet.
    bool open(std::string* error, bool* is_new);

    /// Rebuilds the in-memory configuration (schema, users, profiles, roles,
    /// sharing, settings, automation, counters) from what the database
    /// holds. Touches every stored record (to seed the id generator); use
    /// reload_config() to refresh only some parts. The caller holds the
    /// exclusive lock.
    void load_config();
    /// Rebuilds the parts of the in-memory configuration stored under the
    /// given metadata keys ("schema", "users", "counters"...; other keys
    /// have no in-memory copy and are ignored) -- after a transaction that
    /// changed them is rolled back. The caller holds the exclusive lock.
    void reload_config(const std::set<std::string>& keys);

    /// Sets up a brand-new org: standard schema, default profiles and
    /// sharing, and the first administrator.
    void initialize(const std::string& admin_username, const std::string& admin_first, const std::string& admin_last,
                    const std::string& admin_email, const std::string& admin_password, uint32_t pbkdf2_iterations);

    // Persist one part of the org's configuration.
    void save_header();
    /// Also bumps schema_version(); every schema change goes through here.
    void save_schema();
    void save_users();
    void save_profiles();
    void save_roles();
    void save_sharing();
    void save_settings();
    void save_automation();
    void save_counters();
    void save_queues();

    const Queue* find_queue(const std::string& id) const;
    /// Who hears about a record owned by `owner_id`: that user, or the
    /// members of that queue (when it notifies them).
    std::vector<std::string> owner_recipients(const std::string& owner_id) const;

    /// The id of the org's standard price book ("" if it has none).
    std::string standard_pricebook_id() const;
    /// Creates the standard price book if the org has none.
    void ensure_standard_pricebook();
    /// Brings an org created by an older version up to date: object
    /// permissions of the built-in profiles and org-wide defaults for
    /// standard objects added since, and the standard price book. Only adds
    /// what's missing; settings an administrator made are kept.
    void upgrade_builtin_config();

    /// Changes whenever the schema does. Lets caches keyed on it (describe)
    /// notice schema changes. Guarded by mutex() like everything else.
    uint64_t schema_version() const { return schema_version_; }

    std::string new_id(const std::string& key_prefix) { return ids.next(key_prefix); }
    timeutil::TimeZone tz() const;

    /// Next value for an auto-number field, e.g. "Case.CaseNumber".
    int64_t next_autonumber(const std::string& key);

    meta::Schema schema;
    storage::Database db;
    auth::UserStore users;
    security::ProfileStore profiles;
    security::RoleHierarchy roles;
    security::SharingModel sharing;
    OrgSettings settings;
    AutomationConfig automation;
    std::vector<Queue> queues;
    ids::Generator ids;
    std::map<std::string, int64_t> autonumbers;
    /// Round-robin position of each assignment rule, by rule id. In memory
    /// only: after a restart rotation starts again from the first user.
    std::map<std::string, size_t> assignment_cursor;
    ApiUsage usage;

private:
    std::string id_;
    std::string name_;
    std::string pod_;
    int64_t created_at_ = 0;
    std::atomic<bool> active_{true};
    uint64_t schema_version_ = 0;
    mutable std::shared_mutex mu_;
};

/// All orgs on this server.
class OrgRegistry {
public:
    /// `root` empty keeps everything in memory.
    OrgRegistry(std::string root, uint32_t pbkdf2_iterations);

    bool load(std::string* error);

    struct NewOrg {
        std::string name;
        std::string admin_username;
        std::string admin_first_name;
        std::string admin_last_name;
        std::string admin_email;
        std::string admin_password;
        std::string timezone;
        std::string currency;
    };

    /// Throws ApiError for invalid input.
    std::shared_ptr<Org> create(const NewOrg& spec);

    std::shared_ptr<Org> find(const std::string& id) const;
    std::shared_ptr<Org> find_by_username(const std::string& username) const;
    std::vector<std::shared_ptr<Org>> all() const;

    /// Usernames are unique platform-wide; the registry keeps the index.
    void index_user(const std::string& username, const std::string& org_id);
    /// Claims `username` for `org_id` if no org uses it yet. The check and
    /// the claim are one atomic step, so two orgs can't both get the name.
    bool reserve_username(const std::string& username, const std::string& org_id);
    void unindex_user(const std::string& username);
    bool username_taken(const std::string& username) const;

    /// Writes a snapshot for every org whose log has grown past `threshold`.
    void snapshot_if_needed(uint64_t threshold);

    /// Passed to every org's database (Database::set_sync_writes). Set
    /// before load().
    void set_sync_writes(bool on) { sync_writes_ = on; }

    /// With a root, each org's snapshots archive its log under
    /// <root>/<org id> (Database::set_archive_dir). Set before load().
    void set_archive_root(std::string root) { archive_root_ = std::move(root); }
    std::string archive_dir(const std::string& org_id) const;

    uint32_t pbkdf2_iterations() const { return iterations_; }

    /// An org's data directory (empty for an in-memory registry).
    std::string org_dir(const std::string& id) const;

private:

    std::string root_;
    uint32_t iterations_;
    mutable std::mutex mu_;
    std::map<std::string, std::shared_ptr<Org>> orgs_;
    std::unordered_map<std::string, std::string> usernames_;  // lowercase username -> org id
    uint64_t next_pod_ = 1;
    bool sync_writes_ = true;
    std::string archive_root_;
    ids::Generator org_ids_{"00", 1};
};

}  // namespace tcrm::engine
