/*
 * SymbolicDpa.cpp
 *
 * Clean-room Symbolic DPA operations:
 *   - Tarjan SCC & exact recursive parity emptiness check
 *   - Exact TOP / BOTTOM sink detection & canonical collapse
 *   - Cross-SCC transient edge color normalization & priority compression
 *   - Exact symbolic Moore bisimulation quotient minimization
 *   - Exact Zielonka-Tree Memory (ZTM) product for arbitrary min-parity DPAs
 *   - Greedy k-way DBA round-robin degeneralization product
 */

#include "omega_ltl/SymbolicDpa.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <map>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace omega_ltl {

namespace {

inline bool isAcceptingColor(uint32_t c, bool parity_odd) {
    return ((c & 1u) == 1u) == parity_odd;
}

// Merge parallel edges in a state sharing the same (succ, color)
std::vector<SymDpaEdge> mergeStateEdges(const std::vector<SymDpaEdge>& raw, MiniBdd& bdd) {
    std::map<std::pair<uint32_t, uint32_t>, BddId> merged;
    for (const auto& e : raw) {
        if (e.guard == BDD_FALSE) continue;
        auto key = std::make_pair(e.succ, e.color);
        auto it = merged.find(key);
        if (it == merged.end()) {
            merged.emplace(key, e.guard);
        } else {
            it->second = bdd.mkOr(it->second, e.guard);
        }
    }
    std::vector<SymDpaEdge> out;
    out.reserve(merged.size());
    for (const auto& kv : merged) {
        if (kv.second != BDD_FALSE) {
            out.push_back(SymDpaEdge{kv.second, kv.first.first, kv.first.second});
        }
    }
    return out;
}

// Tarjan SCC on a subset of vertices `active` and optional forbidden edge color filter
struct SimpleEdge {
    uint32_t succ;
    uint32_t color;
};

void tarjanSccs(
    const std::vector<std::vector<SimpleEdge>>& adj,
    const std::vector<uint8_t>& active,
    uint32_t min_allowed_color,
    std::vector<std::vector<uint32_t>>& out_sccs
) {
    const uint32_t n = static_cast<uint32_t>(adj.size());
    std::vector<int32_t> idx(n, -1), low(n, 0);
    std::vector<uint8_t> on_stack(n, 0);
    std::vector<uint32_t> stk;
    int32_t cur_idx = 0;

    // Iterative Tarjan to prevent stack overflow on large DPAs
    struct Frame {
        uint32_t u;
        size_t ei;
    };
    std::vector<Frame> call_stk;

    for (uint32_t start = 0; start < n; ++start) {
        if (!active[start] || idx[start] != -1) continue;

        idx[start] = low[start] = cur_idx++;
        stk.push_back(start);
        on_stack[start] = 1;
        call_stk.push_back({start, 0});

        while (!call_stk.empty()) {
            Frame& fr = call_stk.back();
            const uint32_t u = fr.u;
            if (fr.ei < adj[u].size()) {
                const SimpleEdge e = adj[u][fr.ei++];
                if (e.color < min_allowed_color) continue;
                const uint32_t v = e.succ;
                if (!active[v]) continue;
                if (idx[v] == -1) {
                    idx[v] = low[v] = cur_idx++;
                    stk.push_back(v);
                    on_stack[v] = 1;
                    call_stk.push_back({v, 0});
                } else if (on_stack[v]) {
                    low[u] = std::min(low[u], idx[v]);
                }
            } else {
                call_stk.pop_back();
                if (!call_stk.empty()) {
                    low[call_stk.back().u] = std::min(low[call_stk.back().u], low[u]);
                }
                if (low[u] == idx[u]) {
                    std::vector<uint32_t> comp;
                    while (true) {
                        const uint32_t w = stk.back();
                        stk.pop_back();
                        on_stack[w] = 0;
                        comp.push_back(w);
                        if (w == u) break;
                    }
                    out_sccs.push_back(std::move(comp));
                }
            }
        }
    }
}

// Recursive exact transition-parity non-emptiness check within vertex set `nodes`
bool hasAcceptingCycleInSet(
    const std::vector<std::vector<SimpleEdge>>& adj,
    const std::vector<uint32_t>& nodes,
    uint32_t min_allowed_color,
    bool parity_odd
) {
    if (nodes.empty()) return false;
    const size_t n = adj.size();
    std::vector<uint8_t> active(n, 0);
    for (uint32_t u : nodes) active[u] = 1;

    std::vector<std::vector<uint32_t>> sccs;
    tarjanSccs(adj, active, min_allowed_color, sccs);

    std::vector<uint8_t> in_comp(n, 0);
    for (const auto& comp : sccs) {
        for (uint32_t u : comp) in_comp[u] = 1;

        uint32_t c_min = std::numeric_limits<uint32_t>::max();
        for (uint32_t u : comp) {
            for (const auto& e : adj[u]) {
                if (e.color >= min_allowed_color && in_comp[e.succ]) {
                    c_min = std::min(c_min, e.color);
                }
            }
        }

        for (uint32_t u : comp) in_comp[u] = 0;

        if (c_min == std::numeric_limits<uint32_t>::max()) {
            // Trivial SCC with no internal edge -> no cycle
            continue;
        }
        if (isAcceptingColor(c_min, parity_odd)) {
            return true;
        }
        // Rejecting minimum color: remove edges of color <= c_min inside comp and recurse
        if (hasAcceptingCycleInSet(adj, comp, c_min + 1u, parity_odd)) {
            return true;
        }
    }
    return false;
}

// Compute which states can reach an accepting cycle (i.e. NOT bottom / non-empty language)
std::vector<uint8_t> computeNonEmptyStates(const SymbolicDPA& dpa) {
    const size_t n = dpa.numStates();
    std::vector<std::vector<SimpleEdge>> adj(n);
    std::vector<std::vector<uint32_t>> rev_adj(n);
    for (size_t u = 0; u < n; ++u) {
        for (const auto& e : dpa.edges[u]) {
            if (e.guard == BDD_FALSE) continue;
            adj[u].push_back({e.succ, e.color});
            rev_adj[e.succ].push_back(static_cast<uint32_t>(u));
        }
    }

    std::vector<uint8_t> all_active(n, 1);
    std::vector<std::vector<uint32_t>> sccs;
    tarjanSccs(adj, all_active, 0u, sccs);

    std::vector<uint8_t> non_empty(n, 0);
    std::deque<uint32_t> q;
    for (const auto& comp : sccs) {
        if (hasAcceptingCycleInSet(adj, comp, 0u, dpa.parity_odd)) {
            for (uint32_t u : comp) {
                if (!non_empty[u]) {
                    non_empty[u] = 1;
                    q.push_back(u);
                }
            }
        }
    }

    // Reverse BFS: any state that can reach a non-empty SCC is also non-empty
    while (!q.empty()) {
        const uint32_t v = q.front();
        q.pop_front();
        for (uint32_t u : rev_adj[v]) {
            if (!non_empty[u]) {
                non_empty[u] = 1;
                q.push_back(u);
            }
        }
    }
    return non_empty;
}

// Reachability pruning from init_state (renumbers init_state to 0)
SymbolicDPA pruneUnreachable(const SymbolicDPA& dpa) {
    const size_t n = dpa.numStates();
    if (n == 0) return makeBottomDpa(dpa.n_aps);

    std::vector<int32_t> remap(n, -1);
    std::vector<uint32_t> order;
    order.reserve(n);
    remap[dpa.init_state] = 0;
    order.push_back(dpa.init_state);

    for (size_t i = 0; i < order.size(); ++i) {
        const uint32_t u = order[i];
        for (const auto& e : dpa.edges[u]) {
            if (e.guard == BDD_FALSE) continue;
            if (remap[e.succ] == -1) {
                remap[e.succ] = static_cast<int32_t>(order.size());
                order.push_back(e.succ);
            }
        }
    }

    SymbolicDPA out;
    out.n_aps = dpa.n_aps;
    out.parity_odd = dpa.parity_odd;
    out.max_color = dpa.max_color;
    out.init_state = 0;
    out.edges.resize(order.size());
    out.is_top.resize(order.size(), false);
    out.is_bottom.resize(order.size(), false);

    for (size_t ni = 0; ni < order.size(); ++ni) {
        const uint32_t old_u = order[ni];
        out.is_top[ni]    = (old_u < dpa.is_top.size()) ? dpa.is_top[old_u] : false;
        out.is_bottom[ni] = (old_u < dpa.is_bottom.size()) ? dpa.is_bottom[old_u] : false;
        for (const auto& e : dpa.edges[old_u]) {
            if (e.guard == BDD_FALSE) continue;
            out.edges[ni].push_back(SymDpaEdge{
                e.guard,
                static_cast<uint32_t>(remap[e.succ]),
                e.color
            });
        }
    }
    return out;
}

// =========================================================================
// Generalized Zielonka-Tree Memory (ZTM) for Conjunction of Two Min-Parity DPAs
// =========================================================================
struct ZielonkaTreeMemory {
    struct ZNode {
        uint32_t a_lo;
        uint32_t b_lo;
        uint32_t depth;
        int32_t parent;
        int32_t child_idx_in_parent;
        std::vector<int32_t> children;
        int32_t leftmost_leaf;
    };

