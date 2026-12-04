// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Quote-to-cash: price books, quotes, orders and contracts.

#include "harness.hpp"
#include "engine/transaction.hpp"
#include "util/time.hpp"

using namespace tcrm;
using testing::Fixture;

namespace {

const std::string kBase = "/services/data/v1";

std::string error_code(const testing::TestApp::Resp& r) {
    if (r.json.is_array() && !r.json.empty()) return r.json[0].get_string("errorCode");
    return r.json.get_string("error");
}

json::Value get(Fixture& f, const std::string& object, const std::string& id, const std::string& token = {}) {
    auto r = f.api.get(kBase + "/sobjects/" + object + "/" + id, token.empty() ? f.admin_token : token);
    if (r.status != 200) testing::record_failure(__FILE__, __LINE__, "get " + object + " failed: " + r.body);
    return r.json;
}

std::string standard_pricebook(Fixture& f) {
    auto q = f.api.query("SELECT Id FROM Pricebook2 WHERE IsStandard = true", f.admin_token);
    if (q.json.get_int("totalSize") != 1) {
        testing::record_failure(__FILE__, __LINE__, "no standard price book: " + q.body);
        throw testing::AbortTest("no standard price book");
    }
    return q.json.at("records")[0].get_string("Id");
}

std::string date_from_today(Fixture& f, int64_t days) {
    (void)f;
    return timeutil::format_date(timeutil::today_utc() + days);
}

/// A product with a standard price; returns {product id, entry id}.
std::pair<std::string, std::string> priced_product(Fixture& f, const std::string& name, double price) {
    const std::string product = f.api.create(f.admin_token, "Product2", f.obj({{"Name", name}, {"ListPrice", price}}));
    const std::string entry =
        f.api.create(f.admin_token, "PricebookEntry",
                     f.obj({{"Pricebook2Id", standard_pricebook(f)}, {"Product2Id", product}, {"UnitPrice", price}}));
    return {product, entry};
}

std::string opportunity(Fixture& f, const std::string& account, const std::string& token = {}) {
    json::Value o = f.obj({{"Name", "Big Deal"}, {"StageName", "Proposal/Price Quote"}, {"CloseDate", "2026-12-31"}});
    if (!account.empty()) o.set("AccountId", account);
    return f.api.create(token.empty() ? f.admin_token : token, "Opportunity", o);
}

}  // namespace

TEST(commerce, standard_price_book_and_entries) {
    Fixture f;
    const std::string standard = standard_pricebook(f);
    CHECK(get(f, "Pricebook2", standard).get_bool("IsActive"));
    CHECK_EQ(f.api.del(kBase + "/sobjects/Pricebook2/" + standard, f.admin_token).status, 400);

    const auto [product, entry] = priced_product(f, "Widget", 10);
    CHECK_EQ(get(f, "PricebookEntry", entry).get_string("Name"), std::string("Widget"));
    // One price per product, price book and currency.
    auto dup = f.api.post(kBase + "/sobjects/PricebookEntry",
                          f.obj({{"Pricebook2Id", standard}, {"Product2Id", product}, {"UnitPrice", 11}}), f.admin_token);
    CHECK_EQ(error_code(dup), std::string("DUPLICATE_VALUE"));

    // A custom price book needs the standard price first.
    const std::string partner = f.api.create(f.admin_token, "Pricebook2", f.obj({{"Name", "Partner"}}));
    const std::string gadget = f.api.create(f.admin_token, "Product2", f.obj({{"Name", "Gadget"}}));
    auto no_standard = f.api.post(kBase + "/sobjects/PricebookEntry",
                                  f.obj({{"Pricebook2Id", partner}, {"Product2Id", gadget}, {"UnitPrice", 5}}), f.admin_token);
    CHECK_EQ(error_code(no_standard), std::string("FIELD_INTEGRITY_EXCEPTION"));
    CHECK_EQ(f.api.post(kBase + "/sobjects/PricebookEntry",
                        f.obj({{"Pricebook2Id", partner}, {"Product2Id", product}, {"UnitPrice", 8}}), f.admin_token)
                 .status,
             201);
    // A product with prices can't be deleted out from under them.
    CHECK_EQ(f.api.del(kBase + "/sobjects/Product2/" + product, f.admin_token).status, 400);
}

