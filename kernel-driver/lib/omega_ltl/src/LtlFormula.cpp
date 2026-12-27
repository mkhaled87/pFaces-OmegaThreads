/*
 * LtlFormula.cpp
 *
 * Clean-room LTL parser, hash-consed NNF DAG, and algebraic simplifier.
 */

#include "omega_ltl/LtlFormula.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

namespace omega_ltl {

namespace {

enum class TokKind {
    END,
    LPAREN,
    RPAREN,
    TRUE_LIT,
    FALSE_LIT,
    AP,
    NOT,
    NEXT,
    FINALLY,
    GLOBALLY,
    AND,
    OR,
    XOR,
    IMPLIES,
    IFF,
    UNTIL,
    WEAK_UNTIL,
    RELEASE,
    STRONG_RELEASE
};

struct Token {
    TokKind kind;
    uint32_t ap_idx = 0;
    size_t pos = 0;
    std::string text;
};

bool isIdentStart(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}

bool isIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

std::vector<Token> tokenize(
    const std::string& input,
    const std::unordered_map<std::string, uint32_t>& ap_map
) {
    std::vector<Token> tokens;
    size_t i = 0;
    const size_t n = input.size();

    while (i < n) {
        if (std::isspace(static_cast<unsigned char>(input[i]))) {
            ++i;
            continue;
        }
        const size_t start = i;
        const char c = input[i];

        if (c == '(') { tokens.push_back({TokKind::LPAREN, 0, start, "("}); ++i; continue; }
        if (c == ')') { tokens.push_back({TokKind::RPAREN, 0, start, ")"}); ++i; continue; }
        if (c == '!' || c == '~') { tokens.push_back({TokKind::NOT, 0, start, std::string(1, c)}); ++i; continue; }
        if (c == '^') { tokens.push_back({TokKind::XOR, 0, start, "^"}); ++i; continue; }

        if (c == '&') {
            if (i + 1 < n && input[i + 1] == '&') { tokens.push_back({TokKind::AND, 0, start, "&&"}); i += 2; }
            else { tokens.push_back({TokKind::AND, 0, start, "&"}); ++i; }
            continue;
        }
        if (c == '|') {
            if (i + 1 < n && input[i + 1] == '|') { tokens.push_back({TokKind::OR, 0, start, "||"}); i += 2; }
            else { tokens.push_back({TokKind::OR, 0, start, "|"}); ++i; }
            continue;
        }
        if (c == '/' && i + 1 < n && input[i + 1] == '\\') {
            tokens.push_back({TokKind::AND, 0, start, "/\\"}); i += 2; continue;
        }
        if (c == '\\' && i + 1 < n && input[i + 1] == '/') {
            tokens.push_back({TokKind::OR, 0, start, "\\/"}); i += 2; continue;
        }
        if (c == '-' && i + 1 < n && input[i + 1] == '>') {
            tokens.push_back({TokKind::IMPLIES, 0, start, "->"}); i += 2; continue;
        }
        if (c == '=' && i + 1 < n && input[i + 1] == '>') {
            tokens.push_back({TokKind::IMPLIES, 0, start, "=>"}); i += 2; continue;
        }
        if (c == '<') {
            if (i + 2 < n && input[i + 1] == '-' && input[i + 2] == '>') {
                tokens.push_back({TokKind::IFF, 0, start, "<->"}); i += 3; continue;
            }
            if (i + 2 < n && input[i + 1] == '=' && input[i + 2] == '>') {
                tokens.push_back({TokKind::IFF, 0, start, "<=>"}); i += 3; continue;
            }
            if (i + 1 < n && input[i + 1] == '>') {
                tokens.push_back({TokKind::FINALLY, 0, start, "<>"}); i += 2; continue;
            }
        }
        if (c == '[' && i + 1 < n && input[i + 1] == ']') {
            tokens.push_back({TokKind::GLOBALLY, 0, start, "[]"}); i += 2; continue;
        }
        if (c == '1' && (i + 1 == n || !isIdentChar(input[i + 1]))) {
            tokens.push_back({TokKind::TRUE_LIT, 0, start, "1"}); ++i; continue;
        }
        if (c == '0' && (i + 1 == n || !isIdentChar(input[i + 1]))) {
            tokens.push_back({TokKind::FALSE_LIT, 0, start, "0"}); ++i; continue;
        }

        if (isIdentStart(c)) {
            while (i < n && isIdentChar(input[i])) ++i;
            std::string word = input.substr(start, i - start);

            // 1. Exact AP name match has top priority
            auto ap_it = ap_map.find(word);
            if (ap_it != ap_map.end()) {
                tokens.push_back({TokKind::AP, ap_it->second, start, word});
                continue;
            }

            // 2. Boolean literals & binary word operators
            if (word == "true" || word == "tt" || word == "TRUE") {
                tokens.push_back({TokKind::TRUE_LIT, 0, start, word}); continue;
            }
            if (word == "false" || word == "ff" || word == "FALSE") {
                tokens.push_back({TokKind::FALSE_LIT, 0, start, word}); continue;
            }
            if (word == "xor" || word == "XOR") {
                tokens.push_back({TokKind::XOR, 0, start, word}); continue;
            }
            if (word == "U") { tokens.push_back({TokKind::UNTIL, 0, start, word}); continue; }
            if (word == "W") { tokens.push_back({TokKind::WEAK_UNTIL, 0, start, word}); continue; }
            if (word == "R" || word == "V") { tokens.push_back({TokKind::RELEASE, 0, start, word}); continue; }
            if (word == "M") { tokens.push_back({TokKind::STRONG_RELEASE, 0, start, word}); continue; }

            // 3. Concatenated unary temporal prefixes: F, G, X, GF, FG, XG, XF, XX, GFG, etc.
            bool all_unary_temporal = !word.empty();
            for (char ch : word) {
                if (ch != 'F' && ch != 'G' && ch != 'X') {
                    all_unary_temporal = false;
                    break;
                }
            }
            if (all_unary_temporal) {
                for (size_t k = 0; k < word.size(); ++k) {
                    const char ch = word[k];
                    if (ch == 'F') tokens.push_back({TokKind::FINALLY, 0, start + k, "F"});
                    else if (ch == 'G') tokens.push_back({TokKind::GLOBALLY, 0, start + k, "G"});
                    else tokens.push_back({TokKind::NEXT, 0, start + k, "X"});
                }
                continue;
            }

            throw std::runtime_error(
                "omega_ltl::parse: unknown atomic proposition or keyword '" + word +
                "' at position " + std::to_string(start));
        }

        throw std::runtime_error(
            std::string("omega_ltl::parse: unexpected character '") + c +
            "' at position " + std::to_string(start));
    }

    tokens.push_back({TokKind::END, 0, n, "<EOF>"});
    return tokens;
}

class LtlParserImpl {
public:
    LtlParserImpl(FormulaManager& fm, const std::vector<Token>& toks)
        : fm_(fm), toks_(toks) {}

