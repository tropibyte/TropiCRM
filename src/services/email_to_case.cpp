// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "services/email_to_case.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

#include "engine/access.hpp"
#include "engine/records.hpp"
#include "engine/transaction.hpp"
#include "meta/codec.hpp"
#include "model/errors.hpp"
#include "services/smtp.hpp"
#include "util/crypto.hpp"
#include "util/log.hpp"
#include "util/strutil.hpp"
#include "util/time.hpp"

namespace tcrm::services {
namespace {

constexpr const char* kMetaKey = "emailToCase";
constexpr int kMaxMimeDepth = 8;
constexpr size_t kMaxBody = 131072;
constexpr size_t kMaxDescription = 32000;

// ---- text helpers ---------------------------------------------------------

void append_utf8(std::string* out, uint32_t cp) {
    if (cp < 0x80) {
        *out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        *out += static_cast<char>(0xC0 | (cp >> 6));
        *out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        *out += static_cast<char>(0xE0 | (cp >> 12));
        *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        *out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        *out += static_cast<char>(0xF0 | (cp >> 18));
        *out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        *out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

/// Valid UTF-8 out: each malformed byte becomes U+FFFD, NULs are dropped.
std::string sanitize_utf8(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        const auto c = static_cast<unsigned char>(in[i]);
        if (c == 0) {
            ++i;
            continue;
        }
        if (c < 0x80) {
            out += static_cast<char>(c);
            ++i;
            continue;
        }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) len = 2, cp = c & 0x1F;
        else if ((c & 0xF0) == 0xE0) len = 3, cp = c & 0x0F;
        else if ((c & 0xF8) == 0xF0) len = 4, cp = c & 0x07;
        bool ok = len > 0 && i + len <= in.size();
        for (size_t k = 1; ok && k < len; ++k) {
            const auto cc = static_cast<unsigned char>(in[i + k]);
            if ((cc & 0xC0) != 0x80) ok = false;
            else cp = (cp << 6) | (cc & 0x3F);
        }
        // No overlong forms, surrogates or values past U+10FFFF.
        if (ok && ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
                   cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))) {
            ok = false;
        }
        if (ok) {
            out.append(in.substr(i, len));
            i += len;
        } else {
            append_utf8(&out, 0xFFFD);
            ++i;
        }
    }
    return out;
}

/// Bytes in `charset` to UTF-8. Single-byte Western charsets are mapped as
/// Latin-1; anything else is taken as UTF-8 and cleaned.
std::string to_utf8(std::string_view bytes, const std::string& charset) {
    const std::string cs = str::to_lower(charset);
    if (cs == "iso-8859-1" || cs == "latin1" || cs == "iso-8859-15" || cs == "windows-1252" || cs == "cp1252") {
        std::string out;
        for (char c : bytes) {
            const auto u = static_cast<unsigned char>(c);
            if (u != 0) append_utf8(&out, u);
        }
        return out;
    }
    return sanitize_utf8(bytes);
}

/// Cuts to at most `max` bytes without splitting a UTF-8 sequence.
std::string truncate_utf8(std::string s, size_t max) {
    if (s.size() <= max) return s;
    size_t cut = max;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    s.resize(cut);
    return s;
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string decode_quoted_printable(std::string_view in, bool header) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        const char c = in[i];
        if (header && c == '_') {
            out += ' ';
        } else if (c == '=' && i + 1 < in.size()) {
            // Soft line break: "=" at the end of a line.
            if (in[i + 1] == '\n') {
                ++i;
                continue;
            }
            if (in[i + 1] == '\r' && i + 2 < in.size() && in[i + 2] == '\n') {
                i += 2;
                continue;
            }
            const int hi = i + 2 < in.size() ? hex_digit(in[i + 1]) : -1;
            const int lo = i + 2 < in.size() ? hex_digit(in[i + 2]) : -1;
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>(hi * 16 + lo);
                i += 2;
            } else {
                out += c;
            }
        } else {
            out += c;
        }
    }
    return out;
}

