/*
 * LtlToDpa.cpp
 *
 * Clean-room C++17 LTL -> Minimal Symbolic DPA compiler:
 *   - Compositional Boolean decomposition (k-way DBA round-robin, ZTM product)
 *   - Exact fast-path leaf templates (Prop, G, F, GF, FG, U, R, G(a -> b U c))
 *   - Complete general LTL -> Couvreur Symbolic TGBA -> TBA -> Piterman-Safra DPA
 */

#include "omega_ltl/LtlToDpa.h"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace omega_ltl {

namespace {

// =========================================================================
// Stage 1: Symbolic Couvreur LTL -> TGBA -> TBA
// =========================================================================
struct TgbaEdge {
    BddId guard;
    uint32_t succ;
    uint64_t acc_mask; // bit i = 1 iff acceptance set i is satisfied on this transition
};

struct SymbolicTGBA {
    size_t n_aps = 0;
    size_t n_acc_sets = 0;
    uint32_t init_state = 0;
    std::vector<std::vector<TgbaEdge>> edges;
};

struct TbaEdge {
    BddId guard;
    uint32_t succ;
    bool accepting;
};

struct SymbolicTBA {
    size_t n_aps = 0;
    uint32_t init_state = 0;
    std::vector<std::vector<TbaEdge>> edges;
};

struct CouvreurTerm {
    BddId guard;
    FormulaId next_f;
    uint64_t deferred_mask;
};

// Collect all distinct UNTIL subformulas reachable in `root`
void collectUntils(
    const FormulaManager& fm,
    FormulaId root,
    std::unordered_map<FormulaId, uint32_t>& until_ids
) {
    std::vector<FormulaId> stk{root};
    std::set<FormulaId> vis{root};
    while (!stk.empty()) {
        const FormulaId f = stk.back();
        stk.pop_back();
        const FormulaNode& n = fm.node(f);
        if (n.op == FormulaOp::UNTIL) {
            if (until_ids.find(f) == until_ids.end()) {
                const uint32_t uid = static_cast<uint32_t>(until_ids.size());
                if (uid >= 64u) {
                    throw std::runtime_error("omega_ltl: >64 nested UNTIL obligations in a single atomic subformula");
                }
                until_ids.emplace(f, uid);
            }
        }
        switch (n.op) {
            case FormulaOp::NEXT:
                if (vis.insert(n.lhs).second) stk.push_back(n.lhs);
                break;
            case FormulaOp::UNTIL:
            case FormulaOp::RELEASE:
                if (vis.insert(n.lhs).second) stk.push_back(n.lhs);
                if (vis.insert(n.rhs).second) stk.push_back(n.rhs);
                break;
            case FormulaOp::AND:
            case FormulaOp::OR:
                for (FormulaId c : n.args) {
                    if (vis.insert(c).second) stk.push_back(c);
                }
                break;
            default:
                break;
        }
    }
}

std::vector<CouvreurTerm> mergeTerms(const std::vector<CouvreurTerm>& in, MiniBdd& bdd) {
    std::map<std::pair<FormulaId, uint64_t>, BddId> mp;
    for (const auto& t : in) {
        if (t.guard == BDD_FALSE || t.next_f == FORM_FALSE) continue;
        auto key = std::make_pair(t.next_f, t.deferred_mask);
        auto it = mp.find(key);
        if (it == mp.end()) mp.emplace(key, t.guard);
        else it->second = bdd.mkOr(it->second, t.guard);
    }
    std::vector<CouvreurTerm> out;
    out.reserve(mp.size());
    for (const auto& kv : mp) {
        if (kv.second != BDD_FALSE) {
            out.push_back(CouvreurTerm{kv.second, kv.first.first, kv.first.second});
        }
    }
    return out;
}

std::vector<CouvreurTerm> conjTerms(
    const std::vector<CouvreurTerm>& a,
    const std::vector<CouvreurTerm>& b,
    FormulaManager& fm,
    MiniBdd& bdd
) {
    if (a.empty() || b.empty()) return {};
    std::vector<CouvreurTerm> raw;
    raw.reserve(a.size() * b.size());
    for (const auto& ta : a) {
        for (const auto& tb : b) {
            const BddId g = bdd.mkAnd(ta.guard, tb.guard);
            if (g == BDD_FALSE) continue;
            const FormulaId nf = fm.mkAnd2(ta.next_f, tb.next_f);
            if (nf == FORM_FALSE) continue;
            raw.push_back(CouvreurTerm{g, nf, ta.deferred_mask | tb.deferred_mask});
        }
    }
    return mergeTerms(raw, bdd);
}

std::vector<CouvreurTerm> expandFormula(
    FormulaId f,
    FormulaManager& fm,
    MiniBdd& bdd,
    const std::unordered_map<FormulaId, uint32_t>& until_ids,
    std::unordered_map<FormulaId, std::vector<CouvreurTerm>>& memo
) {
    auto mit = memo.find(f);
    if (mit != memo.end()) return mit->second;

    if (fm.isPureProp(f)) {
        const BddId g = fm.toBdd(f, bdd);
        std::vector<CouvreurTerm> res;
        if (g != BDD_FALSE) res.push_back(CouvreurTerm{g, FORM_TRUE, 0ULL});
        memo.emplace(f, res);
        return res;
    }

    const FormulaNode n = fm.node(f);
    std::vector<CouvreurTerm> res;

    switch (n.op) {
        case FormulaOp::NEXT:
            res.push_back(CouvreurTerm{BDD_TRUE, n.lhs, 0ULL});
            break;

        case FormulaOp::AND: {
            res.push_back(CouvreurTerm{BDD_TRUE, FORM_TRUE, 0ULL});
            for (FormulaId c : n.args) {
                auto ec = expandFormula(c, fm, bdd, until_ids, memo);
                res = conjTerms(res, ec, fm, bdd);
                if (res.empty()) break;
            }
            break;
        }

        case FormulaOp::OR: {
            // Pure-propositional dominance: if any disjunct is purely propositional with guard g_prop,
            // it yields (g_prop, next=TRUE, deferred=0), which strictly dominates all other branches
            // under g_prop -> restrict temporal disjuncts to !g_prop for smaller/deterministic TGBAs!
            BddId g_prop = BDD_FALSE;
            std::vector<FormulaId> non_prop;
            for (FormulaId c : n.args) {
                if (fm.isPureProp(c)) g_prop = bdd.mkOr(g_prop, fm.toBdd(c, bdd));
                else non_prop.push_back(c);
            }
            std::vector<CouvreurTerm> raw;
            if (g_prop != BDD_FALSE) {
                raw.push_back(CouvreurTerm{g_prop, FORM_TRUE, 0ULL});
            }
            const BddId g_rem = bdd.mkNot(g_prop);
            if (g_rem != BDD_FALSE) {
                for (FormulaId c : non_prop) {
                    auto ec = expandFormula(c, fm, bdd, until_ids, memo);
                    for (auto& t : ec) {
                        const BddId ng = bdd.mkAnd(t.guard, g_rem);
                        if (ng != BDD_FALSE) {
                            raw.push_back(CouvreurTerm{ng, t.next_f, t.deferred_mask});
                        }
                    }
                }
            }
            res = mergeTerms(raw, bdd);
            break;
        }

        case FormulaOp::UNTIL: {
            // a U b = b | (a & X(a U b)); if b is pure prop, defer only under !b (determinism!)
            auto eb = expandFormula(n.rhs, fm, bdd, until_ids, memo);
            auto ea = expandFormula(n.lhs, fm, bdd, until_ids, memo);
            const uint64_t defer_bit = 1ULL << until_ids.at(f);
            const BddId defer_guard = fm.isPureProp(n.rhs) ? bdd.mkNot(fm.toBdd(n.rhs, bdd)) : BDD_TRUE;
            if (defer_guard != BDD_FALSE) {
                std::vector<CouvreurTerm> defer_rhs{{defer_guard, f, defer_bit}};
                auto deferred = conjTerms(ea, defer_rhs, fm, bdd);
                eb.insert(eb.end(), deferred.begin(), deferred.end());
            }
            res = mergeTerms(eb, bdd);
            break;
        }

        case FormulaOp::RELEASE: {
            // a R b = (b & a) | (b & X(a R b)); if a is pure prop, continue only under !a (determinism!)
            auto eb = expandFormula(n.rhs, fm, bdd, until_ids, memo);
            auto ea = expandFormula(n.lhs, fm, bdd, until_ids, memo);
            auto term1 = conjTerms(eb, ea, fm, bdd);
            const BddId cont_guard = fm.isPureProp(n.lhs) ? bdd.mkNot(fm.toBdd(n.lhs, bdd)) : BDD_TRUE;
            if (cont_guard != BDD_FALSE) {
                std::vector<CouvreurTerm> cont_rhs{{cont_guard, f, 0ULL}};
                auto term2 = conjTerms(eb, cont_rhs, fm, bdd);
                term1.insert(term1.end(), term2.begin(), term2.end());
            }
            res = mergeTerms(term1, bdd);
            break;
        }

        default:
            break;
    }

    memo.emplace(f, res);
    return res;
}

SymbolicTGBA buildSymbolicTgba(FormulaManager& fm, MiniBdd& bdd, FormulaId root) {
    std::unordered_map<FormulaId, uint32_t> until_ids;
    collectUntils(fm, root, until_ids);
    const size_t m = until_ids.size();
    const uint64_t full_mask = (m == 64u) ? ~0ULL : ((1ULL << m) - 1ULL);

    SymbolicTGBA tgba;
    tgba.n_aps = fm.numAps();
    tgba.n_acc_sets = m;
    tgba.init_state = 0;

    std::unordered_map<FormulaId, uint32_t> state_map;
    std::vector<FormulaId> states;
    std::unordered_map<FormulaId, std::vector<CouvreurTerm>> expand_memo;

    auto getState = [&](FormulaId f) -> uint32_t {
        auto it = state_map.find(f);
        if (it != state_map.end()) return it->second;
        const uint32_t id = static_cast<uint32_t>(states.size());
        state_map.emplace(f, id);
        states.push_back(f);
        tgba.edges.emplace_back();
        return id;
    };

    getState(root);

    for (size_t i = 0; i < states.size(); ++i) {
        const FormulaId f = states[i];
        auto terms = expandFormula(f, fm, bdd, until_ids, expand_memo);
        for (const auto& t : terms) {
            if (t.guard == BDD_FALSE || t.next_f == FORM_FALSE) continue;
            const uint32_t succ = getState(t.next_f);
            // Acceptance set u is satisfied iff UNTIL u was NOT deferred on this step
            const uint64_t acc = (~t.deferred_mask) & full_mask;
            tgba.edges[i].push_back(TgbaEdge{t.guard, succ, acc});
        }
    }
    return tgba;
}

// Degeneralize SymbolicTGBA -> SymbolicTBA using greedy round-robin acceptance counter
SymbolicTBA degeneralizeTgba(const SymbolicTGBA& tgba, MiniBdd& bdd) {
    SymbolicTBA tba;
    tba.n_aps = tgba.n_aps;
    tba.init_state = 0;

    if (tgba.edges.empty()) return tba;

    if (tgba.n_acc_sets == 0) {
        tba.edges.resize(tgba.edges.size());
        for (size_t q = 0; q < tgba.edges.size(); ++q) {
            std::map<uint32_t, BddId> merged;
            for (const auto& e : tgba.edges[q]) {
                auto it = merged.find(e.succ);
                if (it == merged.end()) merged.emplace(e.succ, e.guard);
                else it->second = bdd.mkOr(it->second, e.guard);
            }
            for (const auto& kv : merged) {
                tba.edges[q].push_back(TbaEdge{kv.second, kv.first, true});
            }
        }
        return tba;
    }

    if (tgba.n_acc_sets == 1) {
        tba.edges.resize(tgba.edges.size());
        for (size_t q = 0; q < tgba.edges.size(); ++q) {
            std::map<std::pair<uint32_t, bool>, BddId> merged;
            for (const auto& e : tgba.edges[q]) {
                const bool acc = (e.acc_mask & 1ULL) != 0ULL;
                auto key = std::make_pair(e.succ, acc);
                auto it = merged.find(key);
                if (it == merged.end()) merged.emplace(key, e.guard);
                else it->second = bdd.mkOr(it->second, e.guard);
            }
            for (const auto& kv : merged) {
                tba.edges[q].push_back(TbaEdge{kv.second, kv.first.first, kv.first.second});
            }
        }
        return tba;
    }

    const size_t m = tgba.n_acc_sets;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> state_map;
    std::vector<std::pair<uint32_t, uint32_t>> states;

    auto getState = [&](uint32_t q, uint32_t lvl) -> uint32_t {
        auto key = std::make_pair(q, lvl);
        auto it = state_map.find(key);
        if (it != state_map.end()) return it->second;
        const uint32_t id = static_cast<uint32_t>(states.size());
        state_map.emplace(key, id);
        states.push_back(key);
        tba.edges.emplace_back();
        return id;
    };

    getState(tgba.init_state, 0u);

    for (size_t i = 0; i < states.size(); ++i) {
        const auto [q, lvl] = states[i];
        std::map<std::pair<uint32_t, bool>, BddId> merged;
        for (const auto& e : tgba.edges[q]) {
            uint32_t nlvl = lvl;
            bool acc = false;
            while (nlvl < m && ((e.acc_mask >> nlvl) & 1ULL) != 0ULL) {
                nlvl++;
            }
            if (nlvl == m) {
                nlvl = 0u;
                acc = true;
            }
            const uint32_t ns = getState(e.succ, nlvl);
            auto key = std::make_pair(ns, acc);
            auto it = merged.find(key);
            if (it == merged.end()) merged.emplace(key, e.guard);
            else it->second = bdd.mkOr(it->second, e.guard);
        }
        for (const auto& kv : merged) {
            tba.edges[i].push_back(TbaEdge{kv.second, kv.first.first, kv.first.second});
        }
    }

    return tba;
}

// Prune dead TBA states (states that cannot reach any accepting cycle) to shrink Safra tree
SymbolicTBA pruneDeadTbaStates(const SymbolicTBA& tba) {
    const size_t n = tba.edges.size();
    if (n == 0) return tba;

    // Tarjan SCC on TBA
    std::vector<int32_t> idx(n, -1), low(n, 0);
    std::vector<uint8_t> on_stk(n, 0);
    std::vector<uint32_t> stk;
    std::vector<std::vector<uint32_t>> sccs;
    int32_t cur_idx = 0;

    std::vector<std::vector<uint32_t>> rev_adj(n);
    for (size_t u = 0; u < n; ++u) {
        for (const auto& e : tba.edges[u]) rev_adj[e.succ].push_back(static_cast<uint32_t>(u));
    }

    auto dfs = [&](auto&& self, uint32_t u) -> void {
        idx[u] = low[u] = cur_idx++;
        stk.push_back(u);
        on_stk[u] = 1;
        for (const auto& e : tba.edges[u]) {
            const uint32_t v = e.succ;
            if (idx[v] == -1) {
                self(self, v);
                low[u] = std::min(low[u], low[v]);
            } else if (on_stk[v]) {
                low[u] = std::min(low[u], idx[v]);
            }
        }
        if (low[u] == idx[u]) {
            std::vector<uint32_t> comp;
            while (true) {
                const uint32_t w = stk.back();
                stk.pop_back();
                on_stk[w] = 0;
                comp.push_back(w);
                if (w == u) break;
            }
            sccs.push_back(std::move(comp));
        }
    };

    dfs(dfs, tba.init_state);

    // Mark SCCs containing at least one internal accepting edge
    std::vector<uint8_t> alive(n, 0);
    std::vector<uint8_t> in_comp(n, 0);
    std::vector<uint32_t> q;
    for (const auto& comp : sccs) {
        for (uint32_t u : comp) in_comp[u] = 1;
        bool has_acc = false;
        for (uint32_t u : comp) {
            for (const auto& e : tba.edges[u]) {
                if (e.accepting && in_comp[e.succ]) {
                    has_acc = true;
                    break;
                }
            }
            if (has_acc) break;
        }
        for (uint32_t u : comp) in_comp[u] = 0;
        if (has_acc) {
            for (uint32_t u : comp) {
                if (!alive[u]) {
                    alive[u] = 1;
                    q.push_back(u);
                }
            }
        }
    }

    for (size_t i = 0; i < q.size(); ++i) {
        const uint32_t v = q[i];
        for (uint32_t u : rev_adj[v]) {
            if (idx[u] != -1 && !alive[u]) {
                alive[u] = 1;
                q.push_back(u);
            }
        }
    }

    if (!alive[tba.init_state]) {
        SymbolicTBA empty;
        empty.n_aps = tba.n_aps;
        return empty;
    }

    std::vector<int32_t> remap(n, -1);
    std::vector<uint32_t> order;
    remap[tba.init_state] = 0;
    order.push_back(tba.init_state);
    for (size_t i = 0; i < order.size(); ++i) {
        for (const auto& e : tba.edges[order[i]]) {
            if (alive[e.succ] && remap[e.succ] == -1) {
                remap[e.succ] = static_cast<int32_t>(order.size());
                order.push_back(e.succ);
            }
        }
    }

    SymbolicTBA out;
    out.n_aps = tba.n_aps;
    out.init_state = 0;
    out.edges.resize(order.size());
    for (size_t ni = 0; ni < order.size(); ++ni) {
        for (const auto& e : tba.edges[order[ni]]) {
            if (alive[e.succ]) {
                out.edges[ni].push_back(TbaEdge{e.guard, static_cast<uint32_t>(remap[e.succ]), e.accepting});
            }
        }
    }
    return out;
}

// Fast check: if TBA is already deterministic, convert directly to min-even DPA!
bool tryDeterministicTbaToDpa(const SymbolicTBA& tba, MiniBdd& bdd, SymbolicDPA& out) {
    const size_t n = tba.edges.size();
    if (n == 0) {
        out = makeBottomDpa(tba.n_aps);
        return true;
    }

    // Check determinism at every state: no letter satisfies two distinct transitions
    for (size_t q = 0; q < n; ++q) {
        BddId seen = BDD_FALSE;
        for (const auto& e : tba.edges[q]) {
            if (bdd.mkAnd(seen, e.guard) != BDD_FALSE) {
                return false; // non-deterministic!
            }
            seen = bdd.mkOr(seen, e.guard);
        }
    }

    // Deterministic! Add explicit BOTTOM sink if any state has uncovered guards
    const uint32_t bot_id = static_cast<uint32_t>(n);
    bool need_bot = false;

    out = SymbolicDPA{};
    out.n_aps = tba.n_aps;
    out.parity_odd = false; // min-even: 0 = acc, 1 = non-acc
    out.max_color = 1;
    out.init_state = tba.init_state;
    out.edges.resize(n);
    out.is_top.assign(n, false);
    out.is_bottom.assign(n, false);

    for (size_t q = 0; q < n; ++q) {
        BddId covered = BDD_FALSE;
        for (const auto& e : tba.edges[q]) {
            covered = bdd.mkOr(covered, e.guard);
            out.edges[q].push_back(SymDpaEdge{e.guard, e.succ, e.accepting ? 0u : 1u});
        }
        const BddId rem = bdd.mkNot(covered);
        if (rem != BDD_FALSE) {
            need_bot = true;
            out.edges[q].push_back(SymDpaEdge{rem, bot_id, 1u});
        }
    }

    if (need_bot) {
        out.edges.push_back({{BDD_TRUE, bot_id, 1u}});
        out.is_top.push_back(false);
        out.is_bottom.push_back(true);
    }

    out = minimizeDpa(out, bdd);
    return true;
}

// =========================================================================
// Stage 2: Exact Piterman-Safra Determinization (Symbolic TBA -> min-odd DPA)
// =========================================================================
struct StateBitset {
    std::vector<uint64_t> words;