    bool parity_odd = false;
    uint32_t max_color = 0;
    std::vector<ZNode> nodes;
    std::vector<int32_t> leaves; // node indices of all leaves

    void build(bool pA, uint32_t kA, bool pB, uint32_t kB) {
        nodes.clear();
        leaves.clear();
        const bool root_acc = (!pA) && (!pB);
        parity_odd = !root_acc;
        max_color = 0;

        auto buildRec = [&](auto&& self, uint32_t a_lo, uint32_t b_lo, uint32_t depth,
                            int32_t parent, int32_t cidx) -> int32_t {
            const int32_t id = static_cast<int32_t>(nodes.size());
            nodes.push_back(ZNode{a_lo, b_lo, depth, parent, cidx, {}, -1});
            max_color = std::max(max_color, depth);

            const bool accA = ((a_lo & 1u) == 1u) == pA;
            const bool accB = ((b_lo & 1u) == 1u) == pB;
            const bool is_acc = accA && accB;

            if (is_acc) {
                // Accepting node: drop a_lo OR drop b_lo (maximal rejecting children)
                if (a_lo + 1u <= kA) {
                    const int32_t ch = self(self, a_lo + 1u, b_lo, depth + 1u, id,
                                            static_cast<int32_t>(nodes[id].children.size()));
                    nodes[id].children.push_back(ch);
                }
                if (b_lo + 1u <= kB) {
                    const int32_t ch = self(self, a_lo, b_lo + 1u, depth + 1u, id,
                                            static_cast<int32_t>(nodes[id].children.size()));
                    nodes[id].children.push_back(ch);
                }
            } else {
                // Rejecting node: must advance all rejecting components to reach maximal accepting child
                const uint32_t a_next = accA ? a_lo : (a_lo + 1u);
                const uint32_t b_next = accB ? b_lo : (b_lo + 1u);
                if (a_next <= kA && b_next <= kB) {
                    const int32_t ch = self(self, a_next, b_next, depth + 1u, id, 0);
                    nodes[id].children.push_back(ch);
                }
            }

            if (nodes[id].children.empty()) {
                nodes[id].leftmost_leaf = static_cast<int32_t>(leaves.size());
                leaves.push_back(id);
            } else {
                nodes[id].leftmost_leaf = nodes[nodes[id].children[0]].leftmost_leaf;
            }
            return id;
        };

        buildRec(buildRec, 0u, 0u, 0u, -1, 0);
    }