    FormulaId parseRoot() {
        FormulaId f = parseIff();
        if (peek().kind != TokKind::END) {
            throw std::runtime_error(
                "omega_ltl::parse: unexpected token '" + peek().text +
                "' at position " + std::to_string(peek().pos));
        }
        return f;
    }

private:
    const Token& peek() const { return toks_[pos_]; }
    const Token& consume() { return toks_[pos_++]; }

    FormulaId parseIff() {
        FormulaId lhs = parseImplies();
        while (peek().kind == TokKind::IFF) {
            consume();
            FormulaId rhs = parseImplies();
            lhs = fm_.mkIff(lhs, rhs);
        }
        return lhs;
    }

    FormulaId parseImplies() {
        FormulaId lhs = parseOr();
        if (peek().kind == TokKind::IMPLIES) {
            consume();
            FormulaId rhs = parseImplies(); // right-associative
            return fm_.mkImplies(lhs, rhs);
        }
        return lhs;
    }

    FormulaId parseOr() {
        std::vector<FormulaId> items{parseXor()};
        while (peek().kind == TokKind::OR) {
            consume();
            items.push_back(parseXor());
        }
        return fm_.mkOr(items);
    }

    FormulaId parseXor() {
        FormulaId lhs = parseAnd();
        while (peek().kind == TokKind::XOR) {
            consume();
            FormulaId rhs = parseAnd();
            lhs = fm_.mkXor(lhs, rhs);
        }
        return lhs;
    }

