// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "engine/commerce.hpp"

#include <algorithm>
#include <cmath>

#include "engine/records.hpp"
#include "engine/transaction.hpp"
#include "model/errors.hpp"
#include "util/id.hpp"
#include "util/log.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"

namespace tcrm::engine {
namespace {

/// A stored value as the JSON the record API accepts for it.
json::Value api_value(const FieldValue& v) {
    switch (v.kind()) {
        case ValueKind::Null: return json::Value();
        case ValueKind::Bool: return json::Value(v.as_bool());
        case ValueKind::Int:
        case ValueKind::Double: return json::Value(v.as_double());
        case ValueKind::Date: return json::Value(timeutil::format_date(v.as_date()));
        case ValueKind::DateTime: return json::Value(timeutil::format_datetime(v.as_datetime()));
        case ValueKind::String: return json::Value(v.as_string());
    }
    return json::Value();
}

void copy(const Record& from, const char* from_field, json::Value* to, const char* to_field) {
    const FieldValue& v = from.get(from_field);
    if (!v.is_null()) to->set(to_field, api_value(v));
}

double number_of(const Record& r, const char* field, double fallback = 0) {
    const FieldValue& v = r.get(field);
    return v.is_numeric() ? v.as_double() : fallback;
}

std::string normalized(const std::string& id, const char* what) {
    std::string id18;
    if (!ids::normalize(id, &id18)) throw errors::bad_request("MALFORMED_ID", std::string("Malformed ") + what + " id");
    return id18;
}

/// A record of `object` the principal can read, or NOT_FOUND.
Record readable(const Org& org, const AccessChecker& access, const char* object, const std::string& id) {
    const meta::ObjectDef* obj = org.schema.object(object);
    const storage::Table* t = org.db.find_table(object);
    const Record* r = t ? t->get(id) : nullptr;
    if (obj == nullptr || r == nullptr || r->is_deleted() || !access.can_read(*obj, *r)) {
        throw errors::not_found(std::string("No such ") + object + ": " + id);
    }
    return *r;
}

/// The quote's live lines in their display order.
std::vector<Record> quote_lines(const Org& org, const std::string& quote_id) {
    std::vector<Record> out;
    const storage::Table* t = org.db.find_table("QuoteLineItem");
    if (t == nullptr) return out;
    std::vector<std::string> ids;
    if (const storage::Index* idx = t->index("QuoteId")) ids = idx->find(FieldValue::string(quote_id));
    for (const std::string& id : ids) {
        const Record* r = t->get(id);
        if (r != nullptr && !r->is_deleted() && r->text("QuoteId") == quote_id) out.push_back(*r);
    }
    std::sort(out.begin(), out.end(), [](const Record& a, const Record& b) {
        const double sa = number_of(a, "SortOrder", 1e18), sb = number_of(b, "SortOrder", 1e18);
        return sa != sb ? sa < sb : a.id < b.id;
    });
    return out;
}

int64_t term_of(const Record& line) {
    const double term = number_of(line, "SubscriptionTermMonths");
    return term > 0 ? static_cast<int64_t>(term) : 0;
}

std::string html_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out += c; break;
        }
    }
    return out;
}

std::string money(const Record& r, const char* field) {
    const FieldValue& v = r.get(field);
    return str::format_double(v.is_numeric() ? std::round(v.as_double() * 100) / 100 : 0.0, 2);
}

}  // namespace

