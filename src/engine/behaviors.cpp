// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include <algorithm>
#include <cmath>

#include "engine/records.hpp"
#include "engine/record_service.hpp"
#include "model/errors.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"

namespace tcrm::engine {
namespace {

struct StageInfo {
    const char* name;
    int probability;
    const char* forecast;
    bool closed;
    bool won;
};

constexpr StageInfo kStages[] = {
    {"Prospecting", 10, "Pipeline", false, false},
    {"Qualification", 10, "Pipeline", false, false},
    {"Needs Analysis", 20, "Pipeline", false, false},
    {"Value Proposition", 50, "Pipeline", false, false},
    {"Id. Decision Makers", 60, "Pipeline", false, false},
    {"Perception Analysis", 70, "Best Case", false, false},
    {"Proposal/Price Quote", 75, "Best Case", false, false},
    {"Negotiation/Review", 90, "Commit", false, false},
    {"Closed Won", 100, "Closed", true, true},
    {"Closed Lost", 0, "Omitted", true, false},
};

bool requested(const json::Value& fields, const char* name) {
    if (!fields.is_object()) return false;
    for (const auto& [k, v] : fields.as_object()) {
        if (str::iequals(k, name)) return true;
    }
    return false;
}

void opportunity(Record* r, const Record* before, const json::Value& fields) {
    const std::string stage = r->text("StageName");
    const bool stage_changed = before == nullptr || before->text("StageName") != stage;
    int probability = 0;
    std::string forecast;
    bool closed = false, won = false;
    if (!stage_defaults(stage, &probability, &forecast, &closed, &won)) return;
    if (stage_changed && !requested(fields, "Probability")) {
        r->set("Probability", FieldValue::number(probability));
    }
    r->set("IsClosed", FieldValue::boolean(closed));
    r->set("IsWon", FieldValue::boolean(won));
    r->set("ForecastCategoryName", FieldValue::string(forecast));
}

void case_record(const Org& org, Record* r, const Record* before) {
    const std::string status = r->text("Status");
    const bool closed = status == "Closed";
    const bool was_closed = before != nullptr && before->text("Status") == "Closed";
    r->set("IsClosed", FieldValue::boolean(closed));
    if (closed && !was_closed) r->set("ClosedDate", FieldValue::datetime(timeutil::now_ms()));
    if (!closed && was_closed) r->set("ClosedDate", FieldValue::null());
    if (status == "Escalated") r->set("IsEscalated", FieldValue::boolean(true));

    const std::string priority = r->text("Priority");
    const bool priority_changed = before == nullptr || before->text("Priority") != priority;
    if (priority_changed && !closed) {
        auto it = org.settings.hours.sla_hours.find(priority);
        if (it != org.settings.hours.sla_hours.end()) {
            const FieldValue& created = before ? before->get("CreatedDate") : FieldValue();
            const int64_t start =
                created.kind() == ValueKind::DateTime ? created.as_datetime() : timeutil::now_ms();
            r->set("SlaDueDate",
                   FieldValue::datetime(add_business_hours(start, it->second, org.settings.hours, org.tz())));
        }
    }
}

void event(Record* r) {
    const FieldValue& start = r->get("StartDateTime");
    const FieldValue& end = r->get("EndDateTime");
    if (start.kind() != ValueKind::DateTime || end.kind() != ValueKind::DateTime) return;
    if (end.as_datetime() < start.as_datetime()) {
        throw errors::bad_request("FIELD_INTEGRITY_EXCEPTION", "End must be after Start", {"EndDateTime"});
    }
    r->set("DurationInMinutes",
           FieldValue::number(static_cast<double>((end.as_datetime() - start.as_datetime()) / timeutil::kMsPerMinute)));
}

bool flag(const Record& r, const char* field) {
    const FieldValue& v = r.get(field);
    return v.kind() == ValueKind::Bool && v.as_bool();
}

ApiError integrity(const std::string& message, std::vector<std::string> fields = {}) {
    return errors::bad_request("FIELD_INTEGRITY_EXCEPTION", message, std::move(fields));
}

/// Live (not deleted) children of `parent_id` through `field`.
std::vector<const Record*> children_of(const Org& org, const std::string& object, const std::string& field,
                                       const std::string& parent_id) {
    std::vector<const Record*> out;
    const storage::Table* t = org.db.find_table(object);
    if (t == nullptr || parent_id.empty()) return out;
    std::vector<std::string> ids;
    if (const storage::Index* idx = t->index(field)) {
        ids = idx->find(FieldValue::string(parent_id));
    } else {
        for (const auto& [id, row] : t->rows()) ids.push_back(id);
    }
    for (const std::string& id : ids) {
        const Record* c = t->get(id);
        if (c != nullptr && !c->is_deleted() && c->text(field) == parent_id) out.push_back(c);
    }
    return out;
}

/// The fields whose values differ between two versions of a record,
/// leaving out what the server maintains itself.
std::vector<std::string> changed_fields(const meta::ObjectDef& obj, const Record& before, const Record& after) {
    std::vector<std::string> out;
    for (const meta::FieldDef& f : obj.fields) {
        if (f.system || f.is_calculated()) continue;
        if (before.get(f.name) != after.get(f.name)) out.push_back(f.name);
    }
    return out;
}

void set_product_name(const Org& org, Record* r) {
    const FieldValue& product = r->get("Product2Id");
    if (product.kind() != ValueKind::String) return;
    std::optional<Record> p = load_record(org, product.as_string());
    if (p) r->set("Name", FieldValue::string(p->text("Name")));
}

/// Opportunity, quote and order lines: a line given a price book entry takes
/// its product and list price from it (and its sales price, unless one was
/// sent), and the entry must belong to the parent's price book and currency.
void priced_line(const Org& org, Record* r, const char* parent_field, const json::Value& fields) {
    const std::string entry_id = r->text("PricebookEntryId");
    if (!entry_id.empty()) {
        std::optional<Record> entry = load_record(org, entry_id);
        if (!entry || entry->is_deleted()) throw integrity("No such price book entry", {"PricebookEntryId"});
        if (!flag(*entry, "IsActive")) throw integrity("The price book entry is inactive", {"PricebookEntryId"});
        const std::string product = entry->text("Product2Id");
        if (!r->text("Product2Id").empty() && r->text("Product2Id") != product) {
            throw integrity("The product doesn't match the price book entry", {"Product2Id"});
        }
        r->set("Product2Id", FieldValue::string(product));
        r->set("ListPrice", entry->get("UnitPrice"));
        if (!requested(fields, "UnitPrice") && r->get("UnitPrice").is_null()) r->set("UnitPrice", entry->get("UnitPrice"));
        if (std::optional<Record> parent = load_record(org, r->text(parent_field))) {
            const std::string book = parent->text("Pricebook2Id");
            if (!book.empty() && book != entry->text("Pricebook2Id")) {
                throw integrity("The price book entry is from a different price book", {"PricebookEntryId"});
            }
            const std::string currency = parent->text("CurrencyIsoCode");
            if (!currency.empty() && !entry->text("CurrencyIsoCode").empty() &&
                currency != entry->text("CurrencyIsoCode")) {
                throw integrity("The price book entry's currency (" + entry->text("CurrencyIsoCode") +
                                    ") isn't the record's (" + currency + ")",
                                {"PricebookEntryId"});
            }
        }
    }
    set_product_name(org, r);
}

void pricebook_entry(const Org& org, Record* r) {
    set_product_name(org, r);
    const std::string book = r->text("Pricebook2Id");
    const std::string product = r->text("Product2Id");
    const std::string currency = r->text("CurrencyIsoCode");
    if (const storage::Table* t = org.db.find_table("PricebookEntry")) {
        for (const auto& [id, e] : t->rows()) {
            if (id == r->id || e.is_deleted()) continue;
            if (e.text("Pricebook2Id") == book && e.text("Product2Id") == product &&
                e.text("CurrencyIsoCode") == currency) {
                throw errors::bad_request("DUPLICATE_VALUE",
                                          "This product already has a price in this price book and currency: " + id,
                                          {"Product2Id"});
            }
        }
    }
    // As in Salesforce, a product gets a standard price before any custom one.
    std::optional<Record> pricebook = load_record(org, book);
    if (pricebook && !flag(*pricebook, "IsStandard")) {
        const std::string standard = org.standard_pricebook_id();
        bool has_standard = false;
        if (const storage::Table* t = org.db.find_table("PricebookEntry")) {
            for (const auto& [id, e] : t->rows()) {
                has_standard = has_standard || (!e.is_deleted() && e.text("Pricebook2Id") == standard &&
                                                e.text("Product2Id") == product && e.text("CurrencyIsoCode") == currency);
            }
        }
        if (!has_standard) {
            throw integrity("Add a standard price for this product and currency before using it in another price book",
                            {"Pricebook2Id"});
        }
    }
}

void quote(const Org& org, Record* r, const Record* before, const json::Value& fields) {
    std::optional<Record> opp = load_record(org, r->text("OpportunityId"));
    if (opp) {
        const FieldValue& account = opp->get("AccountId");
        r->set("AccountId", account.kind() == ValueKind::String ? account : FieldValue::null());
        if (before == nullptr && !requested(fields, "CurrencyIsoCode") && !opp->text("CurrencyIsoCode").empty()) {
            r->set("CurrencyIsoCode", opp->get("CurrencyIsoCode"));
        }
    }
    if (r->text("Pricebook2Id").empty()) {
        const std::string book = opp && !opp->text("Pricebook2Id").empty() ? opp->text("Pricebook2Id")
                                                                            : org.standard_pricebook_id();
        if (!book.empty()) r->set("Pricebook2Id", FieldValue::string(book));
    }
    if (before != nullptr && before->text("Pricebook2Id") != r->text("Pricebook2Id") &&
        !children_of(org, "QuoteLineItem", "QuoteId", r->id).empty()) {
        throw integrity("Remove the quote's line items before changing its price book", {"Pricebook2Id"});
    }
}

void order_record(const Org& org, const meta::ObjectDef& obj, Record* r, const Record* before) {
    const std::string status = r->text("Status");
    const std::string was = before ? before->text("Status") : std::string();
    if (before == nullptr && status == "Activated") {
        throw integrity("Create the order as Draft, add its products, then activate it", {"Status"});
    }
    const FieldValue& start = r->get("EffectiveDate");
    const FieldValue& end = r->get("EndDate");
    if (start.kind() == ValueKind::Date && end.kind() == ValueKind::Date && end.as_date() < start.as_date()) {
        throw integrity("The order can't end before it starts", {"EndDate"});
    }
    if (was == "Activated") {
        if (status != "Activated") throw integrity("An activated order can't go back to Draft", {"Status"});
        for (const std::string& f : changed_fields(obj, *before, *r)) {
            if (f != "Description") {
                throw errors::bad_request("ORDER_ACTIVATED", "An activated order can't be changed (" + f + ")", {f});
            }
        }
        return;
    }
    if (status == "Activated") {
        if (children_of(org, "OrderItem", "OrderId", r->id).empty()) {
            throw integrity("Add products to the order before activating it", {"Status"});
        }
        r->set("ActivatedDate", FieldValue::datetime(timeutil::now_ms()));
    }
}

void order_item(const Org& org, Record* r, const Record* before, const json::Value& fields) {
    for (const std::string& order_id : {r->text("OrderId"), before ? before->text("OrderId") : std::string()}) {
        std::optional<Record> order = load_record(org, order_id);
        if (order && order->text("Status") == "Activated") {
            throw errors::bad_request("ORDER_ACTIVATED", "Products of an activated order can't be changed", {"OrderId"});
        }
    }
    priced_line(org, r, "OrderId", fields);
}

void contract_record(const meta::ObjectDef& obj, Record* r, const Record* before) {
    const std::string status = r->text("Status");
    const std::string was = before ? before->text("Status") : std::string();
    const FieldValue& term = r->get("ContractTerm");
    if (term.is_numeric() && term.as_double() < 1) throw integrity("The contract term is at least one month", {"ContractTerm"});
    if (before == nullptr && status != "Draft" && status != "In Approval Process") {
        throw integrity("A new contract starts as Draft", {"Status"});
    }
    const bool closed_before = was == "Expired" || was == "Terminated";
    if (closed_before && status != was) throw integrity("An expired or terminated contract can't be reopened", {"Status"});
    if (was == "Activated" || closed_before) {
        if (was == "Activated" && status != "Activated" && status != "Expired" && status != "Terminated") {
            throw integrity("An activated contract can only expire or be terminated", {"Status"});
        }
        for (const std::string& f : changed_fields(obj, *before, *r)) {
            if (f != "Status" && f != "Description" && f != "OwnerExpirationNotice" && f != "AutoRenew" &&
                f != "ExpirationNoticeSent") {
                throw errors::bad_request("CONTRACT_ACTIVATED", "An activated contract can't be changed (" + f + ")",
                                          {f});
            }
        }
        return;
    }
    if (status == "Activated") {
        if (r->get("StartDate").is_null() || r->get("ContractTerm").is_null()) {
            throw integrity("A contract needs a start date and a term before it's activated", {"StartDate"});
        }
        r->set("ActivatedDate", FieldValue::datetime(timeutil::now_ms()));
    }
}

}  // namespace

bool stage_defaults(const std::string& stage, int* probability, std::string* forecast, bool* closed, bool* won) {
    for (const StageInfo& s : kStages) {
        if (stage == s.name) {
            *probability = s.probability;
            *forecast = s.forecast;
            *closed = s.closed;
            *won = s.won;
            return true;
        }
    }
    return false;
}

void apply_standard_behavior(const Org& org, const meta::ObjectDef& obj, Record* r, const Record* before,
                             const json::Value& requested_fields) {
    if (obj.name == "Opportunity") {
        opportunity(r, before, requested_fields);
    } else if (obj.name == "Case") {
        case_record(org, r, before);
    } else if (obj.name == "Task") {
        r->set("IsClosed", FieldValue::boolean(r->text("Status") == "Completed"));
    } else if (obj.name == "Event") {
        event(r);
    } else if (obj.name == "OpportunityLineItem") {
        priced_line(org, r, "OpportunityId", requested_fields);
    } else if (obj.name == "QuoteLineItem") {
        priced_line(org, r, "QuoteId", requested_fields);
    } else if (obj.name == "OrderItem") {
        order_item(org, r, before, requested_fields);
    } else if (obj.name == "PricebookEntry") {
        pricebook_entry(org, r);
    } else if (obj.name == "Quote") {
        quote(org, r, before, requested_fields);
    } else if (obj.name == "Order") {
        order_record(org, obj, r, before);
    } else if (obj.name == "Contract") {
        contract_record(obj, r, before);
    } else if (obj.name == "Lead") {
        if (before != nullptr && before->get("IsConverted").kind() == ValueKind::Bool &&
            before->get("IsConverted").as_bool()) {
            throw errors::bad_request("CANNOT_UPDATE_CONVERTED_LEAD", "cannot reference converted lead");
        }
    }
}

void check_standard_delete(const Org& org, const meta::ObjectDef& obj, const Record& r) {
    if (obj.name == "Order" && r.text("Status") == "Activated") {
        throw errors::bad_request("DELETE_FAILED", "An activated order can't be deleted");
    }
    if (obj.name == "OrderItem") {
        std::optional<Record> order = load_record(org, r.text("OrderId"));
        if (order && order->text("Status") == "Activated") {
            throw errors::bad_request("DELETE_FAILED", "Products of an activated order can't be deleted");
        }
    }
    if (obj.name == "Contract" && r.text("Status") == "Activated") {
        throw errors::bad_request("DELETE_FAILED", "An activated contract can't be deleted; terminate it instead");
    }
    if (obj.name == "Pricebook2" && flag(r, "IsStandard")) {
        throw errors::bad_request("DELETE_FAILED", "The standard price book can't be deleted");
    }
}

int64_t add_business_hours(int64_t start_ms, int hours, const BusinessHours& bh, const timeutil::TimeZone& tz) {
    // This used std::localtime, which returns a pointer to one buffer shared
    // by the whole process (a data race between orgs creating Cases at the
    // same time) and reads the *server's* time zone. It also stepped a
    // minute at a time, so business hours with no time in them looped
    // forever with the org locked.
    const int64_t open = int64_t{bh.start_minute} * timeutil::kMsPerMinute;
    const int64_t close = int64_t{bh.end_minute} * timeutil::kMsPerMinute;
    if (hours <= 0 || open >= close || open < 0 || close > timeutil::kMsPerDay || (bh.workdays & 0x7Fu) == 0) {
        return start_ms;
    }
    int64_t remaining = int64_t{hours} * timeutil::kMsPerHour;
    int64_t t = start_ms;
    while (true) {
        // One local day per iteration: use what's left of its business window.
        const int64_t offset = int64_t{tz.offset_minutes_at(t)} * timeutil::kMsPerMinute;
        const int64_t local = t + offset;
        const int64_t day = local >= 0 ? local / timeutil::kMsPerDay : (local - timeutil::kMsPerDay + 1) / timeutil::kMsPerDay;
        const int64_t into_day = local - day * timeutil::kMsPerDay;
        const bool workday = (bh.workdays >> timeutil::day_of_week(day)) & 1u;
        if (workday && into_day < close) {
            const int64_t from = std::max(into_day, open);
            const int64_t take = std::min(remaining, close - from);
            remaining -= take;
            if (remaining == 0) return day * timeutil::kMsPerDay + from + take - offset;
        }
        t = (day + 1) * timeutil::kMsPerDay - offset;  // next local midnight
    }
}

double convert_currency(const OrgSettings& settings, double amount, const std::string& from, const std::string& to) {
    if (from == to) return amount;
    auto rate_of = [&settings](const std::string& code) {
        if (code == settings.currency) return 1.0;
        auto it = settings.currency_rates.find(code);
        return it == settings.currency_rates.end() ? 0.0 : it->second;
    };
    // Rates are units of the currency per one unit of the corporate currency.
    // A currency without a rate isn't converted (dividing by its missing
    // rate of 0 gave infinity, which then couldn't be stored).
    const double from_rate = rate_of(from);
    const double to_rate = rate_of(to);
    if (from_rate <= 0 || to_rate <= 0) return amount;
    const double converted = amount / from_rate * to_rate;
    return std::isfinite(converted) ? converted : amount;
}

}  // namespace tcrm::engine
