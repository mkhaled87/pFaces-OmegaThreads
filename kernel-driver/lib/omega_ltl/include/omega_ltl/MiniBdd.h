#pragma once
/*
 * MiniBdd.h
 *
 * Clean-room Reduced Ordered Binary Decision Diagram (ROBDD) manager for
 * symbolic LTL guards, minterm partitioning, and compact GPU decision-tree
 * export (zero external dependencies; supports up to 64 atomic propositions).
 */

#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace omega_ltl {

using BddId = uint32_t;
static constexpr BddId BDD_FALSE = 0u;
static constexpr BddId BDD_TRUE  = 1u;

struct DecisionTreeData {
    // Per-state root index:
    //   >= 0 : index into internal nodes (node_var[idx], node_lo[idx], node_hi[idx])
    //   <  0 : leaf index = (-1 - root) into (leaf_succ, leaf_color)
    std::vector<int32_t> state_roots;
    std::vector<int32_t> node_var;
    std::vector<int32_t> node_lo;
    std::vector<int32_t> node_hi;
    std::vector<uint32_t> leaf_succ;
    std::vector<uint32_t> leaf_color;

    inline std::pair<uint32_t, uint32_t> eval(uint32_t state, uint64_t letter) const {
        int32_t cur = state_roots[state];
        while (cur >= 0) {
            const int32_t v = node_var[static_cast<size_t>(cur)];
            cur = ((letter >> static_cast<uint32_t>(v)) & 1ULL)
                ? node_hi[static_cast<size_t>(cur)]
                : node_lo[static_cast<size_t>(cur)];
        }
        const size_t leaf = static_cast<size_t>(-1 - cur);
        return {leaf_succ[leaf], leaf_color[leaf]};
    }
};

class MiniBdd {
public:
    struct Node {
        uint32_t var;
        BddId lo;
        BddId hi;
    };

    MiniBdd();

    BddId mkVar(uint32_t var);
    BddId mkNotVar(uint32_t var);
    BddId mkNot(BddId f);
    BddId mkAnd(BddId a, BddId b);
    BddId mkOr(BddId a, BddId b);
    BddId mkXor(BddId a, BddId b);
    BddId mkImp(BddId a, BddId b);
    BddId mkIff(BddId a, BddId b);
    BddId mkIte(BddId f, BddId g, BddId h);

    // Shannon cofactor: substitute variable `var` = `val`
    BddId restrictVar(BddId f, uint32_t var, bool val);

    // Evaluate BDD on concrete valuation bitmask
    bool eval(BddId f, uint64_t letter) const;

    // Pick one concrete satisfying assignment (assumes f != BDD_FALSE)
    uint64_t pickOneSat(BddId f) const;

    // Bitmask of variables appearing in f (for vars < 64)
    uint64_t collectVarMask(BddId f) const;

    // Smallest variable index occurring in f (returns UINT32_MAX if constant)
    uint32_t topVar(BddId f) const;

    // Refine an existing disjoint partition of BDD_TRUE with guard `g`
    void refinePartition(std::vector<BddId>& partition, BddId g);

    // Compute minimal disjoint partition of BDD_TRUE respecting all `guards`
    std::vector<BddId> partitionGuards(const std::vector<BddId>& guards);

    // Build a compact DAG decision tree for one state's disjoint guarded edges
    // Each entry in `edges` is (guard, succ, color); appends into `out` and returns root.
    int32_t appendDecisionTree(
        const std::vector<std::tuple<BddId, uint32_t, uint32_t>>& edges,
        DecisionTreeData& out);

    // Convert a concrete truth table of length 2^n_vars into a canonical BDD
    BddId fromTruthTable(const std::vector<uint8_t>& table, uint32_t n_vars);

    size_t nodeCount() const { return nodes_.size(); }

private:
    struct NodeKey {
        uint32_t var;
        BddId lo;
        BddId hi;
        bool operator==(const NodeKey& o) const {
            return var == o.var && lo == o.lo && hi == o.hi;
        }
    };
    struct NodeKeyHash {
        size_t operator()(const NodeKey& k) const noexcept {
            uint64_t h = (static_cast<uint64_t>(k.var) << 42) ^
                         (static_cast<uint64_t>(k.lo) << 21) ^
                         static_cast<uint64_t>(k.hi);
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33;
            return static_cast<size_t>(h);
        }
    };

    struct TripleKey {
        BddId a, b, c;
        bool operator==(const TripleKey& o) const {
            return a == o.a && b == o.b && c == o.c;
        }
    };
    struct TripleKeyHash {
        size_t operator()(const TripleKey& k) const noexcept {
            uint64_t h = (static_cast<uint64_t>(k.a) << 42) ^
                         (static_cast<uint64_t>(k.b) << 21) ^
                         static_cast<uint64_t>(k.c);
            h ^= h >> 33;
            h *= 0xc4ceb9fe1a85ec53ULL;
            h ^= h >> 33;
            return static_cast<size_t>(h);
        }
    };

    BddId mkNode(uint32_t var, BddId lo, BddId hi);
    BddId restrictRec(BddId f, uint32_t var, bool val, std::unordered_map<BddId, BddId>& memo);
    BddId fromTruthTableRec(const std::vector<uint8_t>& table, uint32_t var, uint32_t n_vars, size_t base);

    std::vector<Node> nodes_;
    std::unordered_map<NodeKey, BddId, NodeKeyHash> unique_;
    std::unordered_map<TripleKey, BddId, TripleKeyHash> ite_cache_;
    std::unordered_map<BddId, BddId> not_cache_;
};

} // namespace omega_ltl