std::string decode_base64_lenient(std::string_view in) {
    std::string clean;
    clean.reserve(in.size());
    for (char c : in) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '+' || c == '/' || c == '=') clean += c;
    }
    while (clean.size() % 4 != 0) clean += '=';
    // Padding in the middle (two concatenated encodings) ends the data.
    const size_t pad = clean.find('=');
    if (pad != std::string::npos && pad + 2 < clean.size() && clean.find_first_not_of('=', pad) != std::string::npos) {
        clean.resize((pad + 3) / 4 * 4);
        while (clean.size() % 4 != 0) clean += '=';
    }
    std::string out;
    if (!crypto::base64_decode(clean, &out)) return {};
    return out;
}

/// RFC 2047: "=?charset?B|Q?text?=" words, with the whitespace between two
/// adjacent words dropped.
std::string decode_words(std::string_view v) {
    std::string out;
    size_t i = 0;
    bool last_was_word = false;
    while (i < v.size()) {
        const size_t start = v.find("=?", i);
        if (start == std::string_view::npos) {
            out.append(v.substr(i));
            break;
        }
        const size_t q1 = v.find('?', start + 2);
        const size_t q2 = q1 == std::string_view::npos ? q1 : v.find('?', q1 + 1);
        const size_t end = q2 == std::string_view::npos ? q2 : v.find("?=", q2 + 1);
        if (end == std::string_view::npos || q2 != q1 + 2) {
            out.append(v.substr(i, start + 2 - i));
            i = start + 2;
            last_was_word = false;
            continue;
        }
        std::string_view between = v.substr(i, start - i);
        if (!(last_was_word && str::trim(between).empty())) out.append(between);
        std::string charset(v.substr(start + 2, q1 - start - 2));
        if (const size_t star = charset.find('*'); star != std::string::npos) charset.resize(star);  // RFC 2231 language
        const char enc = static_cast<char>(std::toupper(static_cast<unsigned char>(v[q1 + 1])));
        const std::string_view text = v.substr(q2 + 1, end - q2 - 1);
        const std::string bytes = enc == 'B' ? decode_base64_lenient(text) : decode_quoted_printable(text, true);
        out += to_utf8(bytes, charset);
        i = end + 2;
        last_was_word = true;
    }
    return sanitize_utf8(out);
}

// ---- headers and MIME ----------------------------------------------------

struct Entity {
    std::vector<std::pair<std::string, std::string>> headers;  // lower-case name
    std::string_view body;

    std::string header(std::string_view name) const {
        for (const auto& [n, v] : headers) {
            if (n == name) return v;
        }
        return {};
    }
};

Entity split_entity(std::string_view raw) {
    Entity e;
    size_t pos = 0;
    std::string current_name;
    std::string current_value;
    auto flush = [&] {
        if (!current_name.empty()) e.headers.emplace_back(current_name, std::string(str::trim(current_value)));
        current_name.clear();
        current_value.clear();
    };
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string_view::npos) nl = raw.size();
        std::string_view line = raw.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        pos = nl + 1;
        if (line.empty()) {
            flush();
            e.body = pos <= raw.size() ? raw.substr(pos) : std::string_view();
            return e;
        }
        if (line.front() == ' ' || line.front() == '\t') {
            current_value += " ";
            current_value.append(str::trim(line));
            continue;
        }
        flush();
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) continue;  // not a header: skip it
        current_name = str::to_lower(str::trim(line.substr(0, colon)));
        current_value = std::string(line.substr(colon + 1));
    }
    flush();
    return e;  // headers only
}

/// "text/plain; charset=utf-8" -> "text/plain", with parameters looked up by
/// param().
std::string media_type(const std::string& content_type) {
    const size_t semi = content_type.find(';');
    return str::to_lower(str::trim(std::string_view(content_type).substr(0, semi)));
}