    FormulaId parseAnd() {
        std::vector<FormulaId> items{parseTemporalBin()};
        while (peek().kind == TokKind::AND) {
            consume();
            items.push_back(parseTemporalBin());
        }
        return fm_.mkAnd(items);
    }

    FormulaId parseTemporalBin() {
        FormulaId lhs = parseUnary();
        const TokKind k = peek().kind;
        if (k == TokKind::UNTIL || k == TokKind::WEAK_UNTIL ||
            k == TokKind::RELEASE || k == TokKind::STRONG_RELEASE) {
            consume();
            FormulaId rhs = parseTemporalBin(); // right-associative
            if (k == TokKind::UNTIL)          return fm_.mkUntil(lhs, rhs);
            if (k == TokKind::WEAK_UNTIL)     return fm_.mkWeakUntil(lhs, rhs);
            if (k == TokKind::RELEASE)        return fm_.mkRelease(lhs, rhs);
            return fm_.mkStrongRelease(lhs, rhs);
        }
        return lhs;
    }

    FormulaId parseUnary() {
        const TokKind k = peek().kind;
        if (k == TokKind::NOT) {
            consume();
            return fm_.mkNot(parseUnary());
        }
        if (k == TokKind::NEXT) {
            consume();
            return fm_.mkNext(parseUnary());
        }
        if (k == TokKind::FINALLY) {
            consume();
            return fm_.mkFinally(parseUnary());
        }
        if (k == TokKind::GLOBALLY) {
            consume();
            return fm_.mkGlobally(parseUnary());
        }
        return parsePrimary();
    }

    FormulaId parsePrimary() {
        const Token& t = peek();
        if (t.kind == TokKind::TRUE_LIT) {
            consume();
            return fm_.mkTrue();
        }
        if (t.kind == TokKind::FALSE_LIT) {
            consume();
            return fm_.mkFalse();
        }
        if (t.kind == TokKind::AP) {
            consume();
            return fm_.mkAp(t.ap_idx);
        }
        if (t.kind == TokKind::LPAREN) {
            consume();
            FormulaId inner = parseIff();
            if (peek().kind != TokKind::RPAREN) {
                throw std::runtime_error(
                    "omega_ltl::parse: expected ')' at position " + std::to_string(peek().pos));
            }
            consume();
            return inner;
        }
        throw std::runtime_error(
            "omega_ltl::parse: unexpected token '" + t.text +
            "' at position " + std::to_string(t.pos));
    }