    // Step memory state `leaf_idx` upon observing color pair (cA, cB)
    // Returns (next_leaf_idx, emitted_color)
    inline std::pair<uint32_t, uint32_t> step(uint32_t leaf_idx, uint32_t cA, uint32_t cB) const {
        int32_t cur = leaves[leaf_idx];
        int32_t came_from_child = -1;
        while (cur >= 0) {
            const ZNode& zn = nodes[cur];
            if (cA >= zn.a_lo && cB >= zn.b_lo) {
                const uint32_t emitted = zn.depth;
                if (came_from_child >= 0 && zn.children.size() > 1) {
                    const size_t next_ci = (static_cast<size_t>(came_from_child) + 1u) % zn.children.size();
                    const int32_t next_child = zn.children[next_ci];
                    return {static_cast<uint32_t>(nodes[next_child].leftmost_leaf), emitted};
                }
                return {leaf_idx, emitted};
            }
            came_from_child = zn.child_idx_in_parent;
            cur = zn.parent;
        }
        // Unreachable since root has (0, 0) <= (cA, cB)
        return {leaf_idx, 0u};
    }
};

} // namespace

std::pair<uint32_t, uint32_t> SymbolicDPA::evalTransition(
    const MiniBdd& bdd, uint32_t q, uint64_t letter
) const {
    for (const auto& e : edges[q]) {
        if (bdd.eval(e.guard, letter)) {
            return {e.succ, e.color};
        }
    }
    throw std::runtime_error("SymbolicDPA::evalTransition: incomplete guard partition at state " + std::to_string(q));
}

DecisionTreeData SymbolicDPA::buildDecisionTree(MiniBdd& bdd) const {
    DecisionTreeData dt;
    dt.state_roots.resize(edges.size(), -1);
    for (size_t q = 0; q < edges.size(); ++q) {
        std::vector<std::tuple<BddId, uint32_t, uint32_t>> raw;
        raw.reserve(edges[q].size());
        for (const auto& e : edges[q]) {
            raw.emplace_back(e.guard, e.succ, e.color);
        }
        dt.state_roots[q] = bdd.appendDecisionTree(raw, dt);
    }
    return dt;
}

SymbolicDPA makeTopDpa(size_t n_aps) {
    SymbolicDPA d;
    d.n_aps = n_aps;
    d.parity_odd = false;
    d.max_color = 0;
    d.init_state = 0;
    d.edges = {{{BDD_TRUE, 0u, 0u}}};
    d.is_top = {true};
    d.is_bottom = {false};
    return d;
}

SymbolicDPA makeBottomDpa(size_t n_aps) {
    SymbolicDPA d;
    d.n_aps = n_aps;
    d.parity_odd = false;
    d.max_color = 1;
    d.init_state = 0;
    d.edges = {{{BDD_TRUE, 0u, 1u}}};
    d.is_top = {false};
    d.is_bottom = {true};
    return d;
}

SymbolicDPA complementDpa(const SymbolicDPA& dpa) {
    SymbolicDPA c = dpa;
    c.parity_odd = !dpa.parity_odd;
    c.is_top = dpa.is_bottom;
    c.is_bottom = dpa.is_top;
    return c;
}

bool isDpaEmpty(const SymbolicDPA& dpa) {
    if (dpa.numStates() == 0) return true;
    auto non_empty = computeNonEmptyStates(dpa);
    return non_empty[dpa.init_state] == 0;
}

bool isMinEvenBuchiDpa(const SymbolicDPA& d) {
    if (d.parity_odd) return false;
    for (size_t q = 0; q < d.numStates(); ++q) {
        if (d.is_top[q] || d.is_bottom[q]) continue;
        for (const auto& e : d.edges[q]) {
            if (d.is_top[e.succ] || d.is_bottom[e.succ]) continue;
            if (e.color > 1u) return false;
        }
    }
    return true;
}