std::string param(const std::string& header, std::string_view name) {
    // Parameters after the first ';', each name=value or name="quoted;value".
    size_t i = header.find(';');
    while (i != std::string::npos && i < header.size()) {
        ++i;
        while (i < header.size() && (header[i] == ' ' || header[i] == '\t')) ++i;
        const size_t eq = header.find('=', i);
        if (eq == std::string::npos) break;
        const std::string key(str::trim(std::string_view(header).substr(i, eq - i)));
        size_t j = eq + 1;
        while (j < header.size() && (header[j] == ' ' || header[j] == '\t')) ++j;
        std::string value;
        if (j < header.size() && header[j] == '"') {
            ++j;
            while (j < header.size() && header[j] != '"') {
                if (header[j] == '\\' && j + 1 < header.size()) ++j;
                value += header[j++];
            }
            i = header.find(';', j);
        } else {
            const size_t semi = header.find(';', j);
            value = std::string(str::trim(std::string_view(header).substr(j, semi == std::string::npos ? std::string::npos : semi - j)));
            i = semi;
        }
        if (str::iequals(key, name)) return value;
    }
    return {};
}

std::string decode_body(const Entity& e) {
    const std::string cte = str::to_lower(e.header("content-transfer-encoding"));
    std::string bytes;
    if (cte == "base64") bytes = decode_base64_lenient(e.body);
    else if (cte == "quoted-printable") bytes = decode_quoted_printable(e.body, false);
    else bytes = std::string(e.body);
    std::string charset = param(e.header("content-type"), "charset");
    return to_utf8(bytes, charset);
}