    FormulaManager& fm_;
    const std::vector<Token>& toks_;
    size_t pos_ = 0;
};

} // namespace

FormulaManager::FormulaManager(const std::vector<std::string>& ap_names)
    : ap_names_(ap_names) {
    for (size_t i = 0; i < ap_names_.size(); ++i) {
        ap_map_[ap_names_[i]] = static_cast<uint32_t>(i);
    }

    FormulaNode f_false;
    f_false.op = FormulaOp::FALSE_CONST;
    f_false.is_pure_prop = true;
    nodes_.push_back(f_false);

    FormulaNode f_true;
    f_true.op = FormulaOp::TRUE_CONST;
    f_true.is_pure_prop = true;
    nodes_.push_back(f_true);

    neg_cache_[FORM_FALSE] = FORM_TRUE;
    neg_cache_[FORM_TRUE]  = FORM_FALSE;
}

FormulaId FormulaManager::parse(const std::string& input) {
    auto tokens = tokenize(input, ap_map_);
    LtlParserImpl parser(*this, tokens);
    return parser.parseRoot();
}

FormulaId FormulaManager::internUnary(FormulaOp op, uint32_t a, uint32_t b, bool pure_prop) {
    UnaryKey key{static_cast<uint8_t>(op), a, b};
    auto it = unary_table_.find(key);
    if (it != unary_table_.end()) return it->second;
    const FormulaId id = static_cast<FormulaId>(nodes_.size());
    FormulaNode n;
    n.op = op;
    if (op == FormulaOp::AP || op == FormulaOp::NOT_AP) {
        n.ap_idx = a;
    } else {
        n.lhs = a;
        n.rhs = b;
    }
    n.is_pure_prop = pure_prop;
    nodes_.push_back(std::move(n));
    unary_table_.emplace(key, id);
    return id;
}

FormulaId FormulaManager::internNary(FormulaOp op, std::vector<FormulaId> args, bool pure_prop) {
    VecKey key{static_cast<uint8_t>(op), args};
    auto it = nary_table_.find(key);
    if (it != nary_table_.end()) return it->second;
    const FormulaId id = static_cast<FormulaId>(nodes_.size());
    FormulaNode n;
    n.op = op;
    n.args = std::move(args);
    n.is_pure_prop = pure_prop;
    nodes_.push_back(std::move(n));
    nary_table_.emplace(std::move(key), id);
    return id;
}

FormulaId FormulaManager::mkAp(uint32_t ap_idx) {
    return internUnary(FormulaOp::AP, ap_idx, 0u, true);
}

FormulaId FormulaManager::mkNotAp(uint32_t ap_idx) {
    return internUnary(FormulaOp::NOT_AP, ap_idx, 0u, true);
}

FormulaId FormulaManager::mkNot(FormulaId f) {
    auto it = neg_cache_.find(f);
    if (it != neg_cache_.end()) return it->second;

    const FormulaNode n = nodes_[f]; // copy in case nodes_ reallocates
    FormulaId res = FORM_FALSE;
    switch (n.op) {
        case FormulaOp::FALSE_CONST: res = FORM_TRUE; break;
        case FormulaOp::TRUE_CONST:  res = FORM_FALSE; break;
        case FormulaOp::AP:          res = mkNotAp(n.ap_idx); break;
        case FormulaOp::NOT_AP:      res = mkAp(n.ap_idx); break;
        case FormulaOp::NEXT:        res = mkNext(mkNot(n.lhs)); break;
        case FormulaOp::UNTIL:       res = mkRelease(mkNot(n.lhs), mkNot(n.rhs)); break;
        case FormulaOp::RELEASE:     res = mkUntil(mkNot(n.lhs), mkNot(n.rhs)); break;
        case FormulaOp::AND: {
            std::vector<FormulaId> negs;
            negs.reserve(n.args.size());
            for (FormulaId c : n.args) negs.push_back(mkNot(c));
            res = mkOr(negs);
            break;
        }
        case FormulaOp::OR: {
            std::vector<FormulaId> negs;
            negs.reserve(n.args.size());
            for (FormulaId c : n.args) negs.push_back(mkNot(c));
            res = mkAnd(negs);
            break;
        }
    }
    neg_cache_[f] = res;
    neg_cache_[res] = f;
    return res;
}

FormulaId FormulaManager::mkAnd2(FormulaId a, FormulaId b) {
    return mkAnd({a, b});
}

FormulaId FormulaManager::mkOr2(FormulaId a, FormulaId b) {
    return mkOr({a, b});
}

FormulaId FormulaManager::mkAnd(const std::vector<FormulaId>& items) {
    std::vector<FormulaId> flat;
    flat.reserve(items.size());
    for (FormulaId x : items) {
        if (x == FORM_FALSE) return FORM_FALSE;
        if (x == FORM_TRUE)  continue;
        if (nodes_[x].op == FormulaOp::AND) {
            for (FormulaId c : nodes_[x].args) flat.push_back(c);
        } else {
            flat.push_back(x);
        }
    }
    if (flat.empty()) return FORM_TRUE;
    std::sort(flat.begin(), flat.end());
    flat.erase(std::unique(flat.begin(), flat.end()), flat.end());
    if (flat.size() == 1) return flat[0];

    // Check complementary pairs (x and !x) and basic absorption
    std::unordered_set<FormulaId> present(flat.begin(), flat.end());
    for (FormulaId x : flat) {
        auto nit = neg_cache_.find(x);
        if (nit != neg_cache_.end() && present.count(nit->second)) {
            return FORM_FALSE;
        }
        if (nodes_[x].op == FormulaOp::AP) {
            FormulaId nx = mkNotAp(nodes_[x].ap_idx);
            if (present.count(nx)) return FORM_FALSE;
        }
    }

    // Absorption:
    //   - a & (a | b) -> a
    //   - G(a) & a -> G(a), G(a) & F(G(a)) -> G(a), G(a) & G(F(a)) -> G(a)
    std::vector<FormulaId> filtered;
    filtered.reserve(flat.size());
    for (FormulaId x : flat) {
        bool absorbed = false;
        if (nodes_[x].op == FormulaOp::OR) {
            for (FormulaId c : nodes_[x].args) {
                if (present.count(c)) { absorbed = true; break; }
            }
        }
        // Check if G(x) is also present (since G(x) implies x, F(x), GF(x), FG(x))
        if (!absorbed) {
            for (FormulaId y : flat) {
                if (y == x) continue;
                if (isGlobally(y)) {
                    const FormulaId inner = nodes_[y].rhs;
                    if (inner == x) { absorbed = true; break; }
                    if (isFinally(x) && nodes_[x].rhs == y) { absorbed = true; break; } // G(a) & FG(a)
                    if (isGlobally(x) && isFinally(nodes_[x].rhs) && nodes_[nodes_[x].rhs].rhs == inner) {
                        absorbed = true; break; // G(a) & GF(a)
                    }
                    if (isFinally(x) && nodes_[x].rhs == inner) { absorbed = true; break; } // G(a) & F(a)
                }
            }
        }
        if (!absorbed) filtered.push_back(x);
    }

    // Factor common NEXT: X(a) & X(b) -> X(a & b)
    std::vector<FormulaId> next_inners;
    std::vector<FormulaId> non_next;
    for (FormulaId x : filtered) {
        if (nodes_[x].op == FormulaOp::NEXT) next_inners.push_back(nodes_[x].lhs);
        else non_next.push_back(x);
    }
    if (next_inners.size() >= 2) {
        FormulaId merged_next = mkNext(mkAnd(next_inners));
        non_next.push_back(merged_next);
        return mkAnd(non_next);
    }

    if (filtered.empty()) return FORM_TRUE;
    if (filtered.size() == 1) return filtered[0];

    bool pure = true;
    for (FormulaId x : filtered) {
        if (!nodes_[x].is_pure_prop) { pure = false; break; }
    }
    return internNary(FormulaOp::AND, std::move(filtered), pure);
}

FormulaId FormulaManager::mkOr(const std::vector<FormulaId>& items) {
    std::vector<FormulaId> flat;
    flat.reserve(items.size());
    for (FormulaId x : items) {
        if (x == FORM_TRUE)  return FORM_TRUE;
        if (x == FORM_FALSE) continue;
        if (nodes_[x].op == FormulaOp::OR) {
            for (FormulaId c : nodes_[x].args) flat.push_back(c);
        } else {
            flat.push_back(x);
        }
    }
    if (flat.empty()) return FORM_FALSE;
    std::sort(flat.begin(), flat.end());
    flat.erase(std::unique(flat.begin(), flat.end()), flat.end());
    if (flat.size() == 1) return flat[0];

    std::unordered_set<FormulaId> present(flat.begin(), flat.end());
    for (FormulaId x : flat) {
        auto nit = neg_cache_.find(x);
        if (nit != neg_cache_.end() && present.count(nit->second)) {
            return FORM_TRUE;
        }
        if (nodes_[x].op == FormulaOp::AP) {
            FormulaId nx = mkNotAp(nodes_[x].ap_idx);
            if (present.count(nx)) return FORM_TRUE;
        }
    }

    // Absorption:
    //   - a | (a & b) -> a
    //   - F(a) | a -> F(a), F(a) | GF(a) -> F(a), F(a) | FG(a) -> F(a)
    std::vector<FormulaId> filtered;
    filtered.reserve(flat.size());
    for (FormulaId x : flat) {
        bool absorbed = false;
        if (nodes_[x].op == FormulaOp::AND) {
            for (FormulaId c : nodes_[x].args) {
                if (present.count(c)) { absorbed = true; break; }
            }
        }
        if (!absorbed) {
            for (FormulaId y : flat) {
                if (y == x) continue;
                if (isFinally(y)) {
                    const FormulaId inner = nodes_[y].rhs;
                    if (inner == x) { absorbed = true; break; }
                    if (isGlobally(x) && nodes_[x].rhs == y) { absorbed = true; break; } // F(a) | GF(a)
                    if (isFinally(x) && isGlobally(nodes_[x].rhs) && nodes_[nodes_[x].rhs].rhs == inner) {
                        absorbed = true; break; // F(a) | FG(a)
                    }
                    if (isGlobally(x) && nodes_[x].rhs == inner) { absorbed = true; break; } // F(a) | G(a)
                }
            }
        }
        if (!absorbed) filtered.push_back(x);
    }

    // Factor common NEXT: X(a) | X(b) -> X(a | b)
    std::vector<FormulaId> next_inners;
    std::vector<FormulaId> non_next;
    for (FormulaId x : filtered) {
        if (nodes_[x].op == FormulaOp::NEXT) next_inners.push_back(nodes_[x].lhs);
        else non_next.push_back(x);
    }
    if (next_inners.size() >= 2) {
        FormulaId merged_next = mkNext(mkOr(next_inners));
        non_next.push_back(merged_next);
        return mkOr(non_next);
    }

    if (filtered.empty()) return FORM_FALSE;
    if (filtered.size() == 1) return filtered[0];

    bool pure = true;
    for (FormulaId x : filtered) {
        if (!nodes_[x].is_pure_prop) { pure = false; break; }
    }
    return internNary(FormulaOp::OR, std::move(filtered), pure);
}

FormulaId FormulaManager::mkNext(FormulaId a) {
    if (a == FORM_TRUE)  return FORM_TRUE;
    if (a == FORM_FALSE) return FORM_FALSE;
    return internUnary(FormulaOp::NEXT, a, 0u, false);
}

FormulaId FormulaManager::mkUntil(FormulaId a, FormulaId b) {
    if (b == FORM_TRUE)  return FORM_TRUE;
    if (b == FORM_FALSE) return FORM_FALSE;
    if (a == FORM_FALSE) return b;
    if (a == b)          return b;

    // F(b) simplifications
    if (a == FORM_TRUE) {
        if (isFinally(b)) return b;                                          // F(F(x)) = F(x)
        if (nodes_[b].op == FormulaOp::UNTIL) return mkFinally(nodes_[b].rhs); // F(x U y) = F(y)
        if (isGlobally(b) && isFinally(nodes_[b].rhs)) return b;             // F(G(F(x))) = G(F(x))
        if (nodes_[b].op == FormulaOp::OR) {                                 // F(x | y) = F(x) | F(y)
            std::vector<FormulaId> disj;
            const auto args = nodes_[b].args;
            disj.reserve(args.size());
            for (FormulaId c : args) disj.push_back(mkFinally(c));
            return mkOr(disj);
        }
    }

    // a U (a U c) = a U c
    if (nodes_[b].op == FormulaOp::UNTIL && nodes_[b].lhs == a) {
        return b;
    }

    return internUnary(FormulaOp::UNTIL, a, b, false);
}

FormulaId FormulaManager::mkRelease(FormulaId a, FormulaId b) {
    if (b == FORM_TRUE)  return FORM_TRUE;
    if (b == FORM_FALSE) return FORM_FALSE;
    if (a == FORM_TRUE)  return b;
    if (a == b)          return b;

    // G(b) simplifications
    if (a == FORM_FALSE) {
        if (isGlobally(b)) return b;                                            // G(G(x)) = G(x)
        if (nodes_[b].op == FormulaOp::RELEASE) return mkGlobally(nodes_[b].rhs); // G(x R y) = G(y)
        if (isFinally(b) && isGlobally(nodes_[b].rhs)) return b;                // G(F(G(x))) = F(G(x))
        if (nodes_[b].op == FormulaOp::AND) {                                   // G(x & y) = G(x) & G(y)
            std::vector<FormulaId> conj;
            const auto args = nodes_[b].args;
            conj.reserve(args.size());
            for (FormulaId c : args) conj.push_back(mkGlobally(c));
            return mkAnd(conj);
        }
    }

    // a R (a R c) = a R c
    if (nodes_[b].op == FormulaOp::RELEASE && nodes_[b].lhs == a) {
        return b;
    }

    return internUnary(FormulaOp::RELEASE, a, b, false);
}

BddId FormulaManager::toBdd(FormulaId id, MiniBdd& bdd) const {
    const FormulaNode& n = nodes_[id];
    switch (n.op) {
        case FormulaOp::FALSE_CONST: return BDD_FALSE;
        case FormulaOp::TRUE_CONST:  return BDD_TRUE;
        case FormulaOp::AP:          return bdd.mkVar(n.ap_idx);
        case FormulaOp::NOT_AP:      return bdd.mkNotVar(n.ap_idx);
        case FormulaOp::AND: {
            BddId acc = BDD_TRUE;
            for (FormulaId c : n.args) acc = bdd.mkAnd(acc, toBdd(c, bdd));
            return acc;
        }
        case FormulaOp::OR: {
            BddId acc = BDD_FALSE;
            for (FormulaId c : n.args) acc = bdd.mkOr(acc, toBdd(c, bdd));
            return acc;
        }
        default:
            throw std::runtime_error("FormulaManager::toBdd called on non-propositional formula");
    }
}

uint64_t FormulaManager::collectUsedAps(FormulaId id) const {
    uint64_t mask = 0ULL;
    std::vector<FormulaId> stack{id};
    std::unordered_set<FormulaId> visited{id};
    while (!stack.empty()) {
        const FormulaId cur = stack.back();
        stack.pop_back();
        const FormulaNode& n = nodes_[cur];
        switch (n.op) {
            case FormulaOp::AP:
            case FormulaOp::NOT_AP:
                if (n.ap_idx < 64u) mask |= (1ULL << n.ap_idx);
                break;
            case FormulaOp::NEXT:
                if (visited.insert(n.lhs).second) stack.push_back(n.lhs);
                break;
            case FormulaOp::UNTIL:
            case FormulaOp::RELEASE:
                if (visited.insert(n.lhs).second) stack.push_back(n.lhs);
                if (visited.insert(n.rhs).second) stack.push_back(n.rhs);
                break;
            case FormulaOp::AND:
            case FormulaOp::OR:
                for (FormulaId c : n.args) {
                    if (visited.insert(c).second) stack.push_back(c);
                }
                break;
            default:
                break;
        }
    }
    return mask;
}

std::string FormulaManager::toString(FormulaId id) const {
    const FormulaNode& n = nodes_[id];
    switch (n.op) {
        case FormulaOp::FALSE_CONST: return "false";
        case FormulaOp::TRUE_CONST:  return "true";
        case FormulaOp::AP:          return ap_names_[n.ap_idx];
        case FormulaOp::NOT_AP:      return "!" + ap_names_[n.ap_idx];
        case FormulaOp::NEXT:        return "X(" + toString(n.lhs) + ")";
        case FormulaOp::UNTIL:
            if (n.lhs == FORM_TRUE) return "F(" + toString(n.rhs) + ")";
            return "(" + toString(n.lhs) + " U " + toString(n.rhs) + ")";
        case FormulaOp::RELEASE:
            if (n.lhs == FORM_FALSE) return "G(" + toString(n.rhs) + ")";
            return "(" + toString(n.lhs) + " R " + toString(n.rhs) + ")";
        case FormulaOp::AND: {
            std::string s = "(";
            for (size_t i = 0; i < n.args.size(); ++i) {
                if (i > 0) s += " & ";
                s += toString(n.args[i]);
            }
            return s + ")";
        }
        case FormulaOp::OR: {
            std::string s = "(";
            for (size_t i = 0; i < n.args.size(); ++i) {
                if (i > 0) s += " | ";
                s += toString(n.args[i]);
            }
            return s + ")";
        }
    }
    return "?";
}

} // namespace omega_ltl
