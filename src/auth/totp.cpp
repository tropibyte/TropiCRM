// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "auth/totp.hpp"

#include <algorithm>
#include <cctype>

#include "auth/user.hpp"
#include "util/crypto.hpp"
#include "util/strutil.hpp"
#include "util/url.hpp"

namespace tcrm::auth {
namespace {

/// Recovery codes as typed: lower case, no separators or spaces.
std::string normalize_recovery(std::string_view code) {
    std::string out;
    for (char c : code) {
        if (std::isalnum(static_cast<unsigned char>(c))) out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

}  // namespace

std::string totp_code(std::string_view secret, int64_t step) {
    std::string counter(8, '\0');
    for (int i = 7; i >= 0; --i) {
        counter[static_cast<size_t>(i)] = static_cast<char>(step & 0xFF);
        step >>= 8;
    }
    const std::string mac = crypto::hmac_sha1(secret, counter);
    const int offset = mac[19] & 0x0F;
    const uint32_t bin = ((static_cast<uint32_t>(static_cast<unsigned char>(mac[offset])) & 0x7F) << 24) |
                         (static_cast<uint32_t>(static_cast<unsigned char>(mac[offset + 1])) << 16) |
                         (static_cast<uint32_t>(static_cast<unsigned char>(mac[offset + 2])) << 8) |
                         static_cast<uint32_t>(static_cast<unsigned char>(mac[offset + 3]));
    return str::zero_pad(static_cast<int64_t>(bin % 1000000), 6);
}

int64_t totp_match(std::string_view secret, std::string_view code, int64_t now_ms, int window) {
    std::string digits;
    for (char c : code) {
        if (c != ' ') digits += c;
    }
    if (digits.size() != 6 || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return -1;
    }
    const int64_t now_step = now_ms / kTotpStepMs;
    int64_t found = -1;
    // Every candidate is computed and compared in constant time, so timing
    // doesn't tell which step (if any) matched.
    for (int64_t s = now_step - window; s <= now_step + window; ++s) {
        if (crypto::constant_time_equals(totp_code(secret, s), digits) && found < 0) found = s;
    }
    return found;
}

std::string new_totp_secret_base32() {
    return crypto::base32_encode(crypto::random_bytes(20));
}

std::string otpauth_url(const std::string& issuer, const std::string& account, const std::string& secret_base32) {
    return "otpauth://totp/" + url::percent_encode(issuer) + ":" + url::percent_encode(account) +
           "?secret=" + secret_base32 + "&issuer=" + url::percent_encode(issuer) +
           "&algorithm=SHA1&digits=6&period=30";
}

std::vector<std::string> new_recovery_codes(std::vector<std::string>* hashes) {
    static const char* kAlphabet = "abcdefghjkmnpqrstuvwxyz23456789";  // no 0/o, 1/l/i
    std::vector<std::string> codes;
    hashes->clear();
    for (int i = 0; i < 10; ++i) {
        const std::string random = crypto::random_bytes(12);
        std::string code;
        for (size_t j = 0; j < random.size(); ++j) {
            if (j > 0 && j % 4 == 0) code += '-';
            code += kAlphabet[static_cast<unsigned char>(random[j]) % 31];
        }
        hashes->push_back(crypto::to_hex(crypto::sha256(normalize_recovery(code))));
        codes.push_back(code);
    }
    return codes;
}

bool consume_second_factor(User* user, std::string_view code, int64_t now_ms) {
    std::string secret;
    if (user->mfa_enabled && crypto::base32_decode(user->mfa_secret, &secret)) {
        const int64_t step = totp_match(secret, code, now_ms);
        if (step >= 0 && step > user->mfa_last_step) {
            user->mfa_last_step = step;
            return true;
        }
    }
    const std::string normalized = normalize_recovery(code);
    if (normalized.size() < 12) return false;
    const std::string hash = crypto::to_hex(crypto::sha256(normalized));
    for (auto it = user->mfa_recovery_hashes.begin(); it != user->mfa_recovery_hashes.end(); ++it) {
        if (crypto::constant_time_equals(*it, hash)) {
            user->mfa_recovery_hashes.erase(it);
            return true;
        }
    }
    return false;
}

}  // namespace tcrm::auth
