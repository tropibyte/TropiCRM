// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Quote-to-cash: the processes that move a deal from quote to order to
// contract. The objects themselves (Pricebook2, PricebookEntry, Quote,
// QuoteLineItem, Order, OrderItem, Contract) are standard objects; their
// field rules live in behaviors.cpp.

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "engine/access.hpp"
#include "engine/record_service.hpp"

namespace tcrm::engine {

struct QuoteSyncResult {
    std::string opportunity_id;
    size_t lines = 0;
};

/// Makes a quote the opportunity's synced quote: the opportunity's products
/// are replaced by the quote's lines, its price book and amount follow the
/// quote, and the quote is marked IsSyncing (any other quote of the
/// opportunity stops syncing). Needs edit access to the opportunity.
QuoteSyncResult sync_quote(RecordService& records, const Principal& who, const std::string& quote_id);

/// Creates a Draft order from an Approved or Accepted quote, one order product
/// per quote line. `effective_date` is YYYY-MM-DD; empty means today in the
/// org's time zone. Subscription lines get an end date from their term.
/// Returns the order id.
std::string create_order_from_quote(RecordService& records, const Principal& who, const std::string& quote_id,
                                    const std::string& effective_date);

/// Activates a Draft order that has products.
void activate_order(RecordService& records, const Principal& who, const std::string& order_id);

/// Creates the next contract after an Activated or Expired one: same account
/// and terms, starting the day after it ends, `term_months` long (0 = the
/// same term). Returns the new contract's id (a Draft).
std::string renew_contract(RecordService& records, const Principal& who, const std::string& contract_id,
                           int64_t term_months);

/// The quote as a self-contained HTML document: header, lines and totals.
/// The caller holds the org's lock; throws NOT_FOUND unless `who` can read it.
std::string render_quote_document(const Org& org, const Principal& who, const std::string& quote_id);

/// Daily contract housekeeping for one org: sends the owner's expiration
/// notice when a contract enters its notice period, and expires activated
/// contracts past their end date -- renewing (and activating) the ones set
/// to renew automatically. Returns how many contracts changed.
size_t run_contract_maintenance(RecordService& records, const std::shared_ptr<Org>& org, int64_t now_ms);

}  // namespace tcrm::engine
