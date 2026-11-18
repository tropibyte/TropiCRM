// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#pragma once

#include <bitset>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace tcrm::regex {

/// A regular expression matched in time linear in the input and without
/// recursion (a Pike VM over a compiled program). std::regex, which formulas
/// used before, backtracks and recurses once per character: a long field
/// value overflowed the stack and killed the server, and some patterns took
/// exponential time.
///
/// The syntax is the commonly used part of ECMAScript: literals and escaped
/// punctuation, `.`, classes (`[a-z]`, `[^...]`), `\d \D \w \W \s \S`,
/// `\t \n \r \f \v \0 \xHH`, groups `(...)` and `(?:...)`, alternation `|`,
/// quantifiers `* + ? {n} {n,} {n,m}` (a trailing `?` is accepted), and the
/// assertions `^ $ \b \B`. Backreferences and lookaround can't be matched in
/// linear time and are rejected. Matching is on bytes.
class Regex {
public:
    static constexpr size_t kMaxPatternLength = 1000;
    static constexpr size_t kMaxProgramSize = 2000;

    /// Compiles `pattern`; on failure returns false with a message in `error`.
    static bool compile(std::string_view pattern, Regex* out, std::string* error);

    /// True when the whole of `text` matches.
    bool full_match(std::string_view text) const;

private:
    struct Inst {
        enum class Op { Chars, Split, Jump, LineStart, LineEnd, WordBoundary, NotWordBoundary, Match };
        Op op = Op::Match;
        std::bitset<256> chars;  // Chars
        size_t x = 0;            // Split, Jump
        size_t y = 0;            // Split
    };
    friend class Compiler;

    std::vector<Inst> prog_;
};

}  // namespace tcrm::regex