std::string html_to_text(std::string_view html) {
    std::string out;
    size_t i = 0;
    while (i < html.size()) {
        const char c = html[i];
        if (c == '<') {
            const size_t close = html.find('>', i);
            if (close == std::string_view::npos) break;
            const std::string tag = str::to_lower(html.substr(i + 1, std::min<size_t>(close - i - 1, 10)));
            if (str::istarts_with(tag, "br") || str::istarts_with(tag, "/p") || str::istarts_with(tag, "/div") ||
                str::istarts_with(tag, "/li") || str::istarts_with(tag, "/tr") || str::istarts_with(tag, "/h")) {
                out += '\n';
            }
            // Skip what <style> and <script> hold.
            for (const char* skip : {"style", "script"}) {
                if (str::istarts_with(tag, skip)) {
                    const std::string end_tag = std::string("</") + skip;
                    size_t end = close;
                    while (end != std::string_view::npos && !str::istarts_with(html.substr(end), end_tag)) {
                        end = html.find('<', end + 1);
                    }
                    if (end != std::string_view::npos) {
                        const size_t gt = html.find('>', end);
                        i = gt == std::string_view::npos ? html.size() : gt;
                    } else {
                        i = html.size();
                    }
                }
            }
            if (i < close) i = close;
            ++i;
            continue;
        }
        if (c == '&') {
            static const std::pair<const char*, const char*> kEntities[] = {
                {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&#39;", "'"}, {"&apos;", "'"},
                {"&nbsp;", " "}};
            bool matched = false;
            for (const auto& [ent, rep] : kEntities) {
                if (str::istarts_with(html.substr(i), ent)) {
                    out += rep;
                    i += std::char_traits<char>::length(ent);
                    matched = true;
                    break;
                }
            }
            if (matched) continue;
        }
        out += c;
        ++i;
    }
    // Collapse runs of blank lines and trailing spaces.
    std::string clean;
    int newlines = 0;
    for (char c : out) {
        if (c == '\r') continue;
        if (c == '\n') {
            while (!clean.empty() && (clean.back() == ' ' || clean.back() == '\t')) clean.pop_back();
            if (++newlines > 2) continue;
        } else if (c != ' ' && c != '\t') {
            newlines = 0;
        }
        clean += c;
    }
    return std::string(str::trim(clean));
}

/// The best text in an entity: the first text/plain part, else the first
/// text/html part as text. Attachments are skipped.
void find_text(std::string_view raw, int depth, std::string* plain, std::string* html) {
    if (depth > kMaxMimeDepth || (!plain->empty())) return;
    const Entity e = split_entity(raw);
    const std::string ctype_header = e.header("content-type");
    const std::string type = ctype_header.empty() ? std::string("text/plain") : media_type(ctype_header);
    if (str::istarts_with(str::to_lower(e.header("content-disposition")), "attachment")) return;
    if (str::istarts_with(type, "multipart/")) {
        const std::string boundary = param(ctype_header, "boundary");
        if (boundary.empty()) return;
        const std::string delim = "--" + boundary;
        size_t pos = 0;
        // Each part runs from the line after one delimiter to the line
        // before the next.
        for (;;) {
            size_t start = e.body.find(delim, pos);
            if (start == std::string_view::npos) break;
            if (e.body.substr(start + delim.size(), 2) == "--") break;  // the closing delimiter
            const size_t line_end = e.body.find('\n', start);
            if (line_end == std::string_view::npos) break;
            const size_t next = e.body.find("\n" + delim, line_end);
            const size_t part_end = next == std::string_view::npos ? e.body.size() : next;
            std::string_view part = e.body.substr(line_end + 1, part_end - line_end - 1);
            if (!part.empty() && part.back() == '\r') part.remove_suffix(1);
            find_text(part, depth + 1, plain, html);
            if (!plain->empty() || next == std::string_view::npos) break;
            pos = next + 1;
        }
        return;
    }
    if (type == "message/rfc822") {
        find_text(e.body, depth + 1, plain, html);
        return;
    }
    if (type == "text/plain") {
        *plain = decode_body(e);
    } else if (type == "text/html" && html->empty()) {
        *html = html_to_text(decode_body(e));
    }
}

/// "Name <a@b>" / "a@b (Name)" / "a@b": the first mailbox of the list.
void parse_mailbox(const std::string& value, std::string* address, std::string* name) {
    const std::string decoded = decode_words(value);
    const size_t lt = decoded.find('<');
    const size_t gt = lt == std::string::npos ? lt : decoded.find('>', lt);
    if (lt != std::string::npos && gt != std::string::npos) {
        *address = std::string(str::trim(std::string_view(decoded).substr(lt + 1, gt - lt - 1)));
        std::string n(str::trim(std::string_view(decoded).substr(0, lt)));
        if (n.size() >= 2 && n.front() == '"' && n.back() == '"') n = n.substr(1, n.size() - 2);
        *name = n;
        return;
    }
    std::string v(str::trim(decoded));
    if (const size_t comma = v.find(','); comma != std::string::npos) v.resize(comma);
    if (const size_t paren = v.find('('); paren != std::string::npos) {
        const size_t close = v.find(')', paren);
        if (close != std::string::npos) *name = std::string(str::trim(std::string_view(v).substr(paren + 1, close - paren - 1)));
        v.resize(paren);
    }
    *address = std::string(str::trim(v));
}

std::vector<std::string> message_ids(const std::string& value) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (true) {
        const size_t lt = value.find('<', pos);
        if (lt == std::string::npos) break;
        const size_t gt = value.find('>', lt);
        if (gt == std::string::npos) break;
        std::string id = value.substr(lt, gt - lt + 1);
        if (id.size() > 2 && id.size() <= 255 && id.find_first_of(" \t\r\n") == std::string::npos) out.push_back(id);
        pos = gt + 1;
        if (out.size() >= 50) break;
    }
    return out;
}

// ---- records -------------------------------------------------------------

const meta::ObjectDef& object_of(const engine::Org& org, const char* name) {
    const meta::ObjectDef* obj = org.schema.object(name);
    if (obj == nullptr) throw errors::internal(std::string("missing standard object ") + name);
    return *obj;
}

