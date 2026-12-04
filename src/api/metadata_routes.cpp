// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// The metadata API: an org's configuration as one portable package, a diff
// of a package against an org, and a deploy that applies it atomically.
// Components are matched by name, never by id, so a package moves between
// orgs (sandbox to production) and lives in version control.

#include <algorithm>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <type_traits>

#include "api/context.hpp"
#include "api/tooling_checks.hpp"
#include "engine/transaction.hpp"
#include "util/strutil.hpp"

namespace tcrm::api {
namespace {

constexpr int kPackageVersion = 1;

/// Field attributes a deploy can change (Schema::update_field); the rest
/// fix what the field is, and changing them means a new field.
const std::set<std::string> kUpdatable = {"label",           "inlineHelpText", "description",
                                          "picklistValues",  "required",       "unique",
                                          "externalId",      "historyTracked", "length",
                                          "restrictedPicklist", "defaultValue"};
const std::set<std::string> kDefining = {"type",          "referenceTo",     "relationshipName",  "deleteRule",
                                         "formula",       "returnType",      "precision",         "scale",
                                         "displayFormat", "summarizedObject", "summaryForeignKey", "summaryOperation",
                                         "summarizedField"};

std::string rule_key(const std::string& object, const std::string& name) {
    return str::to_lower(object) + "\n" + str::to_lower(name);
}

std::string username_of(const engine::Org& org, const std::string& user_id) {
    const auth::User* u = org.users.find(user_id);
    return u ? u->username : user_id;
}

/// A recipient that names a user is written "user:<username>" in packages.
std::string export_recipient(const engine::Org& org, const std::string& r) {
    if (r.empty() || r == "owner" || r == "creator") return r;
    return "user:" + username_of(org, r);
}

std::string import_recipient(const engine::Org& org, const std::string& r) {
    if (!str::istarts_with(r, "user:")) return r;
    const std::string username = r.substr(5);
    for (const auth::User& u : org.users.all()) {
        if (str::iequals(u.username, username)) return u.id;
    }
    throw errors::invalid_field("recipient", "No user " + username + " in this org");
}

// ---- rules: org form <-> package form --------------------------------------

json::Value export_validation(const engine::Org&, const engine::ValidationRule& r) {
    json::Value v = engine::AutomationConfig::validation_rule_to_json(r);
    v.erase("id");
    return v;
}

json::Value export_workflow(const engine::Org& org, const engine::WorkflowRule& r) {
    engine::WorkflowRule copy = r;
    for (engine::WorkflowAction& a : copy.actions) a.recipient = export_recipient(org, a.recipient);
    for (engine::TimeTrigger& t : copy.time_triggers) {
        for (engine::WorkflowAction& a : t.actions) a.recipient = export_recipient(org, a.recipient);
    }
    json::Value v = engine::AutomationConfig::workflow_rule_to_json(copy);
    v.erase("id");
    return v;
}

json::Value export_assignment(const engine::Org& org, const engine::AssignmentRule& r) {
    json::Value v = engine::AutomationConfig::assignment_rule_to_json(r);
    v.erase("id");
    v.erase("userIds");
    json::Value names = json::Value::array();
    for (const std::string& id : r.user_ids) names.push_back(username_of(org, id));
    v.set("userNames", std::move(names));
    return v;
}

engine::ValidationRule import_validation(const engine::Org&, const json::Value& v) {
    return engine::AutomationConfig::validation_rule_from_json(v);
}

engine::WorkflowRule import_workflow(const engine::Org& org, const json::Value& v) {
    engine::WorkflowRule r = engine::AutomationConfig::workflow_rule_from_json(v);
    for (engine::WorkflowAction& a : r.actions) a.recipient = import_recipient(org, a.recipient);
    for (engine::TimeTrigger& t : r.time_triggers) {
        for (engine::WorkflowAction& a : t.actions) a.recipient = import_recipient(org, a.recipient);
    }
    return r;
}

engine::AssignmentRule import_assignment(const engine::Org& org, const json::Value& v) {
    engine::AssignmentRule r = engine::AutomationConfig::assignment_rule_from_json(v);
    if (const json::Value* names = v.find("userNames"); names && names->is_array()) {
        r.user_ids.clear();
        for (const json::Value& n : names->as_array()) {
            const std::string username = n.is_string() ? n.as_string() : std::string();
            std::string id;
            for (const auth::User& u : org.users.all()) {
                if (str::iequals(u.username, username)) id = u.id;
            }
            if (id.empty()) throw errors::invalid_field("userNames", "No user " + username + " in this org");
            r.user_ids.push_back(id);
        }
    }
    return r;
}

json::Value export_object(const engine::Org& org, const meta::ObjectDef& o) {
    json::Value jo = json::Value::object();
    jo.set("name", o.name);
    jo.set("custom", o.custom);
    if (o.custom) {
        jo.set("label", o.label);
        jo.set("pluralLabel", o.plural_label);
        jo.set("description", o.description);
        jo.set("sharingModel", security::org_default_name(org.sharing.default_for(o.name)));
    }
    json::Value fields = json::Value::array();
    for (const meta::FieldDef& f : o.fields) {
        if (f.custom) fields.push_back(meta::Schema::field_to_json(f));
    }
    jo.set("fields", std::move(fields));
    return jo;
}

json::Value export_profile(const security::Profile& p) {
    json::Value v = p.to_json();
    v.erase("id");
    return v;
}

json::Value export_package(const engine::Org& org) {
    json::Value pkg = json::Value::object();
    pkg.set("version", kPackageVersion);
    json::Value objects = json::Value::array();
    for (const meta::ObjectDef* o : org.schema.objects()) {
        const bool has_custom = std::any_of(o->fields.begin(), o->fields.end(), [](const meta::FieldDef& f) { return f.custom; });
        if (o->custom || has_custom) objects.push_back(export_object(org, *o));
    }
    pkg.set("objects", std::move(objects));
    json::Value vr = json::Value::array();
    for (const auto& r : org.automation.validation_rules) vr.push_back(export_validation(org, r));
    pkg.set("validationRules", std::move(vr));
    json::Value wr = json::Value::array();
    for (const auto& r : org.automation.workflow_rules) wr.push_back(export_workflow(org, r));
    pkg.set("workflowRules", std::move(wr));
    json::Value ar = json::Value::array();
    for (const auto& r : org.automation.assignment_rules) ar.push_back(export_assignment(org, r));
    pkg.set("assignmentRules", std::move(ar));
    json::Value owd = json::Value::object();
    for (const auto& [object, def] : org.sharing.defaults) owd.set(object, security::org_default_name(def));
    pkg.set("sharingDefaults", std::move(owd));
    json::Value profiles = json::Value::array();
    for (const security::Profile& p : org.profiles.all()) profiles.push_back(export_profile(p));
    pkg.set("profiles", std::move(profiles));
    return pkg;
}

// ---- diff and deploy -------------------------------------------------------

struct Change {
    std::string type;    // object, field, validationRule, ...
    std::string name;
    std::string action;  // create, update, delete
    json::Value detail;  // what changes