TEST(commerce, quote_totals_with_subscriptions) {
    Fixture f;
    const auto [laptop, laptop_entry] = priced_product(f, "Laptop", 1000);
    const auto [support, support_entry] = priced_product(f, "Support", 50);
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Initech"}}));
    const std::string opp = opportunity(f, acct);
    const std::string quote = f.api.create(f.admin_token, "Quote",
                                           f.obj({{"Name", "Initech refresh"}, {"OpportunityId", opp}, {"Tax", 100},
                                                  {"ShippingHandling", 25}}));
    json::Value q = get(f, "Quote", quote);
    CHECK_EQ(q.get_string("AccountId"), acct);
    CHECK_EQ(q.get_string("Pricebook2Id"), standard_pricebook(f));
    CHECK_EQ(q.get_string("Status"), std::string("Draft"));
    CHECK(q.get_string("QuoteNumber").rfind("Q-", 0) == 0);

    // List price and product come from the entry; the sales price can differ.
    const std::string l1 = f.api.create(f.admin_token, "QuoteLineItem",
                                        f.obj({{"QuoteId", quote}, {"PricebookEntryId", laptop_entry}, {"Quantity", 2},
                                               {"Discount", 10}}));
    json::Value line = get(f, "QuoteLineItem", l1);
    CHECK_EQ(line.get_string("Product2Id"), laptop);
    CHECK_NEAR(line.get_double("ListPrice"), 1000, 1e-9);
    CHECK_NEAR(line.get_double("UnitPrice"), 1000, 1e-9);
    CHECK_NEAR(line.get_double("TotalPrice"), 1800, 1e-9);
    // 3 seats of support at 50/month for 12 months.
    f.api.create(f.admin_token, "QuoteLineItem",
                 f.obj({{"QuoteId", quote}, {"PricebookEntryId", support_entry}, {"Quantity", 3},
                        {"SubscriptionTermMonths", 12}, {"BillingFrequency", "Monthly"}}));
    q = get(f, "Quote", quote);
    CHECK_NEAR(q.get_double("Subtotal"), 2000 + 1800, 1e-9);
    CHECK_NEAR(q.get_double("TotalPrice"), 1800 + 1800, 1e-9);
    CHECK_NEAR(q.get_double("Discount"), 200, 1e-9);
    CHECK_NEAR(q.get_double("MonthlyRecurringRevenue"), 150, 1e-9);
    CHECK_NEAR(q.get_double("GrandTotal"), 3600 + 125, 1e-9);
    CHECK_EQ(q.get_int("LineItemCount"), int64_t{2});

    // Entries must come from the quote's price book and match its product.
    const std::string other = f.api.create(f.admin_token, "Pricebook2", f.obj({{"Name", "Other"}}));
    const std::string other_entry = f.api.create(
        f.admin_token, "PricebookEntry", f.obj({{"Pricebook2Id", other}, {"Product2Id", laptop}, {"UnitPrice", 900}}));
    auto wrong_book = f.api.post(kBase + "/sobjects/QuoteLineItem",
                                 f.obj({{"QuoteId", quote}, {"PricebookEntryId", other_entry}, {"Quantity", 1}}),
                                 f.admin_token);
    CHECK_EQ(error_code(wrong_book), std::string("FIELD_INTEGRITY_EXCEPTION"));
    auto mismatch = f.api.post(kBase + "/sobjects/QuoteLineItem",
                               f.obj({{"QuoteId", quote}, {"PricebookEntryId", laptop_entry}, {"Product2Id", support},
                                      {"Quantity", 1}}),
                               f.admin_token);
    CHECK_EQ(error_code(mismatch), std::string("FIELD_INTEGRITY_EXCEPTION"));
    // The price book can't change under existing lines.
    CHECK_EQ(f.api.patch(kBase + "/sobjects/Quote/" + quote, f.obj({{"Pricebook2Id", other}}), f.admin_token).status, 400);
}