bool isPureSafetyDpa(const SymbolicDPA& d) {
    for (size_t q = 0; q < d.numStates(); ++q) {
        if (d.is_top[q] || d.is_bottom[q]) continue;
        for (const auto& e : d.edges[q]) {
            if (d.is_bottom[e.succ]) continue;
            if (!isAcceptingColor(e.color, d.parity_odd)) return false;
        }
    }
    return true;
}

bool isPureCoSafetyDpa(const SymbolicDPA& d) {
    for (size_t q = 0; q < d.numStates(); ++q) {
        if (d.is_top[q] || d.is_bottom[q]) continue;
        for (const auto& e : d.edges[q]) {
            if (d.is_top[e.succ]) continue;
            if (isAcceptingColor(e.color, d.parity_odd)) return false;
        }
    }
    return true;
}

SymbolicDPA minimizeDpa(const SymbolicDPA& input, MiniBdd& bdd) {
    // 1. Prune unreachable states
    SymbolicDPA d = pruneUnreachable(input);
    const size_t n0 = d.numStates();
    if (n0 == 0) return makeBottomDpa(input.n_aps);

    // 2. Exact sink detection (BOTTOM = empty language, TOP = empty complement language)
    auto non_empty = computeNonEmptyStates(d);
    SymbolicDPA comp = complementDpa(d);
    auto comp_non_empty = computeNonEmptyStates(comp);

    d.is_bottom.assign(n0, false);
    d.is_top.assign(n0, false);
    for (size_t q = 0; q < n0; ++q) {
        if (!non_empty[q])      d.is_bottom[q] = true;
        if (!comp_non_empty[q]) d.is_top[q] = true;
    }

    // Trivial universal / empty DPA shortcut
    if (d.is_top[0])    return makeTopDpa(d.n_aps);
    if (d.is_bottom[0]) return makeBottomDpa(d.n_aps);

    // Collapse all TOP states into one canonical TOP sink and all BOTTOM into one canonical BOTTOM sink
    {
        int32_t top_id = -1, bot_id = -1;
        std::vector<uint32_t> remap(n0, 0);
        uint32_t next_id = 0;
        for (size_t q = 0; q < n0; ++q) {
            if (d.is_top[q]) {
                if (top_id == -1) top_id = static_cast<int32_t>(next_id++);
                remap[q] = static_cast<uint32_t>(top_id);
            } else if (d.is_bottom[q]) {
                if (bot_id == -1) bot_id = static_cast<int32_t>(next_id++);
                remap[q] = static_cast<uint32_t>(bot_id);
            } else {
                remap[q] = next_id++;
            }
        }

        const uint32_t acc_c = d.parity_odd ? 1u : 0u;
        const uint32_t rej_c = d.parity_odd ? 0u : 1u;

        SymbolicDPA collapsed;
        collapsed.n_aps = d.n_aps;
        collapsed.parity_odd = d.parity_odd;
        collapsed.init_state = remap[0];
        collapsed.edges.resize(next_id);
        collapsed.is_top.assign(next_id, false);
        collapsed.is_bottom.assign(next_id, false);

        if (top_id != -1) {
            collapsed.is_top[top_id] = true;
            collapsed.edges[top_id] = {{BDD_TRUE, static_cast<uint32_t>(top_id), acc_c}};
        }
        if (bot_id != -1) {
            collapsed.is_bottom[bot_id] = true;
            collapsed.edges[bot_id] = {{BDD_TRUE, static_cast<uint32_t>(bot_id), rej_c}};
        }

        for (size_t q = 0; q < n0; ++q) {
            if (d.is_top[q] || d.is_bottom[q]) continue;
            const uint32_t nq = remap[q];
            std::vector<SymDpaEdge> raw;
            raw.reserve(d.edges[q].size());
            for (const auto& e : d.edges[q]) {
                if (e.guard == BDD_FALSE) continue;
                const uint32_t ns = remap[e.succ];
                uint32_t col = e.color;
                // Transient edges into sinks never recur infinitely; normalize their colors
                if (collapsed.is_top[ns])    col = acc_c;
                if (collapsed.is_bottom[ns]) col = rej_c;
                raw.push_back(SymDpaEdge{e.guard, ns, col});
            }
            collapsed.edges[nq] = mergeStateEdges(raw, bdd);
        }
        d = pruneUnreachable(collapsed);
    }

    // 3. SCC decomposition + transient cross-SCC edge normalization + color compression
    {
        const size_t n = d.numStates();
        std::vector<std::vector<SimpleEdge>> adj(n);
        uint32_t max_c = 0;
        for (size_t u = 0; u < n; ++u) {
            for (const auto& e : d.edges[u]) {
                adj[u].push_back({e.succ, e.color});
                max_c = std::max(max_c, e.color);
            }
        }
        std::vector<uint8_t> all_active(n, 1);
        std::vector<std::vector<uint32_t>> sccs;
        tarjanSccs(adj, all_active, 0u, sccs);

        std::vector<uint32_t> scc_id(n, 0);
        std::vector<uint8_t> scc_has_cycle(sccs.size(), 0);
        for (size_t si = 0; si < sccs.size(); ++si) {
            for (uint32_t u : sccs[si]) scc_id[u] = static_cast<uint32_t>(si);
        }
        for (size_t u = 0; u < n; ++u) {
            for (const auto& e : d.edges[u]) {
                if (scc_id[e.succ] == scc_id[u]) scc_has_cycle[scc_id[u]] = 1;
            }
        }

        // Collect colors actually used inside non-sink cyclic SCCs
        std::vector<uint8_t> used(max_c + 3u, 0);
        bool any_cyclic_non_sink = false;
        for (size_t u = 0; u < n; ++u) {
            if (d.is_top[u] || d.is_bottom[u]) continue;
            for (const auto& e : d.edges[u]) {
                if (scc_id[e.succ] == scc_id[u]) {
                    used[e.color] = 1;
                    any_cyclic_non_sink = true;
                }
            }
        }

        if (!any_cyclic_non_sink) {
            // Purely acyclic non-sink states (all runs end in TOP or BOTTOM)
            d.parity_odd = false;
            d.max_color = 1;
            for (size_t u = 0; u < n; ++u) {
                for (auto& e : d.edges[u]) {
                    e.color = d.is_bottom[e.succ] ? 1u : 0u;
                }
                d.edges[u] = mergeStateEdges(d.edges[u], bdd);
            }
        } else {
            // Find min used color
            uint32_t min_used = 0;
            while (min_used < used.size() && !used[min_used]) ++min_used;

            // Compress colors while preserving parity; shift min_used -> 0 (flipping parity_odd if min_used is odd)
            const bool flip_parity = (min_used & 1u) != 0u;
            const bool new_parity_odd = flip_parity ? !d.parity_odd : d.parity_odd;

            std::vector<uint32_t> cmap(max_c + 3u, 0u);
            uint32_t cur_c = 0u;
            for (uint32_t c = min_used; c < used.size(); ++c) {
                if (used[c]) {
                    const bool orig_acc = isAcceptingColor(c, d.parity_odd);
                    if (isAcceptingColor(cur_c, new_parity_odd) != orig_acc) {
                        cur_c++;
                    }
                    cmap[c] = cur_c;
                }
            }

            // Ensure sinks have valid colors within [0, max_color]
            uint32_t new_max_c = cur_c;
            const uint32_t top_c = new_parity_odd ? 1u : 0u;
            const uint32_t bot_c = new_parity_odd ? 0u : 1u;
            bool has_top = false, has_bot = false;
            for (size_t u = 0; u < n; ++u) {
                if (d.is_top[u]) has_top = true;
                if (d.is_bottom[u]) has_bot = true;
            }
            if (has_top) new_max_c = std::max(new_max_c, top_c);
            if (has_bot) new_max_c = std::max(new_max_c, bot_c);

            // Remap in-SCC colors and normalize cross-SCC transient edges to new_max_c
            d.parity_odd = new_parity_odd;
            d.max_color = new_max_c;
            for (size_t u = 0; u < n; ++u) {
                if (d.is_top[u]) {
                    d.edges[u] = {{BDD_TRUE, static_cast<uint32_t>(u), top_c}};
                    continue;
                }
                if (d.is_bottom[u]) {
                    d.edges[u] = {{BDD_TRUE, static_cast<uint32_t>(u), bot_c}};
                    continue;
                }
                for (auto& e : d.edges[u]) {
                    if (scc_id[e.succ] == scc_id[u]) {
                        e.color = cmap[e.color];
                    } else if (d.is_top[e.succ]) {
                        e.color = top_c;
                    } else if (d.is_bottom[e.succ]) {
                        e.color = bot_c;
                    } else {
                        e.color = new_max_c; // transient cross-SCC edge: least significant priority
                    }
                }
                d.edges[u] = mergeStateEdges(d.edges[u], bdd);
            }
        }
    }

    // 4. Exact symbolic Moore bisimulation partition refinement
    {
        const size_t n = d.numStates();
        std::vector<uint32_t> blk(n, 0);
        for (size_t q = 0; q < n; ++q) {
            if (d.is_top[q])         blk[q] = 1;
            else if (d.is_bottom[q]) blk[q] = 2;
            else                     blk[q] = 0;
        }
        // Compact initial block IDs
        auto reindexBlocks = [](std::vector<uint32_t>& b) -> size_t {
            std::map<uint32_t, uint32_t> mp;
            for (uint32_t& x : b) {
                auto it = mp.find(x);
                if (it == mp.end()) {
                    const uint32_t nid = static_cast<uint32_t>(mp.size());
                    mp.emplace(x, nid);
                    x = nid;
                } else {
                    x = it->second;
                }
            }
            return mp.size();
        };

        size_t num_blks = reindexBlocks(blk);

        while (true) {
            using Sig = std::vector<std::tuple<uint32_t, uint32_t, BddId>>;
            std::map<std::pair<uint32_t, Sig>, uint32_t> sig_map;
            std::vector<uint32_t> new_blk(n, 0);

            for (size_t q = 0; q < n; ++q) {
                // Group edges by (blk[succ], color) and OR their canonical BDD guards
                std::map<std::pair<uint32_t, uint32_t>, BddId> grouped;
                for (const auto& e : d.edges[q]) {
                    auto key = std::make_pair(blk[e.succ], e.color);
                    auto it = grouped.find(key);
                    if (it == grouped.end()) grouped.emplace(key, e.guard);
                    else it->second = bdd.mkOr(it->second, e.guard);
                }
                Sig sig;
                sig.reserve(grouped.size());
                for (const auto& kv : grouped) {
                    sig.emplace_back(kv.first.first, kv.first.second, kv.second);
                }

                auto full_key = std::make_pair(blk[q], std::move(sig));
                auto it = sig_map.find(full_key);
                if (it == sig_map.end()) {
                    const uint32_t nid = static_cast<uint32_t>(sig_map.size());
                    sig_map.emplace(std::move(full_key), nid);
                    new_blk[q] = nid;
                } else {
                    new_blk[q] = it->second;
                }
            }

            if (sig_map.size() == num_blks) break;
            num_blks = sig_map.size();
            blk.swap(new_blk);
        }

        if (num_blks < n) {
            // Build quotient DPA
            std::vector<uint32_t> rep(num_blks, 0);
            for (size_t q = 0; q < n; ++q) rep[blk[q]] = static_cast<uint32_t>(q);

            SymbolicDPA qdpa;
            qdpa.n_aps = d.n_aps;
            qdpa.parity_odd = d.parity_odd;
            qdpa.max_color = d.max_color;
            qdpa.init_state = blk[0];
            qdpa.edges.resize(num_blks);
            qdpa.is_top.resize(num_blks, false);
            qdpa.is_bottom.resize(num_blks, false);

            for (size_t b = 0; b < num_blks; ++b) {
                const uint32_t r = rep[b];
                qdpa.is_top[b]    = d.is_top[r];
                qdpa.is_bottom[b] = d.is_bottom[r];
                std::vector<SymDpaEdge> raw;
                raw.reserve(d.edges[r].size());
                for (const auto& e : d.edges[r]) {
                    raw.push_back(SymDpaEdge{e.guard, blk[e.succ], e.color});
                }
                qdpa.edges[b] = mergeStateEdges(raw, bdd);
            }
            d = pruneUnreachable(qdpa);
        }
    }

    // Recompute exact max_color
    uint32_t final_max_c = 0;
    for (const auto& elist : d.edges) {
        for (const auto& e : elist) final_max_c = std::max(final_max_c, e.color);
    }
    d.max_color = final_max_c;
    return d;
}