    json::Value to_json() const {
        json::Value v = json::Value::object();
        v.set("type", type);
        v.set("name", name);
        v.set("action", action);
        if (!detail.is_null()) v.set("detail", detail);
        return v;
    }
};

/// Rethrows a component's error with the component named.
template <typename Fn>
void in_component(const std::string& what, Fn&& fn) {
    try {
        fn();
    } catch (const ApiError& e) {
        throw ApiError(e.status(), e.code(), what + ": " + e.what(), e.fields());
    }
}

/// Compares (and with `apply`, deploys) a package against the org. The
/// same walk serves both, so a diff lists exactly what a deploy does.
class Sync {
public:
    Sync(ApiContext& ctx, engine::Org& org, bool apply, bool destructive)
        : ctx_(ctx), org_(org), apply_(apply), destructive_(destructive) {}

    std::vector<Change> run(const json::Value& pkg) {
        if (pkg.get_int("version", kPackageVersion) != kPackageVersion) {
            throw errors::invalid_field("version", "Unsupported package version");
        }
        if (const json::Value* objects = pkg.find("objects"); objects && objects->is_array()) sync_objects(*objects);
        if (const json::Value* owd = pkg.find("sharingDefaults"); owd && owd->is_object()) sync_sharing(*owd);
        sync_rules<engine::ValidationRule>(pkg, "validationRules", "validationRule", &engine::AutomationConfig::validation_rules,
                                           export_validation, import_validation, validate_validation_rule, "03d");
        sync_rules<engine::WorkflowRule>(pkg, "workflowRules", "workflowRule", &engine::AutomationConfig::workflow_rules,
                                         export_workflow, import_workflow, validate_workflow_rule, "01Q");
        sync_rules<engine::AssignmentRule>(pkg, "assignmentRules", "assignmentRule",
                                           &engine::AutomationConfig::assignment_rules, export_assignment,
                                           import_assignment, validate_assignment_rule, "01Q");
        if (const json::Value* profiles = pkg.find("profiles"); profiles && profiles->is_array()) sync_profiles(*profiles);
        return std::move(changes_);
    }

private:
    void note(const std::string& type, const std::string& name, const std::string& action, json::Value detail = {}) {
        changes_.push_back(Change{type, name, action, std::move(detail)});
    }