TEST(commerce, sync_quote_to_opportunity) {
    Fixture f;
    const auto [laptop, laptop_entry] = priced_product(f, "Laptop", 1000);
    const auto [support, support_entry] = priced_product(f, "Support", 50);
    (void)laptop, (void)support;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Initech"}}));
    const std::string opp = opportunity(f, acct);
    const std::string first = f.api.create(f.admin_token, "Quote", f.obj({{"Name", "First"}, {"OpportunityId", opp}}));
    const std::string second = f.api.create(f.admin_token, "Quote", f.obj({{"Name", "Second"}, {"OpportunityId", opp}}));
    f.api.create(f.admin_token, "QuoteLineItem",
                 f.obj({{"QuoteId", first}, {"PricebookEntryId", laptop_entry}, {"Quantity", 1}}));
    f.api.create(f.admin_token, "QuoteLineItem",
                 f.obj({{"QuoteId", second}, {"PricebookEntryId", laptop_entry}, {"Quantity", 2}, {"Discount", 5}}));
    f.api.create(f.admin_token, "QuoteLineItem",
                 f.obj({{"QuoteId", second}, {"PricebookEntryId", support_entry}, {"Quantity", 1},
                        {"SubscriptionTermMonths", 24}}));

    auto s1 = f.api.post(kBase + "/actions/quotes/" + first + "/sync", json::Value::object(), f.admin_token);
    REQUIRE_EQ(s1.status, 200);
    CHECK(get(f, "Quote", first).get_bool("IsSyncing"));
    auto s2 = f.api.post(kBase + "/actions/quotes/" + second + "/sync", json::Value::object(), f.admin_token);
    REQUIRE_EQ(s2.status, 200);
    CHECK_EQ(s2.json.get_int("lineItems"), int64_t{2});
    CHECK(!get(f, "Quote", first).get_bool("IsSyncing", true));
    CHECK(get(f, "Quote", second).get_bool("IsSyncing"));

    const json::Value o = get(f, "Opportunity", opp);
    CHECK_EQ(o.get_string("SyncedQuoteId"), second);
    const double quote_total = get(f, "Quote", second).get_double("TotalPrice");
    CHECK_NEAR(quote_total, 1900 + 1200, 1e-9);
    CHECK_NEAR(o.get_double("LineItemTotal"), quote_total, 1e-9);
    CHECK_NEAR(o.get_double("Amount"), quote_total, 1e-9);
    auto items = f.api.query("SELECT Id FROM OpportunityLineItem WHERE OpportunityId = '" + opp + "'", f.admin_token);
    CHECK_EQ(items.json.get_int("totalSize"), int64_t{2});
}