/// Live records of `object` whose `field` equals `value` (exactly, or
/// ignoring case).
std::vector<const Record*> find_by(const engine::Org& org, const char* object, const char* field,
                                   const std::string& value, bool ignore_case) {
    std::vector<const Record*> out;
    const storage::Table* t = org.db.find_table(object);
    if (t == nullptr || value.empty()) return out;
    if (const storage::Index* idx = t->index(field); idx != nullptr && !ignore_case) {
        for (const std::string& id : idx->find(FieldValue::string(value))) {
            const Record* r = t->get(id);
            if (r != nullptr && !r->is_deleted() && r->text(field) == value) out.push_back(r);
        }
        return out;
    }
    for (const auto& [id, r] : t->rows()) {
        if (r.is_deleted()) continue;
        const std::string v = r.text(field);
        if (ignore_case ? str::iequals(v, value) : v == value) out.push_back(&r);
    }
    return out;
}

std::string first_admin(const engine::Org& org) {
    for (const auth::User& u : org.users.all()) {
        const security::Profile* p = org.profiles.find(u.profile_id);
        if (u.active && p != nullptr && p->modify_all_data) return u.id;
    }
    return {};
}

std::string thread_mac(const EmailToCaseSettings& s, const std::string& case_id) {
    return crypto::to_hex(crypto::hmac_sha256(s.thread_secret, case_id)).substr(0, 12);
}

/// The case a "[ref:<id>.<mac>]" token in the text names, if its MAC holds.
std::string case_from_token(const EmailToCaseSettings& s, std::string_view text) {
    size_t pos = 0;
    while ((pos = text.find("ref:", pos)) != std::string_view::npos) {
        pos += 4;
        size_t end = pos;
        while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '.')) ++end;
        const std::string_view token = text.substr(pos, end - pos);
        const size_t dot = token.find('.');
        if (dot == std::string_view::npos) continue;
        const std::string case_id(token.substr(0, dot));
        if (crypto::constant_time_equals(token.substr(dot + 1), thread_mac(s, case_id))) return case_id;
    }
    return {};
}

bool flag(const Record& r, const char* field) {
    const FieldValue& v = r.get(field);
    return v.kind() == ValueKind::Bool && v.as_bool();
}

json::Value text_or_null(const std::string& v) {
    return v.empty() ? json::Value() : json::Value(v);
}

}  // namespace

bool parse_email(std::string_view raw, ParsedEmail* out, std::string* error) {
    const Entity e = split_entity(raw);
    if (e.headers.empty()) {
        if (error) *error = "not an email message (no headers)";
        return false;
    }
    if (e.header("from").empty()) {
        if (error) *error = "the message has no From header";
        return false;
    }
    parse_mailbox(e.header("from"), &out->from_address, &out->from_name);
    out->to = truncate_utf8(decode_words(e.header("to")), 4000);
    out->cc = truncate_utf8(decode_words(e.header("cc")), 4000);
    out->subject = truncate_utf8(std::string(str::trim(decode_words(e.header("subject")))), 255);
    if (const auto ids = message_ids(e.header("message-id")); !ids.empty()) out->message_id = ids.front();
    if (const auto ids = message_ids(e.header("in-reply-to")); !ids.empty()) out->in_reply_to = ids.front();
    out->references = message_ids(e.header("references"));
    const std::string auto_submitted = str::to_lower(e.header("auto-submitted"));
    const std::string precedence = str::to_lower(e.header("precedence"));
    out->auto_generated = (!auto_submitted.empty() && auto_submitted != "no") || precedence == "bulk" ||
                          precedence == "junk" || precedence == "list" || precedence == "auto_reply" ||
                          !e.header("x-autoreply").empty() || !e.header("x-autorespond").empty() ||
                          str::istarts_with(out->from_address, "mailer-daemon@");
    std::string plain;
    std::string html;
    find_text(raw, 0, &plain, &html);
    std::string body = plain.empty() ? html : plain;
    body = str::replace_all(std::move(body), "\r\n", "\n");
    out->text_body = truncate_utf8(std::string(str::trim(body)), kMaxBody);
    return true;
}

json::Value EmailToCaseSettings::to_json(bool include_secrets) const {
    json::Value v = json::Value::object();
    v.set("enabled", enabled);
    v.set("reopenClosed", reopen_closed);
    v.set("defaultPriority", default_priority);
    v.set("defaultOwnerId", text_or_null(default_owner_id));
    if (include_secrets) {
        v.set("tokenSha256", token_sha256);
        v.set("threadSecret", thread_secret);
    } else {
        v.set("tokenSet", !token_sha256.empty());
    }
    return v;
}