    void sync_objects(const json::Value& objects) {
        // Objects first, then plain fields, formulas and roll-ups last: a
        // lookup needs its target object, a formula the fields it reads.
        std::vector<std::pair<std::string, const json::Value*>> fields;
        for (const json::Value& jo : objects.as_array()) {
            const std::string name = jo.get_string("name");
            in_component("object " + name, [&] { sync_object(jo); });
            const meta::ObjectDef* obj = org_.schema.object(name);
            const std::string canonical = obj ? obj->name : name;
            if (const json::Value* fs = jo.find("fields"); fs && fs->is_array()) {
                for (const json::Value& f : fs->as_array()) fields.emplace_back(canonical, &f);
            }
            if (destructive_ && obj != nullptr) {
                std::set<std::string> wanted;
                if (const json::Value* fs = jo.find("fields"); fs && fs->is_array()) {
                    for (const json::Value& f : fs->as_array()) wanted.insert(str::to_lower(f.get_string("name")));
                }
                std::vector<std::string> doomed;
                for (const meta::FieldDef& f : obj->fields) {
                    if (f.custom && wanted.count(str::to_lower(f.name)) == 0) doomed.push_back(f.name);
                }
                for (const std::string& f : doomed) {
                    note("field", canonical + "." + f, "delete");
                    if (apply_) {
                        in_component("field " + canonical + "." + f, [&] {
                            org_.schema.remove_custom_field(canonical, f);
                            org_.db.table(canonical).drop_index(f);
                            org_.save_schema();
                        });
                    }
                }
            }
        }
        auto stage = [](const json::Value& f) {
            const std::string type = str::to_lower(f.get_string("type"));
            return type == "rollupsummary" || type == "summary" ? 2 : type == "formula" ? 1 : 0;
        };
        std::stable_sort(fields.begin(), fields.end(),
                         [&](const auto& a, const auto& b) { return stage(*a.second) < stage(*b.second); });
        for (const auto& [object, f] : fields) {
            in_component("field " + object + "." + f->get_string("name"), [&] { sync_field(object, *f); });
        }
    }

