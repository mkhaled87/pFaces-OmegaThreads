/*
 * MiniBdd.cpp
 *
 * Clean-room ROBDD manager and compact decision-tree exporter.
 */

#include "omega_ltl/MiniBdd.h"

#include <algorithm>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>

namespace omega_ltl {

MiniBdd::MiniBdd() {
    // Reserve index 0 = BDD_FALSE, index 1 = BDD_TRUE
    nodes_.push_back(Node{std::numeric_limits<uint32_t>::max(), BDD_FALSE, BDD_FALSE});
    nodes_.push_back(Node{std::numeric_limits<uint32_t>::max(), BDD_TRUE, BDD_TRUE});
}

BddId MiniBdd::mkNode(uint32_t var, BddId lo, BddId hi) {
    if (lo == hi) return lo;
    NodeKey key{var, lo, hi};
    auto it = unique_.find(key);
    if (it != unique_.end()) return it->second;
    const BddId id = static_cast<BddId>(nodes_.size());
    nodes_.push_back(Node{var, lo, hi});
    unique_.emplace(key, id);
    return id;
}

BddId MiniBdd::mkVar(uint32_t var) {
    return mkNode(var, BDD_FALSE, BDD_TRUE);
}

BddId MiniBdd::mkNotVar(uint32_t var) {
    return mkNode(var, BDD_TRUE, BDD_FALSE);
}

BddId MiniBdd::mkNot(BddId f) {
    if (f == BDD_FALSE) return BDD_TRUE;
    if (f == BDD_TRUE)  return BDD_FALSE;
    auto it = not_cache_.find(f);
    if (it != not_cache_.end()) return it->second;
    const Node n = nodes_[f];
    const BddId lo = mkNot(n.lo);
    const BddId hi = mkNot(n.hi);
    const BddId res = mkNode(n.var, lo, hi);
    not_cache_.emplace(f, res);
    not_cache_.emplace(res, f);
    return res;
}

BddId MiniBdd::mkIte(BddId f, BddId g, BddId h) {
    // Terminal simplifications
    if (f == BDD_TRUE)  return g;
    if (f == BDD_FALSE) return h;
    if (g == h)         return g;
    if (g == BDD_TRUE && h == BDD_FALSE) return f;
    if (g == BDD_FALSE && h == BDD_TRUE) return mkNot(f);

    // Canonicalize symmetric cases for better cache hits
    if (f == g) g = BDD_TRUE;
    if (f == h) h = BDD_FALSE;
    if (g == h) return g;

    TripleKey key{f, g, h};
    auto it = ite_cache_.find(key);
    if (it != ite_cache_.end()) return it->second;

    const uint32_t vf = nodes_[f].var;
    const uint32_t vg = nodes_[g].var;
    const uint32_t vh = nodes_[h].var;
    const uint32_t top = std::min({vf, vg, vh});

    const BddId f_lo = (vf == top) ? nodes_[f].lo : f;
    const BddId f_hi = (vf == top) ? nodes_[f].hi : f;
    const BddId g_lo = (vg == top) ? nodes_[g].lo : g;
    const BddId g_hi = (vg == top) ? nodes_[g].hi : g;
    const BddId h_lo = (vh == top) ? nodes_[h].lo : h;
    const BddId h_hi = (vh == top) ? nodes_[h].hi : h;

    const BddId lo = mkIte(f_lo, g_lo, h_lo);
    const BddId hi = mkIte(f_hi, g_hi, h_hi);
    const BddId res = mkNode(top, lo, hi);
    ite_cache_.emplace(key, res);
    return res;
}

BddId MiniBdd::mkAnd(BddId a, BddId b) {
    if (a == BDD_FALSE || b == BDD_FALSE) return BDD_FALSE;
    if (a == BDD_TRUE) return b;
    if (b == BDD_TRUE) return a;
    if (a == b) return a;
    if (a > b) std::swap(a, b);
    return mkIte(a, b, BDD_FALSE);
}

BddId MiniBdd::mkOr(BddId a, BddId b) {
    if (a == BDD_TRUE || b == BDD_TRUE) return BDD_TRUE;
    if (a == BDD_FALSE) return b;
    if (b == BDD_FALSE) return a;
    if (a == b) return a;
    if (a > b) std::swap(a, b);
    return mkIte(a, BDD_TRUE, b);
}

BddId MiniBdd::mkXor(BddId a, BddId b) {
    if (a == BDD_FALSE) return b;
    if (b == BDD_FALSE) return a;
    if (a == BDD_TRUE)  return mkNot(b);
    if (b == BDD_TRUE)  return mkNot(a);
    if (a == b) return BDD_FALSE;
    if (a > b) std::swap(a, b);
    return mkIte(a, mkNot(b), b);
}

BddId MiniBdd::mkImp(BddId a, BddId b) {
    return mkIte(a, b, BDD_TRUE);
}

BddId MiniBdd::mkIff(BddId a, BddId b) {
    if (a == b) return BDD_TRUE;
    if (a > b) std::swap(a, b);
    return mkIte(a, b, mkNot(b));
}

BddId MiniBdd::restrictRec(BddId f, uint32_t var, bool val, std::unordered_map<BddId, BddId>& memo) {
    if (f <= BDD_TRUE) return f;
    const Node n = nodes_[f];
    if (n.var > var) return f;
    if (n.var == var) return val ? n.hi : n.lo;
    auto it = memo.find(f);
    if (it != memo.end()) return it->second;
    const BddId lo = restrictRec(n.lo, var, val, memo);
    const BddId hi = restrictRec(n.hi, var, val, memo);
    const BddId res = mkNode(n.var, lo, hi);
    memo.emplace(f, res);
    return res;
}

BddId MiniBdd::restrictVar(BddId f, uint32_t var, bool val) {
    if (f <= BDD_TRUE) return f;
    if (nodes_[f].var > var) return f;
    if (nodes_[f].var == var) return val ? nodes_[f].hi : nodes_[f].lo;
    std::unordered_map<BddId, BddId> memo;
    return restrictRec(f, var, val, memo);
}

bool MiniBdd::eval(BddId f, uint64_t letter) const {
    while (f > BDD_TRUE) {
        const Node& n = nodes_[f];
        f = ((letter >> n.var) & 1ULL) ? n.hi : n.lo;
    }
    return f == BDD_TRUE;
}

uint64_t MiniBdd::pickOneSat(BddId f) const {
    if (f == BDD_FALSE) {
        throw std::runtime_error("MiniBdd::pickOneSat called on BDD_FALSE");
    }
    uint64_t val = 0ULL;
    while (f > BDD_TRUE) {
        const Node& n = nodes_[f];
        if (n.lo != BDD_FALSE) {
            f = n.lo;
        } else {
            if (n.var < 64u) val |= (1ULL << n.var);
            f = n.hi;
        }
    }
    return val;
}

uint64_t MiniBdd::collectVarMask(BddId f) const {
    if (f <= BDD_TRUE) return 0ULL;
    uint64_t mask = 0ULL;
    std::vector<BddId> stack{f};
    std::unordered_map<BddId, bool> visited;
    visited[f] = true;
    while (!stack.empty()) {
        const BddId cur = stack.back();
        stack.pop_back();
        if (cur <= BDD_TRUE) continue;
        const Node& n = nodes_[cur];
        if (n.var < 64u) mask |= (1ULL << n.var);
        if (n.lo > BDD_TRUE && !visited[n.lo]) {
            visited[n.lo] = true;
            stack.push_back(n.lo);
        }
        if (n.hi > BDD_TRUE && !visited[n.hi]) {
            visited[n.hi] = true;
            stack.push_back(n.hi);
        }
    }
    return mask;
}

uint32_t MiniBdd::topVar(BddId f) const {
    return nodes_[f].var;
}

void MiniBdd::refinePartition(std::vector<BddId>& partition, BddId g) {
    if (g == BDD_FALSE || g == BDD_TRUE) return;
    const BddId ng = mkNot(g);
    std::vector<BddId> next;
    next.reserve(partition.size() * 2);
    for (BddId p : partition) {
        const BddId p1 = mkAnd(p, g);
        const BddId p0 = mkAnd(p, ng);
        if (p1 != BDD_FALSE) next.push_back(p1);
        if (p0 != BDD_FALSE) next.push_back(p0);
    }
    partition.swap(next);
}

std::vector<BddId> MiniBdd::partitionGuards(const std::vector<BddId>& guards) {
    std::vector<BddId> part{BDD_TRUE};
    std::vector<BddId> uniq = guards;
    std::sort(uniq.begin(), uniq.end());
    uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
    for (BddId g : uniq) {
        refinePartition(part, g);
    }
    return part;
}

int32_t MiniBdd::appendDecisionTree(
    const std::vector<std::tuple<BddId, uint32_t, uint32_t>>& edges,
    DecisionTreeData& out
) {
    // Leaf deduplication within this build
    std::map<std::pair<uint32_t, uint32_t>, int32_t> leaf_map;
    for (size_t i = 0; i < out.leaf_succ.size(); ++i) {
        leaf_map[{out.leaf_succ[i], out.leaf_color[i]}] = -1 - static_cast<int32_t>(i);
    }
    auto getLeaf = [&](uint32_t succ, uint32_t color) -> int32_t {
        auto key = std::make_pair(succ, color);
        auto it = leaf_map.find(key);
        if (it != leaf_map.end()) return it->second;
        const int32_t code = -1 - static_cast<int32_t>(out.leaf_succ.size());
        out.leaf_succ.push_back(succ);
        out.leaf_color.push_back(color);
        leaf_map.emplace(key, code);
        return code;
    };

    // Node deduplication
    std::map<std::tuple<int32_t, int32_t, int32_t>, int32_t> node_map;
    for (size_t i = 0; i < out.node_var.size(); ++i) {
        node_map[{out.node_var[i], out.node_lo[i], out.node_hi[i]}] = static_cast<int32_t>(i);
    }
    auto getNode = [&](int32_t var, int32_t lo, int32_t hi) -> int32_t {
        if (lo == hi) return lo;
        auto key = std::make_tuple(var, lo, hi);
        auto it = node_map.find(key);
        if (it != node_map.end()) return it->second;
        const int32_t idx = static_cast<int32_t>(out.node_var.size());
        out.node_var.push_back(var);
        out.node_lo.push_back(lo);
        out.node_hi.push_back(hi);
        node_map.emplace(key, idx);
        return idx;
    };

    using ActiveEdges = std::vector<std::tuple<BddId, uint32_t, uint32_t>>;
    std::map<ActiveEdges, int32_t> memo;

    auto buildRec = [&](auto&& self, const ActiveEdges& cur) -> int32_t {
        if (cur.empty()) {
            throw std::runtime_error("MiniBdd::appendDecisionTree: incomplete guard partition (no active edge)");
        }
        // If only one active edge remains (or any edge has guard == BDD_TRUE), emit leaf directly
        if (cur.size() == 1) {
            return getLeaf(std::get<1>(cur[0]), std::get<2>(cur[0]));
        }
        for (const auto& e : cur) {
            if (std::get<0>(e) == BDD_TRUE) {
                return getLeaf(std::get<1>(e), std::get<2>(e));
            }
        }

        auto mit = memo.find(cur);
        if (mit != memo.end()) return mit->second;

        // Split on smallest top variable among active guards
        uint32_t split_var = std::numeric_limits<uint32_t>::max();
        for (const auto& e : cur) {
            split_var = std::min(split_var, topVar(std::get<0>(e)));
        }
        if (split_var == std::numeric_limits<uint32_t>::max()) {
            return getLeaf(std::get<1>(cur[0]), std::get<2>(cur[0]));
        }

        ActiveEdges lo_edges, hi_edges;
        lo_edges.reserve(cur.size());
        hi_edges.reserve(cur.size());
        for (const auto& e : cur) {
            const BddId g = std::get<0>(e);
            const BddId g_lo = restrictVar(g, split_var, false);
            const BddId g_hi = restrictVar(g, split_var, true);
            if (g_lo != BDD_FALSE) lo_edges.emplace_back(g_lo, std::get<1>(e), std::get<2>(e));
            if (g_hi != BDD_FALSE) hi_edges.emplace_back(g_hi, std::get<1>(e), std::get<2>(e));
        }

        const int32_t lo_id = self(self, lo_edges);
        const int32_t hi_id = self(self, hi_edges);
        const int32_t res = getNode(static_cast<int32_t>(split_var), lo_id, hi_id);
        memo.emplace(cur, res);
        return res;
    };

    ActiveEdges active;
    active.reserve(edges.size());
    for (const auto& e : edges) {
        if (std::get<0>(e) != BDD_FALSE) {
            active.push_back(e);
        }
    }
    std::sort(active.begin(), active.end());
    return buildRec(buildRec, active);
}

BddId MiniBdd::fromTruthTableRec(const std::vector<uint8_t>& table, uint32_t var, uint32_t n_vars, size_t base) {
    if (var == n_vars) {
        return table[base] ? BDD_TRUE : BDD_FALSE;
    }
    const size_t stride = size_t(1) << var;
    const BddId lo = fromTruthTableRec(table, var + 1u, n_vars, base);
    const BddId hi = fromTruthTableRec(table, var + 1u, n_vars, base + stride);
    return mkNode(var, lo, hi);
}

BddId MiniBdd::fromTruthTable(const std::vector<uint8_t>& table, uint32_t n_vars) {
    if (n_vars == 0) {
        return (!table.empty() && table[0]) ? BDD_TRUE : BDD_FALSE;
    }
    return fromTruthTableRec(table, 0u, n_vars, 0u);
}

} // namespace omega_ltl