    StateBitset() = default;
    explicit StateBitset(size_t n_bits) : words((n_bits + 63u) / 64u, 0ULL) {}

    void set(size_t bit) { words[bit >> 6] |= (1ULL << (bit & 63u)); }
    bool test(size_t bit) const { return ((words[bit >> 6] >> (bit & 63u)) & 1ULL) != 0ULL; }
    bool empty() const {
        for (uint64_t w : words) if (w != 0ULL) return false;
        return true;
    }
    void orWith(const StateBitset& o) {
        for (size_t i = 0; i < words.size(); ++i) words[i] |= o.words[i];
    }
    void andNotWith(const StateBitset& o) {
        for (size_t i = 0; i < words.size(); ++i) words[i] &= ~o.words[i];
    }
    bool operator==(const StateBitset& o) const { return words == o.words; }
    bool operator<(const StateBitset& o) const { return words < o.words; }
};

struct SafraNode {
    uint32_t name;   // 1..n (root always 1)
    uint32_t parent; // 0 for root, else parent's name
    StateBitset states;

    bool operator==(const SafraNode& o) const {
        return name == o.name && parent == o.parent && states == o.states;
    }
    bool operator<(const SafraNode& o) const {
        if (name != o.name) return name < o.name;
        if (parent != o.parent) return parent < o.parent;
        return states < o.states;
    }
};

// Canonical pre-order Safra tree (children of each parent ordered oldest -> youngest)
using SafraTree = std::vector<SafraNode>;

SymbolicDPA tbaToDpaPiterman(const SymbolicTBA& tba_in, MiniBdd& bdd) {
    SymbolicTBA tba = pruneDeadTbaStates(tba_in);
    const size_t n = tba.edges.size();
    if (n == 0) return makeBottomDpa(tba_in.n_aps);

    // Deterministic shortcut (avoids Safra entirely for DBAs / safety / co-safety)
    SymbolicDPA det_dpa;
    if (tryDeterministicTbaToDpa(tba, bdd, det_dpa)) {
        return det_dpa;
    }

    // Helper: step one SafraTree on a single symbolic minterm `m` (exact Piterman 2006)
    // Returns (next_tree, min_odd_color). Empty next_tree => BOTTOM sink.
    const uint32_t idle_color = 2u * static_cast<uint32_t>(n); // EVEN => BAD in min-odd!

    auto stepSafra = [&](const SafraTree& tree, BddId minterm) -> std::pair<SafraTree, uint32_t> {
        if (tree.empty()) return {{}, 0u};

        const uint32_t old_max_name = static_cast<uint32_t>(tree.size());
        uint32_t next_fresh = old_max_name + 1u;

        // Precompute per-TBA-state all-successors and accepting-successors active under `minterm`
        // Note: every edge in `tba` either covers `minterm` completely or is disjoint from it!
        std::vector<StateBitset> all_succ(n, StateBitset(n));
        std::vector<StateBitset> acc_succ(n, StateBitset(n));
        for (size_t q = 0; q < n; ++q) {
            for (const auto& e : tba.edges[q]) {
                if (bdd.mkAnd(e.guard, minterm) != BDD_FALSE) {
                    all_succ[q].set(e.succ);
                    if (e.accepting) acc_succ[q].set(e.succ);
                }
            }
        }

        // Mutable working tree indexed by temporary node ID (1..next_fresh)
        struct WorkNode {
            uint32_t name;
            uint32_t parent;
            StateBitset states;
            std::vector<uint32_t> children; // ordered oldest -> youngest
            bool alive = true;
        };

        std::vector<WorkNode> wnodes(old_max_name + 1u);
        for (const auto& sn : tree) {
            wnodes[sn.name].name = sn.name;
            wnodes[sn.name].parent = sn.parent;
            wnodes[sn.name].states = sn.states;
            wnodes[sn.name].alive = true;
        }
        // Reconstruct child order from canonical pre-order `tree`
        for (const auto& sn : tree) {
            if (sn.parent != 0u) {
                wnodes[sn.parent].children.push_back(sn.name);
            }
        }

        // Step 1: Macro-step states & spawn youngest child for accepting transitions
        for (const auto& sn : tree) {
            const uint32_t u = sn.name;
            StateBitset s_next(n), f_next(n);
            for (size_t q = 0; q < n; ++q) {
                if (wnodes[u].states.test(q)) {
                    s_next.orWith(all_succ[q]);
                    f_next.orWith(acc_succ[q]);
                }
            }
            wnodes[u].states = std::move(s_next);
            if (!f_next.empty()) {
                const uint32_t cid = next_fresh++;
                wnodes.push_back(WorkNode{cid, u, std::move(f_next), {}, true});
                wnodes[u].children.push_back(cid);
            }
        }

        // Step 2: Horizontal deduplication (left-to-right sibling priority)
        auto removeSubtreeStates = [&](auto&& self, uint32_t u, const StateBitset& mask) -> void {
            wnodes[u].states.andNotWith(mask);
            for (uint32_t c : wnodes[u].children) {
                self(self, c, mask);
            }
        };

        auto dedupTopDown = [&](auto&& self, uint32_t u) -> void {
            StateBitset seen(n);
            for (uint32_t c : wnodes[u].children) {
                removeSubtreeStates(removeSubtreeStates, c, seen);
                seen.orWith(wnodes[c].states);
                self(self, c);
            }
        };
        dedupTopDown(dedupTopDown, 1u);

        // Step 3: Delete empty nodes (only pre-existing nodes <= old_max_name affect m_del!)
        uint32_t m_del = std::numeric_limits<uint32_t>::max();
        for (uint32_t u = 1u; u < wnodes.size(); ++u) {
            if (wnodes[u].alive && wnodes[u].states.empty()) {
                wnodes[u].alive = false;
                if (u <= old_max_name) {
                    m_del = std::min(m_del, u);
                }
            }
        }

        if (!wnodes[1u].alive) {
            // Root became empty -> transition to BOTTOM sink
            return {{}, 0u};
        }

        // Prune dead children lists
        for (uint32_t u = 1u; u < wnodes.size(); ++u) {
            if (!wnodes[u].alive) continue;
            auto& ch = wnodes[u].children;
            ch.erase(std::remove_if(ch.begin(), ch.end(),
                     [&](uint32_t c) { return !wnodes[c].alive; }), ch.end());
        }

        // Step 4: Vertical merge (green accepting check) top-down
        uint32_t m_acc = std::numeric_limits<uint32_t>::max();
        auto killDescendants = [&](auto&& self, uint32_t u) -> void {
            for (uint32_t c : wnodes[u].children) {
                wnodes[c].alive = false;
                self(self, c);
            }
            wnodes[u].children.clear();
        };

        auto checkMerge = [&](auto&& self, uint32_t u) -> void {
            if (!wnodes[u].alive) return;
            if (!wnodes[u].children.empty()) {
                StateBitset child_union(n);
                for (uint32_t c : wnodes[u].children) {
                    child_union.orWith(wnodes[c].states);
                }
                if (child_union == wnodes[u].states) {
                    if (u <= old_max_name) {
                        m_acc = std::min(m_acc, u);
                    }
                    killDescendants(killDescendants, u);
                    return;
                }
            }
            for (uint32_t c : wnodes[u].children) {
                self(self, c);
            }
        };
        checkMerge(checkMerge, 1u);

        // Step 5: Emit min-odd Piterman color: del(k) = 2k-2 (EVEN=BAD) < acc(k) = 2k-1 (ODD=GOOD)
        const uint32_t del_col = (m_del <= old_max_name) ? (2u * m_del - 2u) : idle_color;
        const uint32_t acc_col = (m_acc <= old_max_name) ? (2u * m_acc - 1u) : idle_color;
        const uint32_t emitted_color = std::min(del_col, acc_col);

        // Step 6: Piterman order-preserving name compaction -> {1 .. r}
        std::vector<uint32_t> alive_names;
        for (uint32_t u = 1u; u < wnodes.size(); ++u) {
            if (wnodes[u].alive) alive_names.push_back(u);
        }
        std::vector<uint32_t> new_name(wnodes.size(), 0u);
        for (size_t idx = 0; idx < alive_names.size(); ++idx) {
            new_name[alive_names[idx]] = static_cast<uint32_t>(idx + 1u);
        }

        // Emit canonical pre-order SafraTree
        SafraTree next_tree;
        next_tree.reserve(alive_names.size());
        auto emitPreOrder = [&](auto&& self, uint32_t u) -> void {
            next_tree.push_back(SafraNode{
                new_name[u],
                (wnodes[u].parent == 0u) ? 0u : new_name[wnodes[u].parent],
                std::move(wnodes[u].states)
            });
            for (uint32_t c : wnodes[u].children) {
                if (wnodes[c].alive) self(self, c);
            }
        };
        emitPreOrder(emitPreOrder, 1u);

        return {std::move(next_tree), emitted_color};
    };

    // BFS over reachable SafraTrees using per-state symbolic guard partitions!
    SymbolicDPA dpa;
    dpa.n_aps = tba.n_aps;
    dpa.parity_odd = true; // min-odd!
    dpa.max_color = idle_color;
    dpa.init_state = 0;

    std::map<SafraTree, uint32_t> tree_map;
    std::vector<SafraTree> trees;

    auto getTreeState = [&](const SafraTree& t) -> uint32_t {
        auto it = tree_map.find(t);
        if (it != tree_map.end()) return it->second;
        const uint32_t id = static_cast<uint32_t>(trees.size());
        tree_map.emplace(t, id);
        trees.push_back(t);
        dpa.edges.emplace_back();
        dpa.is_top.push_back(false);
        dpa.is_bottom.push_back(t.empty());
        return id;
    };

    StateBitset init_bs(n);
    init_bs.set(tba.init_state);
    SafraTree init_tree{SafraNode{1u, 0u, std::move(init_bs)}};
    getTreeState(init_tree);

    for (size_t i = 0; i < trees.size(); ++i) {
        if (trees[i].empty()) {
            dpa.edges[i] = {{BDD_TRUE, static_cast<uint32_t>(i), 0u}}; // 0 is EVEN = BAD in min-odd
            continue;
        }

        // Collect ONLY guards leaving TBA states currently present in the root of trees[i]
        std::vector<BddId> relevant_guards;
        const StateBitset& root_states = trees[i][0].states;
        for (size_t q = 0; q < n; ++q) {
            if (!root_states.test(q)) continue;
            for (const auto& e : tba.edges[q]) {
                relevant_guards.push_back(e.guard);
            }
        }
        auto minterms = bdd.partitionGuards(relevant_guards);

        std::map<std::pair<uint32_t, uint32_t>, BddId> merged;
        for (BddId m : minterms) {
            auto [nt, col] = stepSafra(trees[i], m);
            const uint32_t ns = getTreeState(nt);
            auto key = std::make_pair(ns, col);
            auto it = merged.find(key);
            if (it == merged.end()) merged.emplace(key, m);
            else it->second = bdd.mkOr(it->second, m);
        }
        for (const auto& kv : merged) {
            dpa.edges[i].push_back(SymDpaEdge{kv.second, kv.first.first, kv.first.second});
        }
    }

    return minimizeDpa(dpa, bdd);
}

// =========================================================================
// Stage 3: Exact Zero-Blowup Fast-Path Leaf Templates
// =========================================================================
bool tryFastTemplate(
    FormulaManager& fm,
    MiniBdd& bdd,
    FormulaId f,
    SymbolicDPA& out
) {
    const size_t n_aps = fm.numAps();

    // 1. Constants
    if (f == FORM_TRUE)  { out = makeTopDpa(n_aps); return true; }
    if (f == FORM_FALSE) { out = makeBottomDpa(n_aps); return true; }

    // 2. Pure propositional formula `p` (evaluated at t = 0)
    if (fm.isPureProp(f)) {
        const BddId g = fm.toBdd(f, bdd);
        if (g == BDD_TRUE)  { out = makeTopDpa(n_aps); return true; }
        if (g == BDD_FALSE) { out = makeBottomDpa(n_aps); return true; }
        out = SymbolicDPA{};
        out.n_aps = n_aps;
        out.parity_odd = false;
        out.max_color = 1;
        out.init_state = 0;
        out.edges = {
            {{g, 1u, 0u}, {bdd.mkNot(g), 2u, 1u}},
            {{BDD_TRUE, 1u, 0u}},
            {{BDD_TRUE, 2u, 1u}}
        };
        out.is_top    = {false, true, false};
        out.is_bottom = {false, false, true};
        return true;
    }

    const FormulaNode& n = fm.node(f);

    // 3. Safety G(p) for pure propositional p
    if (fm.isGlobally(f) && fm.isPureProp(n.rhs)) {
        const BddId g = fm.toBdd(n.rhs, bdd);
        if (g == BDD_TRUE)  { out = makeTopDpa(n_aps); return true; }
        if (g == BDD_FALSE) { out = makeBottomDpa(n_aps); return true; }
        out = SymbolicDPA{};
        out.n_aps = n_aps;
        out.parity_odd = false;
        out.max_color = 1;
        out.init_state = 0;
        out.edges = {
            {{g, 0u, 0u}, {bdd.mkNot(g), 1u, 1u}},
            {{BDD_TRUE, 1u, 1u}}
        };
        out.is_top    = {false, false};
        out.is_bottom = {false, true};
        return true;
    }

    // 4. Co-Safety F(p) for pure propositional p
    if (fm.isFinally(f) && fm.isPureProp(n.rhs)) {
        const BddId g = fm.toBdd(n.rhs, bdd);
        if (g == BDD_TRUE)  { out = makeTopDpa(n_aps); return true; }
        if (g == BDD_FALSE) { out = makeBottomDpa(n_aps); return true; }
        out = SymbolicDPA{};
        out.n_aps = n_aps;
        out.parity_odd = false;
        out.max_color = 1;
        out.init_state = 0;
        out.edges = {
            {{g, 1u, 0u}, {bdd.mkNot(g), 0u, 1u}},
            {{BDD_TRUE, 1u, 0u}}
        };
        out.is_top    = {false, true};
        out.is_bottom = {false, false};
        return true;
    }

    // 5. Büchi GF(p) for pure propositional p -> 1-state min-even DBA
    if (fm.isGlobally(f) && fm.isFinally(n.rhs) && fm.isPureProp(fm.node(n.rhs).rhs)) {
        const BddId g = fm.toBdd(fm.node(n.rhs).rhs, bdd);
        if (g == BDD_TRUE)  { out = makeTopDpa(n_aps); return true; }
        if (g == BDD_FALSE) { out = makeBottomDpa(n_aps); return true; }
        out = SymbolicDPA{};
        out.n_aps = n_aps;
        out.parity_odd = false;
        out.max_color = 1;
        out.init_state = 0;
        out.edges = {{{g, 0u, 0u}, {bdd.mkNot(g), 0u, 1u}}};
        out.is_top    = {false};
        out.is_bottom = {false};
        return true;
    }

    // 6. Co-Büchi FG(p) for pure propositional p -> 1-state min-odd DCA
    if (fm.isFinally(f) && fm.isGlobally(n.rhs) && fm.isPureProp(fm.node(n.rhs).rhs)) {
        const BddId g = fm.toBdd(fm.node(n.rhs).rhs, bdd);
        if (g == BDD_TRUE)  { out = makeTopDpa(n_aps); return true; }
        if (g == BDD_FALSE) { out = makeBottomDpa(n_aps); return true; }
        out = SymbolicDPA{};
        out.n_aps = n_aps;
        out.parity_odd = true; // min-odd: 1 = good, 0 = bad
        out.max_color = 1;
        out.init_state = 0;
        out.edges = {{{g, 0u, 1u}, {bdd.mkNot(g), 0u, 0u}}};
        out.is_top    = {false};
        out.is_bottom = {false};
        return true;
    }

    // 7. Pure propositional Until (a U b) -> 3-state co-safety DFA
    if (n.op == FormulaOp::UNTIL && fm.isPureProp(n.lhs) && fm.isPureProp(n.rhs)) {
        const BddId ga = fm.toBdd(n.lhs, bdd);
        const BddId gb = fm.toBdd(n.rhs, bdd);
        const BddId g_cont = bdd.mkAnd(ga, bdd.mkNot(gb));
        const BddId g_fail = bdd.mkAnd(bdd.mkNot(ga), bdd.mkNot(gb));
        out = SymbolicDPA{};
        out.n_aps = n_aps;
        out.parity_odd = false;
        out.max_color = 1;
        out.init_state = 0;
        out.edges.resize(3);
        if (gb != BDD_FALSE)     out.edges[0].push_back({gb, 1u, 0u});
        if (g_cont != BDD_FALSE) out.edges[0].push_back({g_cont, 0u, 1u});
        if (g_fail != BDD_FALSE) out.edges[0].push_back({g_fail, 2u, 1u});
        out.edges[1] = {{BDD_TRUE, 1u, 0u}};
        out.edges[2] = {{BDD_TRUE, 2u, 1u}};
        out.is_top    = {false, true, false};
        out.is_bottom = {false, false, true};
        out = minimizeDpa(out, bdd);
        return true;
    }

    // 8. Pure propositional Release (a R b) -> 3-state safety DFA
    if (n.op == FormulaOp::RELEASE && fm.isPureProp(n.lhs) && fm.isPureProp(n.rhs)) {
        const BddId ga = fm.toBdd(n.lhs, bdd);
        const BddId gb = fm.toBdd(n.rhs, bdd);
        const BddId g_win  = bdd.mkAnd(ga, gb);
        const BddId g_cont = bdd.mkAnd(bdd.mkNot(ga), gb);
        const BddId g_fail = bdd.mkNot(gb);
        out = SymbolicDPA{};
        out.n_aps = n_aps;
        out.parity_odd = false;
        out.max_color = 1;
        out.init_state = 0;
        out.edges.resize(3);
        if (g_win != BDD_FALSE)  out.edges[0].push_back({g_win, 1u, 0u});
        if (g_cont != BDD_FALSE) out.edges[0].push_back({g_cont, 0u, 0u});
        if (g_fail != BDD_FALSE) out.edges[0].push_back({g_fail, 2u, 1u});
        out.edges[1] = {{BDD_TRUE, 1u, 0u}};
        out.edges[2] = {{BDD_TRUE, 2u, 1u}};
        out.is_top    = {false, true, false};
        out.is_bottom = {false, false, true};
        out = minimizeDpa(out, bdd);
        return true;
    }

    // 9. Bounded response / obligation: G(p_trigger -> (p_hold U p_goal))
    //    In NNF, `p_trigger -> (p_hold U p_goal)` is `OR(not_p_trigger_terms..., UNTIL(p_hold, p_goal))`
    if (fm.isGlobally(f) && fm.node(n.rhs).op == FormulaOp::OR) {
        const auto& disj = fm.node(n.rhs).args;
        FormulaId until_arg = FORM_FALSE;
        size_t non_prop_cnt = 0;
        std::vector<FormulaId> prop_disj;
        for (FormulaId d : disj) {
            if (fm.isPureProp(d)) {
                prop_disj.push_back(d);
            } else if (fm.node(d).op == FormulaOp::UNTIL &&
                       fm.isPureProp(fm.node(d).lhs) &&
                       fm.isPureProp(fm.node(d).rhs)) {
                until_arg = d;
                non_prop_cnt++;
            } else {
                non_prop_cnt = 99;
                break;
            }
        }
        if (non_prop_cnt == 1 && !prop_disj.empty()) {
            // Formula is G(not_trig | (hold U goal)) == G(trig -> (hold U goal))
            BddId g_not_trig = BDD_FALSE;
            for (FormulaId p : prop_disj) g_not_trig = bdd.mkOr(g_not_trig, fm.toBdd(p, bdd));
            const BddId g_trig = bdd.mkNot(g_not_trig);
            const BddId g_hold = fm.toBdd(fm.node(until_arg).lhs, bdd);
            const BddId g_goal = fm.toBdd(fm.node(until_arg).rhs, bdd);

            // State 0 (idle):
            //   not_trig | goal        -> 0 (color 0, accepting)
            //   trig & !goal & hold    -> 1 (color 1, obligated)
            //   trig & !goal & !hold   -> 2 (BOTTOM, color 1)
            // State 1 (obligated):
            //   goal                   -> 0 (color 0, accepting)
            //   !goal & hold           -> 1 (color 1, obligated)
            //   !goal & !hold          -> 2 (BOTTOM, color 1)
            const BddId s0_stay = bdd.mkOr(g_not_trig, g_goal);
            const BddId s0_obl  = bdd.mkAnd(g_trig, bdd.mkAnd(bdd.mkNot(g_goal), g_hold));
            const BddId s0_bot  = bdd.mkAnd(g_trig, bdd.mkAnd(bdd.mkNot(g_goal), bdd.mkNot(g_hold)));

            const BddId s1_done = g_goal;
            const BddId s1_stay = bdd.mkAnd(bdd.mkNot(g_goal), g_hold);
            const BddId s1_bot  = bdd.mkAnd(bdd.mkNot(g_goal), bdd.mkNot(g_hold));

            out = SymbolicDPA{};
            out.n_aps = n_aps;
            out.parity_odd = false;
            out.max_color = 1;
            out.init_state = 0;
            out.edges.resize(3);
            if (s0_stay != BDD_FALSE) out.edges[0].push_back({s0_stay, 0u, 0u});
            if (s0_obl  != BDD_FALSE) out.edges[0].push_back({s0_obl,  1u, 1u});
            if (s0_bot  != BDD_FALSE) out.edges[0].push_back({s0_bot,  2u, 1u});

            if (s1_done != BDD_FALSE) out.edges[1].push_back({s1_done, 0u, 0u});
            if (s1_stay != BDD_FALSE) out.edges[1].push_back({s1_stay, 1u, 1u});
            if (s1_bot  != BDD_FALSE) out.edges[1].push_back({s1_bot,  2u, 1u});

            out.edges[2] = {{BDD_TRUE, 2u, 1u}};
            out.is_top    = {false, false, false};
            out.is_bottom = {false, false, true};
            out = minimizeDpa(out, bdd);
            return true;
        }
    }

    return false;
}

// Compile any atomic leaf formula via fast template or full Couvreur + Piterman-Safra
SymbolicDPA compileLeaf(
    FormulaManager& fm,
    MiniBdd& bdd,
    FormulaId f,
    const LtlCompileOptions& opts
) {
    if (opts.use_fast_templates) {
        SymbolicDPA fast;
        if (tryFastTemplate(fm, bdd, f, fast)) {
            return fast;
        }
    }
    SymbolicTGBA tgba = buildSymbolicTgba(fm, bdd, f);
    SymbolicTBA tba = degeneralizeTgba(tgba, bdd);
    return tbaToDpaPiterman(tba, bdd);
}

// Compositional compiler over top-level AND / OR structure
SymbolicDPA compileRec(
    FormulaManager& fm,
    MiniBdd& bdd,
    FormulaId f,
    const LtlCompileOptions& opts
) {
    if (!opts.use_compositional) {
        return compileLeaf(fm, bdd, f, opts);
    }

    if (opts.use_fast_templates) {
        SymbolicDPA fast;
        if (tryFastTemplate(fm, bdd, f, fast)) {
            return fast;
        }
    }

    const FormulaNode n = fm.node(f);

    if (n.op == FormulaOp::AND) {
        // Group conjuncts cleanly:
        //   1. Merge all pure propositional conjuncts into one
        //   2. Merge all pure safety G(prop) conjuncts into one G(p1 & p2 & ...)
        //   3. Compile each remaining conjunct -> separate pure safety, DBAs, and general DPAs
        std::vector<FormulaId> pure_props;
        std::vector<FormulaId> safety_inners;
        std::vector<FormulaId> others;

        for (FormulaId c : n.args) {
            if (fm.isPureProp(c)) {
                pure_props.push_back(c);
            } else if (fm.isGlobally(c) && fm.isPureProp(fm.node(c).rhs)) {
                safety_inners.push_back(fm.node(c).rhs);
            } else {
                others.push_back(c);
            }
        }

        std::vector<SymbolicDPA> safeties;
        std::vector<SymbolicDPA> dbas;
        std::vector<SymbolicDPA> generals;

        if (!pure_props.empty()) {
            safeties.push_back(compileLeaf(fm, bdd, fm.mkAnd(pure_props), opts));
        }
        if (!safety_inners.empty()) {
            safeties.push_back(compileLeaf(fm, bdd, fm.mkGlobally(fm.mkAnd(safety_inners)), opts));
        }

        for (FormulaId c : others) {
            SymbolicDPA sub = compileRec(fm, bdd, c, opts);
            if (sub.is_bottom[sub.init_state]) return makeBottomDpa(fm.numAps());
            if (sub.is_top[sub.init_state]) continue;

            if (isPureSafetyDpa(sub) || isPureCoSafetyDpa(sub)) {
                safeties.push_back(std::move(sub));
            } else if (isMinEvenBuchiDpa(sub)) {
                dbas.push_back(std::move(sub));
            } else {
                generals.push_back(std::move(sub));
            }
        }

        // Combine all DBAs in one optimal k-way greedy round-robin product first!
        if (dbas.size() >= 2) {
            // Sort smallest first for fast symbolic pruning
            std::sort(dbas.begin(), dbas.end(), [](const SymbolicDPA& x, const SymbolicDPA& y) {
                return x.numStates() < y.numStates();
            });
            generals.push_back(productAndBuchiDpas(dbas, bdd));
        } else if (dbas.size() == 1) {
            generals.push_back(std::move(dbas[0]));
        }

        // Start with combined safety/co-safety filters (shrinks reachable product early!)
        SymbolicDPA acc = makeTopDpa(fm.numAps());
        for (const auto& s : safeties) {
            acc = productAndDpa(acc, s, bdd);
            if (acc.is_bottom[acc.init_state]) return acc;
        }

        // Combine remaining general DPAs smallest-first via Zielonka-Tree Memory product
        std::sort(generals.begin(), generals.end(), [](const SymbolicDPA& x, const SymbolicDPA& y) {
            return x.numStates() < y.numStates();
        });
        for (const auto& g : generals) {
            acc = productAndDpa(acc, g, bdd);
            if (acc.is_bottom[acc.init_state]) return acc;
        }
        return minimizeDpa(acc, bdd);
    }

    if (n.op == FormulaOp::OR) {
        // By De Morgan duality: A | B | C = !( !A & !B & !C )
        // Notice this automatically turns DCA | DCA | ... into greedy k-way DBA conjunction!
        std::vector<FormulaId> neg_args;
        neg_args.reserve(n.args.size());
        for (FormulaId c : n.args) neg_args.push_back(fm.mkNot(c));
        SymbolicDPA neg_dpa = compileRec(fm, bdd, fm.mkAnd(neg_args), opts);
        return minimizeDpa(complementDpa(neg_dpa), bdd);
    }

    return compileLeaf(fm, bdd, f, opts);
}

} // namespace

SymbolicDPA compileFormulaToDpa(
    FormulaManager& fm,
    MiniBdd& bdd,
    FormulaId formula,
    const LtlCompileOptions& opts
) {
    return compileRec(fm, bdd, formula, opts);
}

LtlCompileResult compileLtlToDpa(
    const std::string& ltl_formula,
    const std::vector<std::string>& ap_names,
    const LtlCompileOptions& opts
) {
    FormulaManager fm(ap_names);
    const FormulaId root = fm.parse(ltl_formula);

    LtlCompileResult res;
    res.dpa = compileFormulaToDpa(fm, res.bdd, root, opts);
    res.ap_used.assign(ap_names.size(), 0);
    const uint64_t used_mask = fm.collectUsedAps(root);
    for (size_t i = 0; i < ap_names.size(); ++i) {
        if (i < 64u && ((used_mask >> i) & 1ULL) != 0ULL) {
            res.ap_used[i] = 1;
        }
    }
    return res;
}

} // namespace omega_ltl