    void sync_object(const json::Value& jo) {
        const std::string name = jo.get_string("name");
        meta::ObjectDef* obj = org_.schema.object(name);
        if (obj == nullptr) {
            if (!jo.get_bool("custom", str::iends_with(name, "__c"))) {
                throw errors::invalid_field("name", "No standard object " + name);
            }
            security::OrgDefault def = security::OrgDefault::Private;
            if (jo.contains("sharingModel") && !security::parse_org_default(jo.get_string("sharingModel"), &def)) {
                throw errors::invalid_field("sharingModel", "Unknown sharing model");
            }
            note("object", name, "create");
            if (!apply_) {
                pending_objects_.insert(str::to_lower(name));
                return;
            }
            const meta::ObjectDef& created = org_.schema.create_custom_object(
                name, jo.get_string("label"), jo.get_string("pluralLabel"), jo.get_string("description"));
            org_.sharing.defaults[created.name] = def;
            storage::Table& t = org_.db.table(created.name);
            for (const meta::FieldDef& f : created.fields) {
                if (f.indexed) t.ensure_index(f.name, f.unique);
            }
            org_.save_schema();
            org_.save_sharing();
            return;
        }
        if (!obj->custom) return;
        json::Value detail = json::Value::object();
        auto differs = [&](const char* key, const std::string& current) {
            return jo.contains(key) && jo.get_string(key) != current && !jo.get_string(key).empty();
        };
        if (differs("label", obj->label)) detail.set("label", jo.get_string("label"));
        if (differs("pluralLabel", obj->plural_label)) detail.set("pluralLabel", jo.get_string("pluralLabel"));
        if (jo.contains("description") && jo.get_string("description") != obj->description) {
            detail.set("description", jo.get_string("description"));
        }
        if (detail.size() == 0) return;
        note("object", obj->name, "update", detail);
        if (!apply_) return;
        if (detail.contains("label")) obj->label = detail.get_string("label");
        if (detail.contains("pluralLabel")) obj->plural_label = detail.get_string("pluralLabel");
        if (detail.contains("description")) obj->description = detail.get_string("description");
        org_.save_schema();
    }

    void sync_field(const std::string& object, const json::Value& jf) {
        const std::string name = jf.get_string("name");
        const meta::ObjectDef* obj = org_.schema.object(object);
        const meta::FieldDef* existing = obj ? obj->field(name) : nullptr;
        if (existing == nullptr) {
            meta::FieldDef f = meta::Schema::field_from_json(jf);
            if (f.type == meta::FieldType::Formula) check_formula(f.formula, "formula");
            if (!f.default_value.empty()) check_formula(f.default_value, "defaultValue");
            note("field", object + "." + name, "create");
            if (!apply_) {
                if (obj == nullptr && pending_objects_.count(str::to_lower(object)) == 0) {
                    throw errors::invalid_field("object", "No object " + object);
                }
                return;
            }
            if (obj == nullptr) throw errors::invalid_field("object", "No object " + object);
            const meta::FieldDef& added = org_.schema.add_custom_field(object, std::move(f));
            if (added.indexed || added.unique || added.external_id) {
                org_.db.table(object).ensure_index(added.name, added.unique || added.external_id);
            }
            org_.save_schema();
            return;
        }
        const json::Value current = meta::Schema::field_to_json(*existing);
        json::Value changes = json::Value::object();
        for (const auto& [key, value] : jf.as_object()) {
            const json::Value* now = current.find(key);
            const bool same = now != nullptr && now->dump() == value.dump();
            if (same) continue;
            if (kDefining.count(key) != 0) {
                throw errors::bad_request("CANNOT_MODIFY", "Its " + key +
                                                               " differs; a deploy can't change what a field is "
                                                               "(delete it and deploy it again)",
                                          {key});
            }
            if (kUpdatable.count(key) != 0) changes.set(key, value);
        }
        if (changes.size() == 0) return;
        if (changes.contains("defaultValue")) check_formula(changes.get_string("defaultValue"), "defaultValue");
        note("field", object + "." + existing->name, "update", changes);
        if (!apply_) return;
        const meta::FieldDef& f = org_.schema.update_field(object, existing->name, changes);
        if (f.indexed || f.unique || f.external_id) {
            storage::Table& t = org_.db.table(object);
            t.drop_index(f.name);
            t.ensure_index(f.name, f.unique || f.external_id);
        }
        org_.save_schema();
    }