TEST(commerce, order_from_quote_and_activation) {
    Fixture f;
    const auto [laptop, laptop_entry] = priced_product(f, "Laptop", 1000);
    const auto [support, support_entry] = priced_product(f, "Support", 50);
    (void)laptop, (void)support;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Initech"}}));
    const std::string opp = opportunity(f, acct);
    const std::string quote = f.api.create(f.admin_token, "Quote", f.obj({{"Name", "Q"}, {"OpportunityId", opp}}));
    f.api.create(f.admin_token, "QuoteLineItem",
                 f.obj({{"QuoteId", quote}, {"PricebookEntryId", laptop_entry}, {"Quantity", 2}, {"Discount", 10}}));
    f.api.create(f.admin_token, "QuoteLineItem",
                 f.obj({{"QuoteId", quote}, {"PricebookEntryId", support_entry}, {"Quantity", 1},
                        {"SubscriptionTermMonths", 12}}));

    // A draft quote can't become an order.
    auto early = f.api.post(kBase + "/actions/quotes/" + quote + "/createOrder", json::Value::object(), f.admin_token);
    CHECK_EQ(error_code(early), std::string("INVALID_STATUS"));
    f.api.patch(kBase + "/sobjects/Quote/" + quote, f.obj({{"Status", "Accepted"}}), f.admin_token);
    auto made = f.api.post(kBase + "/actions/quotes/" + quote + "/createOrder", f.obj({{"effectiveDate", "2027-01-01"}}),
                           f.admin_token);
    REQUIRE_EQ(made.status, 201);
    const std::string order = made.json.get_string("orderId");
    json::Value o = get(f, "Order", order);
    CHECK_EQ(o.get_string("Status"), std::string("Draft"));
    CHECK_EQ(o.get_string("AccountId"), acct);
    CHECK_EQ(o.get_string("QuoteId"), quote);
    CHECK_NEAR(o.get_double("TotalAmount"), get(f, "Quote", quote).get_double("TotalPrice"), 0.011);
    auto items = f.api.query("SELECT Name, ServiceDate, EndDate FROM OrderItem WHERE OrderId = '" + order +
                                 "' ORDER BY Name",
                             f.admin_token);
    REQUIRE_EQ(items.json.get_int("totalSize"), int64_t{2});
    CHECK_EQ(items.json.at("records")[1].get_string("EndDate"), std::string("2027-12-31"));  // Support, 12 months

    CHECK_EQ(f.api.post(kBase + "/actions/orders/" + order + "/activate", json::Value::object(), f.admin_token).status, 200);
    o = get(f, "Order", order);
    CHECK_EQ(o.get_string("Status"), std::string("Activated"));
    CHECK(!o.get_string("ActivatedDate").empty());
    // Activated orders are frozen, apart from their description.
    CHECK_EQ(error_code(f.api.patch(kBase + "/sobjects/Order/" + order, f.obj({{"EndDate", "2027-06-30"}}), f.admin_token)),
             std::string("ORDER_ACTIVATED"));
    CHECK_EQ(f.api.patch(kBase + "/sobjects/Order/" + order, f.obj({{"Description", "Shipped"}}), f.admin_token).status,
             204);
    auto add = f.api.post(kBase + "/sobjects/OrderItem",
                          f.obj({{"OrderId", order}, {"PricebookEntryId", laptop_entry}, {"Quantity", 1}}), f.admin_token);
    CHECK_EQ(error_code(add), std::string("ORDER_ACTIVATED"));
    CHECK_EQ(f.api.del(kBase + "/sobjects/Order/" + order, f.admin_token).status, 400);

    // An empty order can't be activated, nor created activated.
    const std::string empty = f.api.create(f.admin_token, "Order",
                                           f.obj({{"AccountId", acct}, {"EffectiveDate", "2027-01-01"}}));
    CHECK_EQ(f.api.post(kBase + "/actions/orders/" + empty + "/activate", json::Value::object(), f.admin_token).status, 400);
    CHECK_EQ(f.api.post(kBase + "/sobjects/Order",
                        f.obj({{"AccountId", acct}, {"EffectiveDate", "2027-01-01"}, {"Status", "Activated"}}),
                        f.admin_token)
                 .status,
             400);
    // The account can't be deleted while it has orders.
    CHECK_EQ(f.api.del(kBase + "/sobjects/Account/" + acct, f.admin_token).status, 400);
}