QuoteSyncResult sync_quote(RecordService& records, const Principal& who, const std::string& quote_id) {
    Org& org = *who.org;
    AtomicScope scope(org, records.real_hooks());  // all of it, or none
    const std::string qid = normalized(quote_id, "quote");
    AccessChecker access(org, who);
    const Record quote = readable(org, access, "Quote", qid);
    const meta::ObjectDef& opp_obj = *org.schema.object("Opportunity");
    const meta::ObjectDef& oli_obj = *org.schema.object("OpportunityLineItem");
    const std::string opp_id = quote.text("OpportunityId");
    const Record opp = readable(org, access, "Opportunity", opp_id);
    if (!access.can_edit(opp_obj, opp)) throw errors::forbidden("Syncing a quote needs edit access to its opportunity");
    const Principal system = Principal::system_for(who.org, who.user_id);

    // The opportunity follows the quote's price book, so the quote's entries
    // fit it; its current products go to the recycle bin.
    json::Value book = json::Value::object();
    book.set("Pricebook2Id", quote.text("Pricebook2Id").empty() ? json::Value() : json::Value(quote.text("Pricebook2Id")));
    SaveOptions opts;
    opts.run_workflows = false;
    records.update_locked(org, who, opp_obj, opp_id, book, opts);
    if (const storage::Table* t = org.db.find_table("OpportunityLineItem")) {
        std::vector<std::string> existing;
        if (const storage::Index* idx = t->index("OpportunityId")) existing = idx->find(FieldValue::string(opp_id));
        for (const std::string& id : existing) {
            const Record* r = t->get(id);
            if (r != nullptr && !r->is_deleted()) records.remove_locked(org, who, oli_obj, id);
        }
    }
    QuoteSyncResult result;
    result.opportunity_id = opp_id;
    for (const Record& line : quote_lines(org, qid)) {
        json::Value item = json::Value::object();
        item.set("OpportunityId", opp_id);
        copy(line, "Product2Id", &item, "Product2Id");
        copy(line, "PricebookEntryId", &item, "PricebookEntryId");
        copy(line, "Quantity", &item, "Quantity");
        copy(line, "Discount", &item, "Discount");
        // Opportunity products have no term: a subscription line's price
        // covers its whole term, so the totals match the quote's.
        const int64_t term = term_of(line);
        item.set("UnitPrice", number_of(line, "UnitPrice") * static_cast<double>(std::max<int64_t>(term, 1)));
        std::string description = line.text("Description");
        if (term > 0) {
            description = std::string(str::trim(description + " (" + std::to_string(term) + "-month subscription)"));
        }
        if (!description.empty()) item.set("Description", description);
        records.create_locked(org, who, oli_obj, item, opts);
        ++result.lines;
    }
    // Only one quote syncs at a time.
    const meta::ObjectDef& quote_obj = *org.schema.object("Quote");
    if (const storage::Table* t = org.db.find_table("Quote")) {
        std::vector<std::string> siblings;
        if (const storage::Index* idx = t->index("OpportunityId")) siblings = idx->find(FieldValue::string(opp_id));
        for (const std::string& id : siblings) {
            const Record* r = t->get(id);
            if (r == nullptr || r->is_deleted() || id == qid) continue;
            const FieldValue& syncing = r->get("IsSyncing");
            if (syncing.kind() == ValueKind::Bool && syncing.as_bool()) {
                json::Value off = json::Value::object();
                off.set("IsSyncing", false);
                records.update_locked(org, system, quote_obj, id, off, opts);
            }
        }
    }
    json::Value on = json::Value::object();
    on.set("IsSyncing", true);
    records.update_locked(org, system, quote_obj, qid, on, opts);
    const Record* refreshed = org.db.table("Quote").get(qid);
    json::Value synced = json::Value::object();
    synced.set("SyncedQuoteId", qid);
    synced.set("Amount", number_of(*refreshed, "TotalPrice"));
    records.update_locked(org, system, opp_obj, opp_id, synced, opts);
    scope.commit();
    return result;
}

