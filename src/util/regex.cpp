// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "util/regex.hpp"

#include <memory>
#include <stdexcept>

namespace tcrm::regex {
namespace {

constexpr size_t kMaxNesting = 50;
constexpr int kMaxRepeat = 1000;
constexpr int kUnbounded = -1;

using CharSet = std::bitset<256>;

struct Node {
    enum class Kind { Chars, Concat, Alt, Repeat, LineStart, LineEnd, WordBoundary, NotWordBoundary };
    Kind kind = Kind::Concat;
    CharSet chars;
    std::vector<std::unique_ptr<Node>> kids;
    int min = 0;
    int max = 0;  // kUnbounded for no upper bound
};
using NodePtr = std::unique_ptr<Node>;

struct SyntaxError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

CharSet range(unsigned char from, unsigned char to) {
    CharSet s;
    for (unsigned c = from; c <= to; ++c) s.set(c);
    return s;
}

CharSet digits() { return range('0', '9'); }
CharSet word() { return range('a', 'z') | range('A', 'Z') | digits() | range('_', '_'); }
CharSet space() {
    CharSet s;
    for (char c : {' ', '\t', '\n', '\v', '\f', '\r'}) s.set(static_cast<unsigned char>(c));
    return s;
}

bool is_word_byte(int c) {
    return c >= 0 && word().test(static_cast<size_t>(c));
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

class Parser {
public:
    explicit Parser(std::string_view p) : p_(p) {}

    NodePtr parse() {
        NodePtr n = alternation(0);
        if (i_ != p_.size()) throw SyntaxError("unmatched ')'");
        return n;
    }

private:
    bool done() const { return i_ >= p_.size(); }
    char peek() const { return p_[i_]; }

    NodePtr make(Node::Kind k) {
        auto n = std::make_unique<Node>();
        n->kind = k;
        return n;
    }
    NodePtr chars(const CharSet& s) {
        NodePtr n = make(Node::Kind::Chars);
        n->chars = s;
        return n;
    }

    NodePtr alternation(size_t depth) {
        if (depth > kMaxNesting) throw SyntaxError("too deeply nested");
        NodePtr first = concatenation(depth);
        if (done() || peek() != '|') return first;
        NodePtr alt = make(Node::Kind::Alt);
        alt->kids.push_back(std::move(first));
        while (!done() && peek() == '|') {
            ++i_;
            alt->kids.push_back(concatenation(depth));
        }
        return alt;
    }

    NodePtr concatenation(size_t depth) {
        NodePtr seq = make(Node::Kind::Concat);
        while (!done() && peek() != '|' && peek() != ')') seq->kids.push_back(repetition(depth));
        return seq;
    }

    /// Parses {n}, {n,} or {n,m} at i_. Returns false (consuming nothing) if
    /// the brace isn't a quantifier; it is then a literal '{'.
    bool brace_quantifier(int* min, int* max) {
        size_t j = i_ + 1;
        auto number = [&](int* out) {
            const size_t start = j;
            long v = 0;
            while (j < p_.size() && p_[j] >= '0' && p_[j] <= '9') {
                v = v * 10 + (p_[j] - '0');
                if (v > kMaxRepeat) throw SyntaxError("repeat count is too large");
                ++j;
            }
            *out = static_cast<int>(v);
            return j > start;
        };
        if (!number(min)) return false;
        if (j < p_.size() && p_[j] == '}') {
            *max = *min;
        } else if (j < p_.size() && p_[j] == ',') {
            ++j;
            if (j < p_.size() && p_[j] == '}') {
                *max = kUnbounded;
            } else if (!number(max) || j >= p_.size() || p_[j] != '}') {
                return false;
            }
        } else {
            return false;
        }
        if (*max != kUnbounded && *max < *min) throw SyntaxError("numbers out of order in {} quantifier");
        i_ = j + 1;
        return true;
    }

    NodePtr repetition(size_t depth) {
        NodePtr atom_node = atom(depth);
        bool repeated = false;
        while (!done()) {
            int min = 0, max = 0;
            const char c = peek();
            if (c == '*') {
                min = 0, max = kUnbounded, ++i_;
            } else if (c == '+') {
                min = 1, max = kUnbounded, ++i_;
            } else if (c == '?') {
                min = 0, max = 1, ++i_;
            } else if (c == '{' && brace_quantifier(&min, &max)) {
            } else {
                break;
            }
            if (repeated) throw SyntaxError("nothing to repeat");
            repeated = true;
            if (!done() && peek() == '?') ++i_;  // lazy: same result for a whole-text match
            if (atom_node->kind == Node::Kind::LineStart || atom_node->kind == Node::Kind::LineEnd ||
                atom_node->kind == Node::Kind::WordBoundary || atom_node->kind == Node::Kind::NotWordBoundary) {
                throw SyntaxError("nothing to repeat");
            }
            NodePtr rep = make(Node::Kind::Repeat);
            rep->min = min;
            rep->max = max;
            rep->kids.push_back(std::move(atom_node));
            atom_node = std::move(rep);
        }
        return atom_node;
    }

    /// An escape outside a class; `in_class` changes what \b means.
    CharSet escape(bool in_class, Node::Kind* assertion) {
        if (done()) throw SyntaxError("\\ at end of pattern");
        const char c = p_[i_++];
        switch (c) {
            case 'd': return digits();
            case 'D': return ~digits();
            case 'w': return word();
            case 'W': return ~word();
            case 's': return space();
            case 'S': return ~space();
            case 't': return range('\t', '\t');
            case 'n': return range('\n', '\n');
            case 'r': return range('\r', '\r');
            case 'f': return range('\f', '\f');
            case 'v': return range('\v', '\v');
            case '0':
                if (!done() && peek() >= '0' && peek() <= '9') throw SyntaxError("octal escapes are not supported");
                return range(0, 0);
            case 'x': {
                if (i_ + 2 > p_.size() || hex_value(p_[i_]) < 0 || hex_value(p_[i_ + 1]) < 0) {
                    throw SyntaxError("\\x needs two hex digits");
                }
                const auto v = static_cast<unsigned char>(hex_value(p_[i_]) * 16 + hex_value(p_[i_ + 1]));
                i_ += 2;
                return range(v, v);
            }
            case 'b':
                if (in_class) return range('\b', '\b');
                *assertion = Node::Kind::WordBoundary;
                return {};
            case 'B':
                if (in_class) throw SyntaxError("\\B in a character class");
                *assertion = Node::Kind::NotWordBoundary;
                return {};
            default:
                if (c >= '1' && c <= '9') throw SyntaxError("backreferences are not supported");
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
                    throw SyntaxError(std::string("unsupported escape \\") + c);
                }
                return range(static_cast<unsigned char>(c), static_cast<unsigned char>(c));
        }
    }

    NodePtr char_class() {
        // At the character after '['.
        bool negate = false;
        if (!done() && peek() == '^') {
            negate = true;
            ++i_;
        }
        CharSet set;
        while (true) {
            if (done()) throw SyntaxError("missing ]");
            if (peek() == ']') {
                ++i_;
                break;
            }
            // One endpoint: a single byte, or a class escape (then no range).
            auto endpoint = [&](bool* single, unsigned char* byte) -> CharSet {
                if (peek() == '\\') {
                    ++i_;
                    Node::Kind unused;
                    const CharSet s = escape(true, &unused);
                    *single = s.count() == 1;
                    if (*single) {
                        for (unsigned c = 0; c < 256; ++c) {
                            if (s.test(c)) *byte = static_cast<unsigned char>(c);
                        }
                    }
                    return s;
                }
                *single = true;
                *byte = static_cast<unsigned char>(p_[i_++]);
                return range(*byte, *byte);
            };
            bool single_lo = false;
            unsigned char lo = 0;
            const CharSet first = endpoint(&single_lo, &lo);
            if (single_lo && i_ + 1 < p_.size() && peek() == '-' && p_[i_ + 1] != ']') {
                ++i_;
                bool single_hi = false;
                unsigned char hi = 0;
                const CharSet second = endpoint(&single_hi, &hi);
                if (!single_hi) throw SyntaxError("invalid range in character class");
                if (hi < lo) throw SyntaxError("range out of order in character class");
                set |= range(lo, hi);
                (void)second;
            } else {
                set |= first;
            }
        }
        return chars(negate ? ~set : set);
    }

    NodePtr atom(size_t depth) {
        const char c = p_[i_++];
        switch (c) {
            case '(': {
                if (!done() && peek() == '?') {
                    if (i_ + 1 < p_.size() && p_[i_ + 1] == ':') {
                        i_ += 2;
                    } else {
                        throw SyntaxError("lookaround and named groups are not supported");
                    }
                }
                NodePtr inner = alternation(depth + 1);
                if (done() || peek() != ')') throw SyntaxError("missing )");
                ++i_;
                return inner;
            }
            case ')': throw SyntaxError("unmatched ')'");
            case '[': return char_class();
            case '.': return chars(~(range('\n', '\n') | range('\r', '\r')));
            case '^': return make(Node::Kind::LineStart);
            case '$': return make(Node::Kind::LineEnd);
            case '*':
            case '+':
            case '?': throw SyntaxError("nothing to repeat");
            case '\\': {
                Node::Kind assertion = Node::Kind::Chars;
                const CharSet s = escape(false, &assertion);
                if (assertion != Node::Kind::Chars) return make(assertion);
                return chars(s);
            }
            default: return chars(range(static_cast<unsigned char>(c), static_cast<unsigned char>(c)));
        }
    }

    std::string_view p_;
    size_t i_ = 0;
};

}  // namespace

class Compiler {
public:
    explicit Compiler(std::vector<Regex::Inst>* prog) : prog_(*prog) {}