TEST(commerce, contracts_activate_and_renew) {
    Fixture f;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Initech"}}));
    const std::string c = f.api.create(f.admin_token, "Contract",
                                       f.obj({{"AccountId", acct}, {"StartDate", "2027-01-01"}, {"ContractTerm", 12}}));
    json::Value contract = get(f, "Contract", c);
    CHECK_EQ(contract.get_string("EndDate"), std::string("2027-12-31"));
    CHECK_EQ(contract.get_string("Status"), std::string("Draft"));
    CHECK_EQ(f.api.patch(kBase + "/sobjects/Contract/" + c, f.obj({{"ContractTerm", 0}}), f.admin_token).status, 400);
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Contract/" + c, f.obj({{"Status", "Activated"}}), f.admin_token).status,
               204);
    CHECK_EQ(error_code(f.api.patch(kBase + "/sobjects/Contract/" + c, f.obj({{"ContractTerm", 24}}), f.admin_token)),
             std::string("CONTRACT_ACTIVATED"));
    CHECK_EQ(f.api.del(kBase + "/sobjects/Contract/" + c, f.admin_token).status, 400);

    auto renewed = f.api.post(kBase + "/actions/contracts/" + c + "/renew", f.obj({{"contractTerm", 24}}), f.admin_token);
    REQUIRE_EQ(renewed.status, 201);
    const json::Value next = get(f, "Contract", renewed.json.get_string("contractId"));
    CHECK_EQ(next.get_string("StartDate"), std::string("2028-01-01"));
    CHECK_EQ(next.get_string("EndDate"), std::string("2029-12-31"));
    CHECK_EQ(next.get_string("RenewedFromContractId"), c);
    CHECK_EQ(next.get_string("Status"), std::string("Draft"));
    // Terminated contracts stay terminated.
    REQUIRE_EQ(f.api.patch(kBase + "/sobjects/Contract/" + c, f.obj({{"Status", "Terminated"}}), f.admin_token).status, 204);
    CHECK_EQ(f.api.patch(kBase + "/sobjects/Contract/" + c, f.obj({{"Status", "Activated"}}), f.admin_token).status, 400);
}

TEST(commerce, contract_expiry_notices_and_auto_renewal) {
    Fixture f;
    const std::string acct = f.api.create(f.admin_token, "Account", f.obj({{"Name", "Initech"}}));
    auto make = [&](int64_t start_offset_days, bool auto_renew, const char* notice) {
        json::Value v = f.obj({{"AccountId", acct}, {"StartDate", date_from_today(f, start_offset_days)},
                               {"ContractTerm", 12}, {"AutoRenew", auto_renew}});
        if (notice != nullptr) v.set("OwnerExpirationNotice", notice);
        const std::string id = f.api.create(f.admin_token, "Contract", v);
        f.api.patch(kBase + "/sobjects/Contract/" + id, f.obj({{"Status", "Activated"}}), f.admin_token);
        return id;
    };
    const std::string lapsed = make(-400, false, nullptr);
    const std::string renews = make(-400, true, nullptr);
    const std::string soon = make(-360, false, "30");  // ends in about 5 days
    const std::string later = make(-10, false, "30");

    f.api.app.run_maintenance();
    CHECK_EQ(get(f, "Contract", lapsed).get_string("Status"), std::string("Expired"));
    CHECK_EQ(get(f, "Contract", renews).get_string("Status"), std::string("Expired"));
    auto renewal = f.api.query("SELECT Id, Status FROM Contract WHERE RenewedFromContractId = '" + renews + "'",
                               f.admin_token);
    REQUIRE_EQ(renewal.json.get_int("totalSize"), int64_t{1});
    CHECK_EQ(renewal.json.at("records")[0].get_string("Status"), std::string("Activated"));
    CHECK(get(f, "Contract", soon).get_bool("ExpirationNoticeSent"));
    CHECK(!get(f, "Contract", later).get_bool("ExpirationNoticeSent", true));
    auto outbox = f.api.get(kBase + "/outbox", f.admin_token);
    CHECK(outbox.body.find("expires soon") != std::string::npos);

    // Running again changes nothing more: one notice, one renewal.
    f.api.app.run_maintenance();
    CHECK_EQ(f.api.query("SELECT Id FROM Contract WHERE RenewedFromContractId = '" + renews + "'", f.admin_token)
                 .json.get_int("totalSize"),
             int64_t{1});
}