EmailToCaseSettings EmailToCaseSettings::from_json(const json::Value& v) {
    EmailToCaseSettings s;
    s.enabled = v.get_bool("enabled");
    s.token_sha256 = v.get_string("tokenSha256");
    s.thread_secret = v.get_string("threadSecret");
    s.reopen_closed = v.get_bool("reopenClosed", true);
    s.default_priority = v.get_string("defaultPriority", "Medium");
    s.default_owner_id = v.get_string("defaultOwnerId");
    return s;
}

EmailToCaseSettings load_email_to_case(const engine::Org& org) {
    const json::Value* v = org.db.meta(kMetaKey);
    return v != nullptr && v->is_object() ? EmailToCaseSettings::from_json(*v) : EmailToCaseSettings{};
}

void store_email_to_case(engine::Org& org, const EmailToCaseSettings& s) {
    org.db.put_meta(kMetaKey, s.to_json(/*include_secrets=*/true));
}

std::string case_thread_token(const EmailToCaseSettings& s, const std::string& case_id) {
    return "ref:" + case_id + "." + thread_mac(s, case_id);
}

IntakeResult intake_email(engine::RecordService& records, const std::shared_ptr<engine::Org>& org_ptr,
                          const std::string& token, const ParsedEmail& m) {
    engine::Org& org = *org_ptr;
    engine::AtomicScope scope(org, records.real_hooks());
    const EmailToCaseSettings settings = load_email_to_case(org);
    // The same answer for "off" and "wrong token", so the endpoint doesn't
    // reveal which orgs use it.
    if (!settings.enabled || settings.token_sha256.empty() || token.empty() ||
        !crypto::constant_time_equals(crypto::to_hex(crypto::sha256(token)), settings.token_sha256)) {
        throw ApiError(401, "INVALID_EMAIL_TOKEN", "Email-to-Case is off for this org, or the token is wrong");
    }
    const meta::ObjectDef& case_obj = object_of(org, "Case");
    const meta::ObjectDef& email_obj = object_of(org, "EmailMessage");
    IntakeResult result;

    // Gateways retry: the same Message-ID is filed once.
    if (!m.message_id.empty()) {
        for (const Record* e : find_by(org, "EmailMessage", "MessageIdentifier", m.message_id, false)) {
            if (!flag(*e, "Incoming")) continue;
            result.case_id = e->text("ParentId");
            result.email_message_id = e->id;
            result.duplicate = true;
            scope.commit();
            return result;
        }
    }

    // Thread it: a valid token in the subject or body, else a Message-ID it
    // answers that belongs to one of the org's case emails.
    std::string case_id = case_from_token(settings, m.subject);
    if (case_id.empty()) case_id = case_from_token(settings, m.text_body);
    if (case_id.empty()) {
        std::vector<std::string> answered = m.references;
        if (!m.in_reply_to.empty()) answered.insert(answered.begin(), m.in_reply_to);
        for (auto id = answered.rbegin(); id != answered.rend() && case_id.empty(); ++id) {
            for (const Record* e : find_by(org, "EmailMessage", "MessageIdentifier", *id, false)) {
                case_id = e->text("ParentId");
                break;
            }
        }
    }
    const storage::Table* cases = org.db.find_table("Case");
    const Record* existing = case_id.empty() || cases == nullptr ? nullptr : cases->get(case_id);
    if (existing != nullptr && existing->is_deleted()) existing = nullptr;

    if (existing == nullptr && m.auto_generated) {
        // An out-of-office or bounce with no thread would open a case, whose
        // acknowledgement could start a mail loop.
        result.ignored = true;
        scope.commit();
        return result;
    }

    const bool from_valid = meta::is_valid_email(m.from_address) && m.from_address.size() <= 80;
    std::string owner = settings.default_owner_id;
    if (owner.empty() || org.users.find(owner) == nullptr) owner = first_admin(org);
    const engine::Principal system = engine::Principal::system_for(org_ptr, owner);

    if (existing == nullptr) {
        json::Value fields = json::Value::object();
        fields.set("Subject", m.subject.empty() ? std::string("(no subject)") : m.subject);
        fields.set("Description", text_or_null(truncate_utf8(m.text_body, kMaxDescription)));
        fields.set("Origin", "Email");
        fields.set("Priority", settings.default_priority);
        if (from_valid) fields.set("SuppliedEmail", m.from_address);
        if (!m.from_name.empty()) fields.set("SuppliedName", truncate_utf8(m.from_name, 80));
        // A sender who is exactly one contact gets the case linked to them.
        const auto contacts = find_by(org, "Contact", "Email", m.from_address, true);
        if (from_valid && contacts.size() == 1) {
            fields.set("ContactId", contacts.front()->id);
            if (!contacts.front()->text("AccountId").empty()) fields.set("AccountId", contacts.front()->text("AccountId"));
        }
        if (!settings.default_owner_id.empty() && org.users.find(settings.default_owner_id) != nullptr) {
            fields.set("OwnerId", settings.default_owner_id);
        }
        engine::SaveOptions opts;
        opts.allow_duplicates = true;
        const Record created = records.create_locked(org, system, case_obj, fields, opts);
        result.case_id = created.id;
        result.created_case = true;
    } else {
        result.case_id = existing->id;
        const Record current = *existing;
        if (settings.reopen_closed && flag(current, "IsClosed")) {
            json::Value upd = json::Value::object();
            upd.set("Status", "Working");
            records.update_locked(org, system, case_obj, current.id, upd, engine::SaveOptions{});
            result.reopened = true;
        }
        // The case owner hears about the reply (or, for a queue, its members).
        if (records.hooks() != nullptr) {
            const std::string number = current.text("CaseNumber");
            for (const std::string& user : org.owner_recipients(current.owner_id())) {
                if (org.users.find(user) == nullptr) continue;
                records.hooks()->email(org, user, "New email on case " + number + ": " + m.subject,
                                       "From: " + m.from_address + "\n\n" + truncate_utf8(m.text_body, 4000));
            }
        }
    }

    json::Value email = json::Value::object();
    email.set("ParentId", result.case_id);
    email.set("Subject", text_or_null(m.subject));
    email.set("TextBody", text_or_null(m.text_body));
    if (from_valid) email.set("FromAddress", m.from_address);
    email.set("FromName", text_or_null(truncate_utf8(from_valid ? m.from_name : m.from_address, 255)));
    email.set("ToAddress", text_or_null(m.to));
    email.set("CcAddress", text_or_null(m.cc));
    email.set("Incoming", true);
    email.set("Status", "New");
    email.set("MessageDate", timeutil::format_datetime(timeutil::now_ms()));
    email.set("MessageIdentifier", text_or_null(m.message_id));
    email.set("InReplyTo", text_or_null(m.in_reply_to));
    email.set("References", text_or_null(truncate_utf8(str::join(m.references, " "), 4000)));
    engine::SaveOptions opts;
    opts.allow_duplicates = true;
    result.email_message_id = records.create_locked(org, system, email_obj, email, opts).id;
    scope.commit();
    log::info("email2case", org.id(), ": ", result.created_case ? "opened case " : "threaded onto case ",
              result.case_id);
    return result;
}