SymbolicDPA productAndDpa(const SymbolicDPA& a, const SymbolicDPA& b, MiniBdd& bdd) {
    const size_t n_aps = std::max(a.n_aps, b.n_aps);
    if (a.is_bottom[a.init_state] || b.is_bottom[b.init_state]) return makeBottomDpa(n_aps);
    if (a.is_top[a.init_state]) return b;
    if (b.is_top[b.init_state]) return a;

    // Fast path 1: One operand is pure safety or pure co-safety (ZERO extra memory states!)
    const bool a_safety   = isPureSafetyDpa(a);
    const bool b_safety   = isPureSafetyDpa(b);
    const bool a_cosafety = !a_safety && isPureCoSafetyDpa(a);
    const bool b_cosafety = !b_safety && isPureCoSafetyDpa(b);

    if (a_safety || b_safety || a_cosafety || b_cosafety) {
        // Put the simple (safety or co-safety) operand in `simp`, the general one in `gen`
        const bool a_is_simp = (a_safety || a_cosafety);
        const SymbolicDPA& simp = a_is_simp ? a : b;
        const SymbolicDPA& gen  = a_is_simp ? b : a;
        const bool simp_is_cosafety = a_is_simp ? a_cosafety : b_cosafety;

        SymbolicDPA prod;
        prod.n_aps = n_aps;
        prod.parity_odd = gen.parity_odd;
        const uint32_t rej_c = gen.parity_odd ? 0u : 1u;
        const uint32_t acc_c = gen.parity_odd ? 1u : 0u;
        prod.max_color = std::max({gen.max_color, rej_c, acc_c});
        prod.init_state = 0;

        static constexpr uint32_t BOT_SENTINEL = std::numeric_limits<uint32_t>::max();
        static constexpr uint32_t TOP_SENTINEL = std::numeric_limits<uint32_t>::max() - 1u;

        std::map<std::pair<uint32_t, uint32_t>, uint32_t> state_map;
        std::vector<std::pair<uint32_t, uint32_t>> states;

        auto getState = [&](uint32_t qs, uint32_t qg) -> uint32_t {
            if (simp.is_bottom[qs] || gen.is_bottom[qg]) {
                qs = BOT_SENTINEL; qg = BOT_SENTINEL;
            } else if (simp.is_top[qs] && gen.is_top[qg]) {
                qs = TOP_SENTINEL; qg = TOP_SENTINEL;
            }
            auto key = std::make_pair(qs, qg);
            auto it = state_map.find(key);
            if (it != state_map.end()) return it->second;
            const uint32_t id = static_cast<uint32_t>(states.size());
            state_map.emplace(key, id);
            states.push_back(key);
            prod.edges.emplace_back();
            prod.is_top.push_back(qs == TOP_SENTINEL);
            prod.is_bottom.push_back(qs == BOT_SENTINEL);
            return id;
        };

        getState(simp.init_state, gen.init_state);

        for (size_t i = 0; i < states.size(); ++i) {
            const auto [qs, qg] = states[i];
            if (qs == BOT_SENTINEL) {
                prod.edges[i] = {{BDD_TRUE, static_cast<uint32_t>(i), rej_c}};
                continue;
            }
            if (qs == TOP_SENTINEL) {
                prod.edges[i] = {{BDD_TRUE, static_cast<uint32_t>(i), acc_c}};
                continue;
            }
            std::vector<SymDpaEdge> raw;
            for (const auto& es : simp.edges[qs]) {
                for (const auto& eg : gen.edges[qg]) {
                    const BddId g = bdd.mkAnd(es.guard, eg.guard);
                    if (g == BDD_FALSE) continue;
                    const uint32_t ns = getState(es.succ, eg.succ);
                    uint32_t col = eg.color;
                    if (prod.is_bottom[ns]) {
                        col = rej_c;
                    } else if (prod.is_top[ns]) {
                        col = acc_c;
                    } else if (simp_is_cosafety && !simp.is_top[es.succ]) {
                        col = rej_c;
                    }
                    raw.push_back(SymDpaEdge{g, ns, col});
                }
            }
            prod.edges[i] = mergeStateEdges(raw, bdd);
        }
        return minimizeDpa(prod, bdd);
    }

    // General case: Exact Zielonka-Tree Memory (ZTM) product over (qA, qB, mem_leaf)
    ZielonkaTreeMemory ztm;
    ztm.build(a.parity_odd, a.max_color, b.parity_odd, b.max_color);

    SymbolicDPA prod;
    prod.n_aps = n_aps;
    prod.parity_odd = ztm.parity_odd;
    const uint32_t rej_c = ztm.parity_odd ? 0u : 1u;
    const uint32_t acc_c = ztm.parity_odd ? 1u : 0u;
    prod.max_color = std::max({ztm.max_color, rej_c, acc_c});
    prod.init_state = 0;

    static constexpr uint32_t BOT_SENTINEL = std::numeric_limits<uint32_t>::max();
    static constexpr uint32_t TOP_SENTINEL = std::numeric_limits<uint32_t>::max() - 1u;

    using StateKey = std::tuple<uint32_t, uint32_t, uint32_t>;
    std::map<StateKey, uint32_t> state_map;
    std::vector<StateKey> states;

    auto getState = [&](uint32_t qa, uint32_t qb, uint32_t m) -> uint32_t {
        if (a.is_bottom[qa] || b.is_bottom[qb]) {
            qa = BOT_SENTINEL; qb = BOT_SENTINEL; m = 0;
        } else if (a.is_top[qa] && b.is_top[qb]) {
            qa = TOP_SENTINEL; qb = TOP_SENTINEL; m = 0;
        }
        StateKey key{qa, qb, m};
        auto it = state_map.find(key);
        if (it != state_map.end()) return it->second;
        const uint32_t id = static_cast<uint32_t>(states.size());
        state_map.emplace(key, id);
        states.push_back(key);
        prod.edges.emplace_back();
        prod.is_top.push_back(qa == TOP_SENTINEL);
        prod.is_bottom.push_back(qa == BOT_SENTINEL);
        return id;
    };

    getState(a.init_state, b.init_state, 0u);

    for (size_t i = 0; i < states.size(); ++i) {
        const auto [qa, qb, m] = states[i];
        if (qa == BOT_SENTINEL) {
            prod.edges[i] = {{BDD_TRUE, static_cast<uint32_t>(i), rej_c}};
            continue;
        }
        if (qa == TOP_SENTINEL) {
            prod.edges[i] = {{BDD_TRUE, static_cast<uint32_t>(i), acc_c}};
            continue;
        }
        std::vector<SymDpaEdge> raw;
        for (const auto& ea : a.edges[qa]) {
            for (const auto& eb : b.edges[qb]) {
                const BddId g = bdd.mkAnd(ea.guard, eb.guard);
                if (g == BDD_FALSE) continue;
                const auto [nm, col] = ztm.step(m, ea.color, eb.color);
                const uint32_t ns = getState(ea.succ, eb.succ, nm);
                uint32_t final_c = col;
                if (prod.is_bottom[ns]) final_c = rej_c;
                else if (prod.is_top[ns]) final_c = acc_c;
                raw.push_back(SymDpaEdge{g, ns, final_c});
            }
        }
        prod.edges[i] = mergeStateEdges(raw, bdd);
    }

    return minimizeDpa(prod, bdd);
}