    void sync_sharing(const json::Value& owd) {
        bool changed = false;
        for (const auto& [object, value] : owd.as_object()) {
            in_component("sharing default for " + object, [&] {
                security::OrgDefault def;
                if (!value.is_string() || !security::parse_org_default(value.as_string(), &def)) {
                    throw errors::invalid_field("sharingDefaults", "Unknown sharing model");
                }
                const meta::ObjectDef* obj = org_.schema.object(object);
                if (obj == nullptr && pending_objects_.count(str::to_lower(object)) == 0) {
                    throw errors::invalid_field("sharingDefaults", "No object " + object);
                }
                const std::string name = obj ? obj->name : object;
                if (obj != nullptr && org_.sharing.default_for(name) == def && org_.sharing.defaults.count(name)) return;
                note("sharingDefault", name, "update", json::Value(value.as_string()));
                if (!apply_) return;
                org_.sharing.defaults[name] = def;
                changed = true;
            });
        }
        if (changed) org_.save_sharing();
    }

    template <typename Rule, typename Export, typename Import, typename Validate>
    void sync_rules(const json::Value& pkg, const char* key, const char* type,
                    std::vector<Rule> engine::AutomationConfig::*member, Export to_package, Import from_package,
                    Validate validate, const char* prefix) {
        const json::Value* list = pkg.find(key);
        if (list == nullptr || !list->is_array()) return;
        auto& rules = org_.automation.*member;
        std::set<std::string> seen;
        bool changed = false;
        for (const json::Value& jr : list->as_array()) {
            const std::string label = jr.get_string("object") + "." + jr.get_string("name");
            in_component(std::string(type) + " " + label, [&] {
                Rule rule = from_package(org_, jr);
                if (!apply_ && pending_objects_.count(str::to_lower(rule.object)) != 0) {
                    // Its object only exists once the deploy has created it.
                    note(type, label, "create");
                    return;
                }
                validate(org_, &rule);
                const std::string k = rule_key(rule.object, rule.name);
                if (!seen.insert(k).second) throw errors::invalid_field("name", "Listed twice");
                auto it = std::find_if(rules.begin(), rules.end(),
                                       [&](const Rule& r) { return rule_key(r.object, r.name) == k; });
                if (it == rules.end()) {
                    note(type, label, "create");
                    if (!apply_) return;
                    rule.id = new_config_id(org_, prefix);
                    rules.push_back(rule);
                    changed = true;
                    return;
                }
                rule.id = it->id;
                if (to_package(org_, *it).dump() == to_package(org_, rule).dump()) return;
                note(type, label, "update");
                if (!apply_) return;
                *it = rule;
                changed = true;
            });
        }
        if (destructive_) {
            std::vector<std::string> doomed;
            for (const Rule& r : rules) {
                if (seen.count(rule_key(r.object, r.name)) == 0) doomed.push_back(r.id);
            }
            for (const std::string& id : doomed) {
                auto it = std::find_if(rules.begin(), rules.end(), [&](const Rule& r) { return r.id == id; });
                note(type, it->object + "." + it->name, "delete");
                if (!apply_) continue;
                if constexpr (std::is_same_v<Rule, engine::WorkflowRule>) {
                    ctx_.records.unschedule_time_triggers(org_, id, {});
                }
                rules.erase(it);
                changed = true;
            }
        }
        if (changed) org_.save_automation();
    }

    void sync_profiles(const json::Value& profiles) {
        bool changed = false;
        for (const json::Value& jp : profiles.as_array()) {
            const std::string name = jp.get_string("name");
            in_component("profile " + name, [&] {
                if (name.empty()) throw errors::invalid_field("name", "A profile needs a name");
                security::Profile wanted = security::Profile::from_json(jp);
                const security::Profile* existing = org_.profiles.find_by_name(name);
                if (existing == nullptr) {
                    note("profile", name, "create");
                    if (!apply_) return;
                    wanted.id = new_config_id(org_, "00e");
                    org_.profiles.put(wanted);
                    changed = true;
                    return;
                }
                wanted.id = existing->id;
                if (export_profile(wanted).dump() == export_profile(*existing).dump()) return;
                if (existing->modify_all_data && !wanted.modify_all_data && existing->name == "System Administrator") {
                    throw errors::bad_request("CANNOT_MODIFY", "The System Administrator profile must keep Modify All Data");
                }
                note("profile", name, "update");
                if (!apply_) return;
                org_.profiles.put(wanted);
                changed = true;
            });
        }
        if (changed) org_.save_profiles();
    }

