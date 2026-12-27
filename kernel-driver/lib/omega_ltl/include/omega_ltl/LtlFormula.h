#pragma once
/*
 * LtlFormula.h
 *
 * Clean-room LTL lexer, recursive-descent parser, hash-consed NNF DAG,
 * and algebraic formula simplifier.
 *
 * Supports full infinite-trace LTL syntax (standard Spot/Spin/Strix operators):
 *   Constants: true, tt, 1, false, ff, 0
 *   Unary:     !, ~, X, F, <>, G, [] (including concatenated prefixes like GF, FG, XG)
 *   Binary:    &, &&, /\, |, ||, \/, ^, xor, ->, =>, <->, <=>, U, W, R, V, M
 */

#include "omega_ltl/MiniBdd.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace omega_ltl {

using FormulaId = uint32_t;
static constexpr FormulaId FORM_FALSE = 0u;
static constexpr FormulaId FORM_TRUE  = 1u;

enum class FormulaOp : uint8_t {
    FALSE_CONST = 0,
    TRUE_CONST  = 1,
    AP          = 2,
    NOT_AP      = 3,
    AND         = 4,
    OR          = 5,
    NEXT        = 6,
    UNTIL       = 7, // lhs U rhs (F(rhs) is TRUE U rhs)
    RELEASE     = 8  // lhs R rhs (G(rhs) is FALSE R rhs)
};

struct FormulaNode {
    FormulaOp op;
    uint32_t ap_idx = 0;         // for AP / NOT_AP
    FormulaId lhs = FORM_FALSE;  // for NEXT, UNTIL, RELEASE
    FormulaId rhs = FORM_FALSE;  // for UNTIL, RELEASE
    std::vector<FormulaId> args; // sorted unique args for AND / OR
    bool is_pure_prop = false;
};

class FormulaManager {
public:
    FormulaManager(const std::vector<std::string>& ap_names);

    // Parse an LTL formula string directly into simplified NNF
    FormulaId parse(const std::string& input);

    // Constructors (all produce canonical simplified NNF)
    FormulaId mkFalse() const { return FORM_FALSE; }
    FormulaId mkTrue()  const { return FORM_TRUE; }
    FormulaId mkAp(uint32_t ap_idx);
    FormulaId mkNotAp(uint32_t ap_idx);
    FormulaId mkNot(FormulaId f);
    FormulaId mkAnd(const std::vector<FormulaId>& items);
    FormulaId mkAnd2(FormulaId a, FormulaId b);
    FormulaId mkOr(const std::vector<FormulaId>& items);
    FormulaId mkOr2(FormulaId a, FormulaId b);
    FormulaId mkNext(FormulaId a);
    FormulaId mkUntil(FormulaId a, FormulaId b);
    FormulaId mkRelease(FormulaId a, FormulaId b);
    FormulaId mkFinally(FormulaId a) { return mkUntil(FORM_TRUE, a); }
    FormulaId mkGlobally(FormulaId a) { return mkRelease(FORM_FALSE, a); }
    FormulaId mkWeakUntil(FormulaId a, FormulaId b) { return mkRelease(b, mkOr2(a, b)); }
    FormulaId mkStrongRelease(FormulaId a, FormulaId b) { return mkUntil(b, mkAnd2(a, b)); }
    FormulaId mkImplies(FormulaId a, FormulaId b) { return mkOr2(mkNot(a), b); }
    FormulaId mkIff(FormulaId a, FormulaId b) { return mkOr2(mkAnd2(a, b), mkAnd2(mkNot(a), mkNot(b))); }
    FormulaId mkXor(FormulaId a, FormulaId b) { return mkOr2(mkAnd2(a, mkNot(b)), mkAnd2(mkNot(a), b)); }

    const FormulaNode& node(FormulaId id) const { return nodes_[id]; }
    bool isPureProp(FormulaId id) const { return nodes_[id].is_pure_prop; }
    bool isFinally(FormulaId id) const { return nodes_[id].op == FormulaOp::UNTIL && nodes_[id].lhs == FORM_TRUE; }
    bool isGlobally(FormulaId id) const { return nodes_[id].op == FormulaOp::RELEASE && nodes_[id].lhs == FORM_FALSE; }

    // Convert a purely propositional formula to a MiniBdd guard
    BddId toBdd(FormulaId id, MiniBdd& bdd) const;

    // Collect AP usage bitmask (for vars < 64)
    uint64_t collectUsedAps(FormulaId id) const;

    // Pretty-print formula for debugging
    std::string toString(FormulaId id) const;

    size_t numAps() const { return ap_names_.size(); }
    const std::vector<std::string>& apNames() const { return ap_names_; }

private:
    struct UnaryKey {
        uint8_t op;
        uint32_t a;
        uint32_t b;
        bool operator==(const UnaryKey& o) const { return op == o.op && a == o.a && b == o.b; }
    };
    struct UnaryKeyHash {
        size_t operator()(const UnaryKey& k) const noexcept {
            uint64_t h = (static_cast<uint64_t>(k.op) << 56) ^
                         (static_cast<uint64_t>(k.a) << 28) ^
                         static_cast<uint64_t>(k.b);
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33;
            return static_cast<size_t>(h);
        }
    };

    struct VecKey {
        uint8_t op;
        std::vector<FormulaId> args;
        bool operator==(const VecKey& o) const { return op == o.op && args == o.args; }
    };
    struct VecKeyHash {
        size_t operator()(const VecKey& k) const noexcept {
            uint64_t h = k.op * 0x9e3779b97f4a7c15ULL;
            for (FormulaId x : k.args) {
                h ^= static_cast<uint64_t>(x) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            }
            return static_cast<size_t>(h);
        }
    };

    FormulaId internUnary(FormulaOp op, uint32_t a, uint32_t b, bool pure_prop);
    FormulaId internNary(FormulaOp op, std::vector<FormulaId> args, bool pure_prop);

    std::vector<std::string> ap_names_;
    std::unordered_map<std::string, uint32_t> ap_map_;
    std::vector<FormulaNode> nodes_;
    std::unordered_map<UnaryKey, FormulaId, UnaryKeyHash> unary_table_;
    std::unordered_map<VecKey, FormulaId, VecKeyHash> nary_table_;
    std::unordered_map<FormulaId, FormulaId> neg_cache_;
};

} // namespace omega_ltl