std::string create_order_from_quote(RecordService& records, const Principal& who, const std::string& quote_id,
                                    const std::string& effective_date) {
    Org& org = *who.org;
    AtomicScope scope(org, records.real_hooks());
    const std::string qid = normalized(quote_id, "quote");
    AccessChecker access(org, who);
    const Record quote = readable(org, access, "Quote", qid);
    const std::string status = quote.text("Status");
    if (status != "Approved" && status != "Accepted") {
        throw errors::bad_request("INVALID_STATUS", "Only an Approved or Accepted quote can become an order (it is " +
                                                        status + ")");
    }
    if (quote.text("AccountId").empty()) {
        throw errors::bad_request("FIELD_INTEGRITY_EXCEPTION", "The quote's opportunity has no account");
    }
    int64_t start = org.tz().local_date(timeutil::now_ms());
    if (!effective_date.empty() && !timeutil::parse_date(effective_date, &start)) {
        throw errors::invalid_field("effectiveDate", "effectiveDate must be YYYY-MM-DD");
    }
    const std::vector<Record> lines = quote_lines(org, qid);
    if (lines.empty()) throw errors::bad_request("FIELD_INTEGRITY_EXCEPTION", "The quote has no line items");

    SaveOptions opts;
    json::Value order = json::Value::object();
    copy(quote, "AccountId", &order, "AccountId");
    copy(quote, "OpportunityId", &order, "OpportunityId");
    order.set("QuoteId", qid);
    copy(quote, "Pricebook2Id", &order, "Pricebook2Id");
    copy(quote, "CurrencyIsoCode", &order, "CurrencyIsoCode");
    for (const char* f : {"BillingStreet", "BillingCity", "BillingState", "BillingPostalCode", "BillingCountry"}) {
        copy(quote, f, &order, f);
    }
    order.set("EffectiveDate", timeutil::format_date(start));
    order.set("Description", "From quote " + quote.text("QuoteNumber") + " (" + quote.text("Name") + ")");
    const meta::ObjectDef& order_obj = *org.schema.object("Order");
    const Record created = records.create_locked(org, who, order_obj, order, opts);

    const meta::ObjectDef& item_obj = *org.schema.object("OrderItem");
    for (const Record& line : lines) {
        json::Value item = json::Value::object();
        item.set("OrderId", created.id);
        copy(line, "Product2Id", &item, "Product2Id");
        copy(line, "PricebookEntryId", &item, "PricebookEntryId");
        item.set("QuoteLineItemId", line.id);
        const double quantity = number_of(line, "Quantity");
        item.set("Quantity", quantity);
        // The order product carries the quote line's net price: its
        // discount and, for a subscription, its whole term.
        item.set("UnitPrice", quantity == 0 ? 0.0 : number_of(line, "TotalPrice") / quantity);
        item.set("ServiceDate", timeutil::format_date(start));
        if (const int64_t term = term_of(line); term > 0) {
            item.set("EndDate", timeutil::format_date(timeutil::add_months(start, static_cast<int>(term)) - 1));
        }
        copy(line, "Description", &item, "Description");
        records.create_locked(org, who, item_obj, item, opts);
    }
    scope.commit();
    return created.id;
}

void activate_order(RecordService& records, const Principal& who, const std::string& order_id) {
    Org& org = *who.org;
    AtomicScope scope(org, records.real_hooks());
    json::Value update = json::Value::object();
    update.set("Status", "Activated");
    records.update_locked(org, who, *org.schema.object("Order"), normalized(order_id, "order"), update, SaveOptions{});
    scope.commit();
}

std::string renew_contract(RecordService& records, const Principal& who, const std::string& contract_id,
                           int64_t term_months) {
    Org& org = *who.org;
    AtomicScope scope(org, records.real_hooks());
    const std::string cid = normalized(contract_id, "contract");
    AccessChecker access(org, who);
    const meta::ObjectDef& obj = *org.schema.object("Contract");
    access.require_object(obj, ObjectOp::Create);
    const Record contract = readable(org, access, "Contract", cid);
    const std::string status = contract.text("Status");
    if (status != "Activated" && status != "Expired") {
        throw errors::bad_request("INVALID_STATUS", "Only an Activated or Expired contract can be renewed");
    }
    const FieldValue& end = contract.get("EndDate");
    if (end.kind() != ValueKind::Date) throw errors::bad_request("FIELD_INTEGRITY_EXCEPTION", "The contract has no end date");
    if (term_months < 0 || term_months > 1200) throw errors::invalid_field("contractTerm", "contractTerm is 1-1200 months");
    json::Value next = json::Value::object();
    for (const char* f : {"AccountId", "OwnerExpirationNotice", "AutoRenew", "SpecialTerms", "CurrencyIsoCode",
                          "BillingStreet", "BillingCity", "BillingState", "BillingPostalCode", "BillingCountry"}) {
        copy(contract, f, &next, f);
    }
    next.set("StartDate", timeutil::format_date(end.as_date() + 1));
    next.set("ContractTerm", term_months > 0 ? static_cast<double>(term_months) : number_of(contract, "ContractTerm", 12));
    next.set("Description", "Renewal of contract " + contract.text("ContractNumber"));
    next.set("RenewedFromContractId", cid);  // read-only: set by the system on the user's behalf
    next.set("OwnerId", who.user_id);
    const Record created =
        records.create_locked(org, Principal::system_for(who.org, who.user_id), obj, next, SaveOptions{});
    scope.commit();
    return created.id;
}

