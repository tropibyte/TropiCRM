// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Time-based one-time passwords (RFC 6238: HMAC-SHA1, 6 digits, 30-second
// steps), as authenticator apps compute them, and the multi-factor state
// kept on a user.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tcrm::auth {

struct User;

constexpr int64_t kTotpStepMs = 30 * 1000;

/// The 6-digit code for a raw secret at a time step (ms / 30 s).
std::string totp_code(std::string_view secret, int64_t step);

/// The time step whose code `code` is, within `window` steps either side of
/// `now_ms` (for clock drift), or -1.
int64_t totp_match(std::string_view secret, std::string_view code, int64_t now_ms, int window = 1);

/// A new random secret (20 bytes, as base32 for the user to scan or type).
std::string new_totp_secret_base32();

/// otpauth:// URL that authenticator apps read from a QR code.
std::string otpauth_url(const std::string& issuer, const std::string& account, const std::string& secret_base32);

/// Ten single-use recovery codes ("abcd-efgh-jkmn"); `hashes` receives
/// what's stored (SHA-256 hex of each, normalized).
std::vector<std::string> new_recovery_codes(std::vector<std::string>* hashes);

/// Checks a second factor for `user` and uses it up: a TOTP code for a step
/// after the last one accepted (so a code can't be replayed), or an unused
/// recovery code. The caller saves the user. False if neither.
bool consume_second_factor(User* user, std::string_view code, int64_t now_ms);

}  // namespace tcrm::auth