SymbolicDPA productAndBuchiDpas(const std::vector<SymbolicDPA>& dbas, MiniBdd& bdd) {
    if (dbas.empty()) return makeTopDpa(0);
    if (dbas.size() == 1) return dbas[0];

    size_t n_aps = 0;
    for (const auto& d : dbas) {
        n_aps = std::max(n_aps, d.n_aps);
        if (d.is_bottom[d.init_state]) return makeBottomDpa(n_aps);
    }

    const size_t k = dbas.size();
    SymbolicDPA prod;
    prod.n_aps = n_aps;
    prod.parity_odd = false; // min-even DBA (2 colors: 0 = acc, 1 = non-acc)
    prod.max_color = 1;
    prod.init_state = 0;

    // State vector: [q_0, ..., q_{k-1}, round_idx]
    // Sentinel: empty vector = BOTTOM, vector{UINT32_MAX} = TOP
    std::map<std::vector<uint32_t>, uint32_t> state_map;
    std::vector<std::vector<uint32_t>> states;

    auto getState = [&](std::vector<uint32_t> key) -> uint32_t {
        auto it = state_map.find(key);
        if (it != state_map.end()) return it->second;
        const uint32_t id = static_cast<uint32_t>(states.size());
        const bool is_bot = key.empty();
        const bool is_top = (key.size() == 1 && key[0] == std::numeric_limits<uint32_t>::max());
        state_map.emplace(key, id);
        states.push_back(std::move(key));
        prod.edges.emplace_back();
        prod.is_top.push_back(is_top);
        prod.is_bottom.push_back(is_bot);
        return id;
    };

    std::vector<uint32_t> init_key(k + 1, 0u);
    bool all_top = true;
    for (size_t j = 0; j < k; ++j) {
        init_key[j] = dbas[j].init_state;
        if (!dbas[j].is_top[init_key[j]]) all_top = false;
    }
    if (all_top) return makeTopDpa(n_aps);
    getState(std::move(init_key));

    for (size_t si = 0; si < states.size(); ++si) {
        if (prod.is_bottom[si]) {
            prod.edges[si] = {{BDD_TRUE, static_cast<uint32_t>(si), 1u}};
            continue;
        }
        if (prod.is_top[si]) {
            prod.edges[si] = {{BDD_TRUE, static_cast<uint32_t>(si), 0u}};
            continue;
        }

        const std::vector<uint32_t> cur = states[si];
        const uint32_t cur_round = cur[k];

        // Symbolic DFS across the k component edge lists, pruning BDD_FALSE immediately
        std::vector<SymDpaEdge> raw;
        std::vector<uint32_t> next_q(k, 0u);
        std::vector<uint8_t> acc_flags(k, 0);

        auto dfs = [&](auto&& self, size_t j, BddId g_acc) -> void {
            if (g_acc == BDD_FALSE) return;
            if (j == k) {
                bool any_bot = false;
                bool all_t = true;
                for (size_t i = 0; i < k; ++i) {
                    if (dbas[i].is_bottom[next_q[i]]) { any_bot = true; break; }
                    if (!dbas[i].is_top[next_q[i]]) all_t = false;
                }
                if (any_bot) {
                    const uint32_t bot_id = getState({});
                    raw.push_back(SymDpaEdge{g_acc, bot_id, 1u});
                    return;
                }
                if (all_t) {
                    const uint32_t top_id = getState({std::numeric_limits<uint32_t>::max()});
                    raw.push_back(SymDpaEdge{g_acc, top_id, 0u});
                    return;
                }

                // Greedy round-robin advance
                uint32_t r = cur_round;
                uint32_t col = 1u;
                while (r < k && acc_flags[r]) {
                    r++;
                }
                if (r == k) {
                    r = 0u;
                    col = 0u; // wrapped around: all k Büchi conditions met!
                }
                std::vector<uint32_t> nkey(k + 1);
                for (size_t i = 0; i < k; ++i) nkey[i] = next_q[i];
                nkey[k] = r;
                const uint32_t nid = getState(std::move(nkey));
                raw.push_back(SymDpaEdge{g_acc, nid, col});
                return;
            }

            const uint32_t qj = cur[j];
            for (const auto& e : dbas[j].edges[qj]) {
                const BddId ng = bdd.mkAnd(g_acc, e.guard);
                if (ng == BDD_FALSE) continue;
                next_q[j] = e.succ;
                acc_flags[j] = (e.color == 0u || dbas[j].is_top[e.succ]) ? 1 : 0;
                self(self, j + 1, ng);
            }
        };

        dfs(dfs, 0, BDD_TRUE);
        prod.edges[si] = mergeStateEdges(raw, bdd);
    }

    return minimizeDpa(prod, bdd);
}

SymbolicDPA productOrDpa(const SymbolicDPA& a, const SymbolicDPA& b, MiniBdd& bdd) {
    const size_t n_aps = std::max(a.n_aps, b.n_aps);
    if (a.is_top[a.init_state] || b.is_top[b.init_state]) return makeTopDpa(n_aps);
    if (a.is_bottom[a.init_state]) return b;
    if (b.is_bottom[b.init_state]) return a;
    return minimizeDpa(complementDpa(productAndDpa(complementDpa(a), complementDpa(b), bdd)), bdd);
}

bool areDpasEquivalent(const SymbolicDPA& a, const SymbolicDPA& b, MiniBdd& bdd) {
    const SymbolicDPA diff1 = productAndDpa(a, complementDpa(b), bdd);
    if (!isDpaEmpty(diff1)) return false;
    const SymbolicDPA diff2 = productAndDpa(complementDpa(a), b, bdd);
    if (!isDpaEmpty(diff2)) return false;
    return true;
}

} // namespace omega_ltl