std::string render_quote_document(const Org& org, const Principal& who, const std::string& quote_id) {
    const std::string qid = normalized(quote_id, "quote");
    AccessChecker access(org, who);
    const Record quote = readable(org, access, "Quote", qid);
    const meta::ObjectDef& quote_obj = *org.schema.object("Quote");
    const meta::ObjectDef& line_obj = *org.schema.object("QuoteLineItem");
    auto readable_field = [&](const meta::ObjectDef& obj, const char* f) {
        const meta::FieldDef* def = obj.field(f);
        return def != nullptr && access.field_readable(obj, *def);
    };
    std::string account;
    if (std::optional<Record> a = load_record(org, quote.text("AccountId"))) {
        const meta::ObjectDef* account_obj = org.schema.object("Account");
        if (!a->is_deleted() && access.can_read(*account_obj, *a)) account = a->text("Name");
    }
    const std::string currency = quote.text("CurrencyIsoCode");
    std::string html;
    html += "<!DOCTYPE html>\n<html><head><meta charset=\"utf-8\"><title>" + html_escape(quote.text("QuoteNumber")) +
            " " + html_escape(quote.text("Name")) + "</title>\n";
    html += "<style>body{font-family:sans-serif;margin:2em}table{border-collapse:collapse;width:100%}"
            "th,td{border-bottom:1px solid #ccc;padding:.4em;text-align:left}td.n,th.n{text-align:right}"
            ".totals td{border:none}</style></head><body>\n";
    html += "<h1>Quote " + html_escape(quote.text("QuoteNumber")) + "</h1>\n";
    html += "<p><strong>" + html_escape(quote.text("Name")) + "</strong>";
    if (!account.empty()) html += "<br>For " + html_escape(account);
    if (quote.get("ExpirationDate").kind() == ValueKind::Date && readable_field(quote_obj, "ExpirationDate")) {
        html += "<br>Valid until " + timeutil::format_date(quote.get("ExpirationDate").as_date());
    }
    html += "</p>\n<table><tr><th>Product</th><th class=\"n\">Quantity</th><th class=\"n\">Unit price</th>"
            "<th class=\"n\">Discount</th><th class=\"n\">Term</th><th class=\"n\">Total (" + html_escape(currency) +
            ")</th></tr>\n";
    for (const Record& line : quote_lines(org, qid)) {
        const int64_t term = term_of(line);
        html += "<tr><td>" + html_escape(line.text("Name"));
        if (!line.text("Description").empty() && readable_field(line_obj, "Description")) {
            html += "<br><small>" + html_escape(line.text("Description")) + "</small>";
        }
        html += "</td><td class=\"n\">" + str::format_double(number_of(line, "Quantity"), 2) + "</td><td class=\"n\">" +
                money(line, "UnitPrice") + (term > 0 ? "/mo" : "") + "</td><td class=\"n\">" +
                (line.get("Discount").is_numeric() ? str::format_double(number_of(line, "Discount"), 2) + "%" : "") +
                "</td><td class=\"n\">" + (term > 0 ? std::to_string(term) + " months" : "") + "</td><td class=\"n\">" +
                money(line, "TotalPrice") + "</td></tr>\n";
    }
    html += "</table>\n<table class=\"totals\">\n";
    for (const auto& [label, field] : std::vector<std::pair<const char*, const char*>>{
             {"Subtotal", "Subtotal"}, {"Discount", "Discount"}, {"Total", "TotalPrice"}, {"Tax", "Tax"},
             {"Shipping and handling", "ShippingHandling"}, {"Grand total", "GrandTotal"}}) {
        if (!readable_field(quote_obj, field)) continue;
        html += std::string("<tr><td class=\"n\">") + label + "</td><td class=\"n\">" + money(quote, field) + " " +
                html_escape(currency) + "</td></tr>\n";
    }
    if (number_of(quote, "MonthlyRecurringRevenue") > 0 && readable_field(quote_obj, "MonthlyRecurringRevenue")) {
        html += "<tr><td class=\"n\">Monthly recurring</td><td class=\"n\">" + money(quote, "MonthlyRecurringRevenue") +
                " " + html_escape(currency) + "</td></tr>\n";
    }
    html += "</table>\n</body></html>\n";
    return html;
}

