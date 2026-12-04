// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "engine/restore.hpp"

#include <optional>
#include <set>

#include "engine/transaction.hpp"
#include "model/errors.hpp"
#include "util/id.hpp"
#include "util/log.hpp"
#include "util/time.hpp"

namespace tcrm::engine {
namespace {

/// The first active administrator: restores are recorded as theirs.
std::string acting_admin(const Org& org) {
    for (const auth::User& u : org.users.all()) {
        const security::Profile* p = org.profiles.find(u.profile_id);
        if (u.active && p != nullptr && p->modify_all_data) return u.id;
    }
    return {};
}

/// Same values, ignoring when and by whom it was last saved.
bool same_values(const Record& a, const Record& b) {
    auto skip = [](const std::string& name) {
        return name == sysfield::kLastModifiedDate || name == sysfield::kLastModifiedById ||
               name == sysfield::kSystemModstamp;
    };
    auto ia = a.fields.begin();
    auto ib = b.fields.begin();
    for (;;) {
        while (ia != a.fields.end() && (skip(ia->first) || ia->second.is_null())) ++ia;
        while (ib != b.fields.end() && (skip(ib->first) || ib->second.is_null())) ++ib;
        if (ia == a.fields.end() || ib == b.fields.end()) return ia == a.fields.end() && ib == b.fields.end();
        if (ia->first != ib->first || !(ia->second == ib->second)) return false;
        ++ia;
        ++ib;
    }
}

}  // namespace

RecordRestoreResult restore_records(RecordService& records, const std::shared_ptr<Org>& org_ptr,
                                    const storage::Database& past, const std::string& object,
                                    const std::vector<std::string>& ids, bool delete_newer) {
    Org& org = *org_ptr;
    AtomicScope scope(org, records.real_hooks());
    const meta::ObjectDef* obj = org.schema.object(object);
    if (obj == nullptr) throw errors::invalid_field("object", "No such object " + object);
    const Principal who = Principal::system_for(org_ptr, acting_admin(org));
    const storage::Table* then_table = past.find_table(obj->name);
    storage::Table& now_table = org.db.table(obj->name);

    std::set<std::string> wanted;
    for (const std::string& id : ids) {
        std::string id18;
        if (!ids::normalize(id, &id18)) throw errors::bad_request("MALFORMED_ID", "Malformed id: " + id);
        wanted.insert(id18);
    }
    if (wanted.empty()) {
        if (then_table != nullptr) {
            for (const auto& [id, r] : then_table->rows()) wanted.insert(id);
        }
        for (const auto& [id, r] : now_table.rows()) wanted.insert(id);
    }

    RecordRestoreResult result;
    const int64_t now = timeutil::now_ms();
    for (const std::string& id : wanted) {
        const Record* then = then_table ? then_table->get(id) : nullptr;
        if (then != nullptr && then->is_deleted()) then = nullptr;  // in the recycle bin then: not "live"
        const Record* current_ptr = now_table.get(id);
        if (then == nullptr) {
            if (current_ptr == nullptr) {
                result.not_found.push_back(id);
            } else if (delete_newer && !current_ptr->is_deleted()) {
                records.remove_locked(org, who, *obj, id);
                ++result.deleted;
            } else {
                ++result.unchanged;
            }
            continue;
        }
        std::optional<Record> current;
        if (current_ptr != nullptr) current = *current_ptr;
        if (current && !current->is_deleted() && same_values(*then, *current)) {
            ++result.unchanged;
            continue;
        }
        Record restored = *then;
        restored.version = (current ? current->version : then->version) + 1;
        restored.set(sysfield::kLastModifiedDate, FieldValue::datetime(now));
        restored.set(sysfield::kSystemModstamp, FieldValue::datetime(now));
        if (!who.user_id.empty()) restored.set(sysfield::kLastModifiedById, FieldValue::string(who.user_id));
        // A unique value that another record has taken since can't come back.
        for (const meta::FieldDef& f : obj->fields) {
            if (!f.unique && !f.external_id) continue;
            const storage::Index* idx = now_table.index(f.name);
            if (idx != nullptr && idx->taken_by_other(restored.get(f.name), id)) {
                throw errors::conflict("DUPLICATE_VALUE", "Can't restore " + id + ": its " + f.name + " (" +
                                                              restored.get(f.name).to_text() +
                                                              ") now belongs to another record",
                                       {f.name});
            }
        }
        org.db.put(restored);
        const Record* before = current ? &*current : nullptr;
        records.refresh_rollups(org, who, *obj, before, restored);
        if (RecordHooks* hooks = records.hooks()) {
            if (current && current->is_deleted()) hooks->undeleted(org, *obj, restored);
            else hooks->saved(org, *obj, before, restored);
        }
        if (!current) ++result.recreated;
        else if (current->is_deleted()) ++result.undeleted;
        else ++result.restored;
    }
    scope.commit();
    log::info("restore", org.id(), ": ", object, ": ", result.restored, " restored, ", result.recreated,
              " recreated, ", result.undeleted, " undeleted, ", result.deleted, " deleted");
    return result;
}

}  // namespace tcrm::engine