    void emit(const Node& n) {
        using Op = Regex::Inst::Op;
        switch (n.kind) {
            case Node::Kind::Chars: {
                Regex::Inst& in = push(Op::Chars);
                in.chars = n.chars;
                break;
            }
            case Node::Kind::LineStart: push(Op::LineStart); break;
            case Node::Kind::LineEnd: push(Op::LineEnd); break;
            case Node::Kind::WordBoundary: push(Op::WordBoundary); break;
            case Node::Kind::NotWordBoundary: push(Op::NotWordBoundary); break;
            case Node::Kind::Concat:
                for (const NodePtr& k : n.kids) emit(*k);
                break;
            case Node::Kind::Alt: {
                // split L1, next; L1: a; jmp end; next: split L2, next2; ...
                std::vector<size_t> jumps;
                for (size_t k = 0; k + 1 < n.kids.size(); ++k) {
                    const size_t split = index(push(Op::Split));
                    prog_[split].x = prog_.size();
                    emit(*n.kids[k]);
                    jumps.push_back(index(push(Op::Jump)));
                    prog_[split].y = prog_.size();
                }
                emit(*n.kids.back());
                for (size_t j : jumps) prog_[j].x = prog_.size();
                break;
            }
            case Node::Kind::Repeat: {
                const Node& body = *n.kids[0];
                for (int k = 0; k < n.min; ++k) emit(body);
                if (n.max == kUnbounded) {
                    // L: split body, end; body; jmp L; end:
                    const size_t loop = index(push(Op::Split));
                    prog_[loop].x = prog_.size();
                    emit(body);
                    Regex::Inst& back = push(Op::Jump);
                    back.x = loop;
                    prog_[loop].y = prog_.size();
                } else {
                    // Each optional copy may be skipped straight to the end.
                    std::vector<size_t> skips;
                    for (int k = n.min; k < n.max; ++k) {
                        const size_t split = index(push(Op::Split));
                        prog_[split].x = prog_.size();
                        skips.push_back(split);
                        emit(body);
                    }
                    for (size_t s : skips) prog_[s].y = prog_.size();
                }
                break;
            }
        }
    }

private:
    Regex::Inst& push(Regex::Inst::Op op) {
        if (prog_.size() >= Regex::kMaxProgramSize) throw SyntaxError("pattern is too complex");
        prog_.emplace_back();
        prog_.back().op = op;
        return prog_.back();
    }
    size_t index(const Regex::Inst& in) const { return static_cast<size_t>(&in - prog_.data()); }