TEST(commerce, quote_document_and_rep_access) {
    Fixture f;
    const auto [widget, widget_entry] = priced_product(f, "Widget <Pro>", 10);
    (void)widget;
    const std::string rep = testing::address("rep");
    f.api.create_user(f.admin_token, rep, "Rep", "Standard User", "Quoting2026x");
    const std::string token = f.api.login(rep, "Quoting2026x");
    // Reps read price books but don't edit them.
    CHECK_EQ(f.api.get(kBase + "/sobjects/PricebookEntry/" + widget_entry, token).status, 200);
    CHECK_EQ(f.api.patch(kBase + "/sobjects/PricebookEntry/" + widget_entry, f.obj({{"UnitPrice", 1}}), token).status, 403);

    const std::string acct = f.api.create(token, "Account", f.obj({{"Name", "Rep & Sons"}}));
    const std::string opp = opportunity(f, acct, token);
    const std::string quote = f.api.create(token, "Quote", f.obj({{"Name", "Rep quote"}, {"OpportunityId", opp}}));
    f.api.create(token, "QuoteLineItem", f.obj({{"QuoteId", quote}, {"PricebookEntryId", widget_entry}, {"Quantity", 3}}));
    auto doc = f.api.get(kBase + "/sobjects/Quote/" + quote + "/document", token);
    REQUIRE_EQ(doc.status, 200);
    CHECK(doc.headers.get("Content-Type").find("text/html") != std::string::npos);
    CHECK(doc.body.find("Widget &lt;Pro&gt;") != std::string::npos);  // escaped
    CHECK(doc.body.find("Rep &amp; Sons") != std::string::npos);
    CHECK(doc.body.find("30") != std::string::npos);
    auto saved = f.api.post(kBase + "/sobjects/Quote/" + quote + "/document", json::Value::object(), token);
    REQUIRE_EQ(saved.status, 201);
    auto body = f.api.get(kBase + "/sobjects/Attachment/" + saved.json.get_string("attachmentId") + "/body", token);
    CHECK_EQ(body.status, 200);
    CHECK(body.body.find("Rep quote") != std::string::npos);

    // Another rep can't see this quote (it follows the opportunity's sharing).
    const std::string other = testing::address("other");
    f.api.create_user(f.admin_token, other, "Other", "Standard User", "Quoting2026y");
    const std::string other_token = f.api.login(other, "Quoting2026y");
    CHECK_EQ(f.api.get(kBase + "/sobjects/Quote/" + quote, other_token).status, 404);
    CHECK_EQ(f.api.get(kBase + "/sobjects/Quote/" + quote + "/document", other_token).status, 404);
    CHECK_EQ(f.api.post(kBase + "/actions/quotes/" + quote + "/sync", json::Value::object(), other_token).status, 404);
}

TEST(commerce, older_orgs_are_upgraded) {
    Fixture f;
    auto org = f.api.app.registry().find(f.org_id);
    REQUIRE(org != nullptr);
    {
        // An org saved before quote-to-cash: no price book, no permissions or
        // org-wide defaults for the new objects.
        engine::OrgWriteLock lock(*org);
        org->db.erase("Pricebook2", org->standard_pricebook_id());
        security::Profile* standard = org->profiles.find_mut("00e000000000002AAA");
        standard->objects.erase("Quote");
        standard->objects["Order"] = security::ObjectPermissions::read_only();  // an admin's choice
        org->sharing.defaults.erase("Quote");
        org->upgrade_builtin_config();
    }
    engine::OrgReadLock lock(*org);
    CHECK(!org->standard_pricebook_id().empty());
    const security::Profile* standard = org->profiles.find("00e000000000002AAA");
    CHECK(standard->objects.at("Quote").create);
    CHECK(!standard->objects.at("Order").create);  // kept
    CHECK(org->sharing.default_for("Quote") == security::OrgDefault::ControlledByParent);
}