std::string send_case_email(engine::RecordService& records, Outbox& outbox, const engine::Principal& who,
                            const std::string& case_id, const json::Value& body, const std::string& from_address) {
    engine::Org& org = *who.org;
    OutgoingEmail mail;
    std::string email_id;
    {
        engine::AtomicScope scope(org, records.real_hooks());
        const meta::ObjectDef& case_obj = object_of(org, "Case");
        const meta::ObjectDef& email_obj = object_of(org, "EmailMessage");
        engine::AccessChecker access(org, who);
        const storage::Table* cases = org.db.find_table("Case");
        const Record* c = cases ? cases->get(case_id) : nullptr;
        if (c == nullptr || c->is_deleted() || !access.can_read(case_obj, *c)) {
            throw errors::not_found("No such Case: " + case_id);
        }
        if (!access.can_edit(case_obj, *c)) throw errors::forbidden("Sending email from a case needs edit access to it");
        access.require_object(email_obj, engine::ObjectOp::Create);
        const Record kase = *c;

        // To: given, else the contact's email, else the address the case
        // came from.
        std::string to(str::trim(body.get_string("to")));
        if (to.empty() && !kase.text("ContactId").empty()) {
            if (const storage::Table* t = org.db.find_table("Contact")) {
                if (const Record* contact = t->get(kase.text("ContactId")); contact && !contact->is_deleted()) {
                    to = contact->text("Email");
                }
            }
        }
        if (to.empty()) to = kase.text("SuppliedEmail");
        if (!valid_mail_address(to) || !meta::is_valid_email(to)) {
            throw errors::invalid_field("to", to.empty() ? "The case has no email address to reply to"
                                                         : "Invalid email address: " + to);
        }
        const std::string text = body.get_string("body");
        if (text.empty()) throw errors::invalid_field("body", "body is required");
        if (text.size() > kMaxBody) throw errors::invalid_field("body", "body is too long");

        // Thread onto the last message received on the case.
        std::string in_reply_to;
        std::string references;
        std::string last_subject = kase.text("Subject");
        int64_t latest = -1;
        std::string latest_id;
        for (const Record* e : find_by(org, "EmailMessage", "ParentId", kase.id, false)) {
            if (!flag(*e, "Incoming")) continue;
            const FieldValue& when = e->get("MessageDate");
            const int64_t at = when.kind() == ValueKind::DateTime ? when.as_datetime() : 0;
            if (at < latest || (at == latest && e->id < latest_id)) continue;
            latest = at;
            latest_id = e->id;
            in_reply_to = e->text("MessageIdentifier");
            references = e->text("References");
            if (!e->text("Subject").empty()) last_subject = e->text("Subject");
        }
        if (!in_reply_to.empty()) references = std::string(str::trim(references + " " + in_reply_to));

        EmailToCaseSettings settings = load_email_to_case(org);
        if (settings.thread_secret.empty()) {
            settings.thread_secret = crypto::random_token(32);
            store_email_to_case(org, settings);
        }
        const std::string ref = "[" + case_thread_token(settings, kase.id) + "]";
        std::string subject(str::trim(body.get_string("subject")));
        if (subject.empty()) {
            subject = str::istarts_with(last_subject, "re:") ? last_subject : "Re: " + last_subject;
        }
        if (subject.find(ref) == std::string::npos) subject = truncate_utf8(subject, 255 - ref.size() - 1) + " " + ref;

        mail.id = crypto::to_hex(crypto::random_bytes(12));
        mail.org_id = org.id();
        mail.to_address = to;
        mail.subject = subject;
        mail.body = text + "\n\n" + ref + "\n";
        mail.in_reply_to = in_reply_to;
        mail.references = truncate_utf8(references, 3900);

        json::Value email = json::Value::object();
        email.set("ParentId", kase.id);
        email.set("Subject", subject);
        email.set("TextBody", mail.body);
        if (meta::is_valid_email(from_address)) email.set("FromAddress", from_address);
        email.set("FromName", text_or_null(who.username));
        email.set("ToAddress", to);
        email.set("Incoming", false);
        email.set("Status", "Sent");
        email.set("MessageDate", timeutil::format_datetime(timeutil::now_ms()));
        email.set("MessageIdentifier", smtp_message_id(mail.id, from_address));
        email.set("InReplyTo", text_or_null(in_reply_to));
        email.set("References", text_or_null(mail.references));
        email_id = records.create_locked(org, who, email_obj, email, engine::SaveOptions{}).id;
        scope.commit();
    }
    // Queued only once the record is committed.
    outbox.send(std::move(mail));
    return email_id;
}

}  // namespace tcrm::services