size_t run_contract_maintenance(RecordService& records, const std::shared_ptr<Org>& org_ptr, int64_t now_ms) {
    Org& org = *org_ptr;
    const meta::ObjectDef* obj = org.schema.object("Contract");
    if (obj == nullptr) return 0;
    AtomicScope scope(org, records.real_hooks());
    const storage::Table* t = org.db.find_table("Contract");
    if (t == nullptr) {
        scope.commit();
        return 0;
    }
    const int64_t today = org.tz().local_date(now_ms);
    std::vector<Record> activated;
    for (const auto& [id, c] : t->rows()) {
        if (!c.is_deleted() && c.text("Status") == "Activated" && c.get("EndDate").kind() == ValueKind::Date) {
            activated.push_back(c);
        }
    }
    size_t changed = 0;
    SaveOptions opts;
    for (const Record& c : activated) {
        const Principal system = Principal::system_for(org_ptr, c.owner_id());
        const int64_t end = c.get("EndDate").as_date();
        // Each contract is its own savepoint: one that fails (say, a
        // validation rule) is logged and skipped, not the whole run.
        try {
            SavepointGuard savepoint;
            if (end < today) {
                if (c.get("AutoRenew").kind() == ValueKind::Bool && c.get("AutoRenew").as_bool()) {
                    const std::string next = renew_contract(records, system, c.id, 0);
                    json::Value activate = json::Value::object();
                    activate.set("Status", "Activated");
                    records.update_locked(org, system, *obj, next, activate, opts);
                }
                json::Value expire = json::Value::object();
                expire.set("Status", "Expired");
                records.update_locked(org, system, *obj, c.id, expire, opts);
                ++changed;
            } else {
                int64_t notice_days = 0;
                const bool sent = c.get("ExpirationNoticeSent").kind() == ValueKind::Bool &&
                                  c.get("ExpirationNoticeSent").as_bool();
                if (!sent && str::parse_int64(c.text("OwnerExpirationNotice"), &notice_days) &&
                    today >= end - notice_days) {
                    if (RecordHooks* hooks = records.hooks()) {
                        hooks->email(org, c.owner_id(), "Contract " + c.text("ContractNumber") + " expires soon",
                                     "Contract " + c.text("ContractNumber") + " ends on " + timeutil::format_date(end) +
                                         (c.get("AutoRenew").kind() == ValueKind::Bool && c.get("AutoRenew").as_bool()
                                              ? ". It renews automatically."
                                              : ". It won't renew unless you renew it."));
                    }
                    json::Value mark = json::Value::object();
                    mark.set("ExpirationNoticeSent", true);
                    records.update_locked(org, system, *obj, c.id, mark, opts);
                    ++changed;
                }
            }
            savepoint.release();
        } catch (const ApiError& e) {
            log::warn("contracts", org.id(), ": ", c.id, ": ", e.what());
        }
    }
    scope.commit();
    return changed;
}

}  // namespace tcrm::engine