    std::vector<Regex::Inst>& prog_;
};

bool Regex::compile(std::string_view pattern, Regex* out, std::string* error) {
    if (pattern.size() > kMaxPatternLength) {
        if (error) *error = "pattern is too long";
        return false;
    }
    try {
        Parser parser(pattern);
        const NodePtr tree = parser.parse();
        Regex re;
        re.prog_.reserve(64);
        Compiler(&re.prog_).emit(*tree);
        if (re.prog_.size() >= kMaxProgramSize) throw SyntaxError("pattern is too complex");
        re.prog_.emplace_back();  // Match
        *out = std::move(re);
        return true;
    } catch (const SyntaxError& e) {
        if (error) *error = e.what();
        return false;
    }
}

bool Regex::full_match(std::string_view text) const {
    using Op = Inst::Op;
    if (prog_.empty()) return false;  // never compiled
    const size_t n = prog_.size();
    std::vector<size_t> clist, nlist, stack;
    std::vector<size_t> seen(n, 0);
    size_t generation = 0;
    clist.reserve(n);
    nlist.reserve(n);

    // Adds the thread at `pc` for input position `pos`, following jumps,
    // splits and assertions iteratively; each pc is added once per position.
    auto add = [&](std::vector<size_t>& list, size_t start_pc, size_t pos) {
        stack.clear();
        stack.push_back(start_pc);
        const int prev = pos > 0 ? static_cast<unsigned char>(text[pos - 1]) : -1;
        const int next = pos < text.size() ? static_cast<unsigned char>(text[pos]) : -1;
        while (!stack.empty()) {
            const size_t pc = stack.back();
            stack.pop_back();
            if (seen[pc] == generation) continue;
            seen[pc] = generation;
            const Inst& in = prog_[pc];
            switch (in.op) {
                case Op::Jump: stack.push_back(in.x); break;
                case Op::Split:
                    stack.push_back(in.y);
                    stack.push_back(in.x);
                    break;
                case Op::LineStart:
                    if (pos == 0) stack.push_back(pc + 1);
                    break;
                case Op::LineEnd:
                    if (pos == text.size()) stack.push_back(pc + 1);
                    break;
                case Op::WordBoundary:
                    if (is_word_byte(prev) != is_word_byte(next)) stack.push_back(pc + 1);
                    break;
                case Op::NotWordBoundary:
                    if (is_word_byte(prev) == is_word_byte(next)) stack.push_back(pc + 1);
                    break;
                case Op::Chars:
                case Op::Match: list.push_back(pc); break;
            }
        }
    };

    ++generation;
    add(clist, 0, 0);
    for (size_t pos = 0; pos < text.size(); ++pos) {
        if (clist.empty()) return false;
        const auto c = static_cast<unsigned char>(text[pos]);
        ++generation;
        nlist.clear();
        for (size_t pc : clist) {
            if (prog_[pc].op == Op::Chars && prog_[pc].chars.test(c)) add(nlist, pc + 1, pos + 1);
        }
        std::swap(clist, nlist);
    }
    for (size_t pc : clist) {
        if (prog_[pc].op == Op::Match) return true;
    }
    return false;
}

}  // namespace tcrm::regex