    ApiContext& ctx_;
    engine::Org& org_;
    bool apply_;
    bool destructive_;
    std::set<std::string> pending_objects_;  // lower-case names a diff would create
    std::vector<Change> changes_;
};

json::Value changes_json(const std::vector<Change>& changes) {
    json::Value list = json::Value::array();
    std::map<std::string, int> counts{{"create", 0}, {"update", 0}, {"delete", 0}};
    for (const Change& c : changes) {
        list.push_back(c.to_json());
        ++counts[c.action];
    }
    json::Value summary = json::Value::object();
    for (const auto& [k, n] : counts) summary.set(k, n);
    json::Value v = json::Value::object();
    v.set("changes", std::move(list));
    v.set("summary", std::move(summary));
    return v;
}

void require_deploy(const engine::Principal& who, const json::Value& pkg) {
    require(who.profile.customize_application || who.profile.modify_all_data, "customize the application");
    // Profiles grant permissions: deploying them is user management.
    if (pkg.contains("profiles")) require(who.profile.manage_users, "manage profiles");
}

const json::Value& package_of(const json::Value& body) {
    const json::Value* pkg = body.find("package");
    if (pkg == nullptr || !pkg->is_object()) throw errors::invalid_field("package", "A package object is required");
    return *pkg;
}

}  // namespace

void register_metadata_routes(http::Router& r, ApiContext& ctx) {
    const std::string base = std::string("/services/data/v1/tooling/metadata");

    r.get(base, authed(ctx, [](http::Request& req) {
              const engine::Principal& who = principal(req);
              require(who.profile.view_setup || who.profile.customize_application, "view setup");
              engine::OrgReadLock lock(*who.org);
              return json_response(200, export_package(*who.org));
          }));

    // Read-only: it walks the deploy's code path with nothing applied.
    r.post(base + "/diff", authed(ctx, [&ctx](http::Request& req) {
               const engine::Principal& who = principal(req);
               require(who.profile.view_setup || who.profile.customize_application, "view setup");
               const json::Value body = body_object(req);
               const json::Value& pkg = package_of(body);
               engine::OrgReadLock lock(*who.org);
               Sync sync(ctx, *who.org, /*apply=*/false, body.get_bool("allowDestructive"));
               return json_response(200, changes_json(sync.run(pkg)));
           }, RequestTxn::Manual));

    // All or nothing: the request's transaction rolls every change back if
    // any component fails. checkOnly applies everything (so later components
    // are checked against earlier ones) and then rolls it back.
    r.post(base + "/deploy", authed(ctx, [&ctx](http::Request& req) {
               const engine::Principal& who = principal(req);
               const json::Value body = body_object(req);
               const json::Value& pkg = package_of(body);
               require_deploy(who, pkg);
               const bool check_only = body.get_bool("checkOnly");
               engine::Org& org = *who.org;
               engine::OrgWriteLock lock(org);
               std::vector<Change> changes;
               {
                   engine::SavepointGuard savepoint;
                   Sync sync(ctx, org, /*apply=*/true, body.get_bool("allowDestructive"));
                   changes = sync.run(pkg);
                   if (!check_only) savepoint.release();
               }
               json::Value v = changes_json(changes);
               v.set("success", true);
               v.set("checkOnly", check_only);
               if (!check_only && !changes.empty()) {
                   audit(ctx, who, "Deploy", "Deployed metadata", std::to_string(changes.size()) + " changes");
               }
               return json_response(200, v);
           }));
}

}  // namespace tcrm::api
