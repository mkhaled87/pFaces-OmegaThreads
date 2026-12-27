#pragma once
/*
 * SymbolicDpa.h
 *
 * Clean-room Symbolic Transition-Based Deterministic Parity Automaton (DPA)
 * with exact Zielonka-Tree product, complement, SCC emptiness check,
 * sink detection/collapse, color compression, Moore bisimulation minimization,
 * exact omega-language equivalence check, and compact GPU decision-tree export.
 */

#include "omega_ltl/MiniBdd.h"

#include <cstdint>
#include <vector>

namespace omega_ltl {

struct SymDpaEdge {
    BddId guard;
    uint32_t succ;
    uint32_t color;
};

struct SymbolicDPA {
    size_t n_aps = 0;
    bool parity_odd = false; // false = min-even (Parity::EVEN), true = min-odd (Parity::ODD)
    uint32_t max_color = 0;
    uint32_t init_state = 0;

    // Per state q: pairwise disjoint guards covering BDD_TRUE
    std::vector<std::vector<SymDpaEdge>> edges;
    std::vector<bool> is_top;
    std::vector<bool> is_bottom;

    size_t numStates() const { return edges.size(); }

    // Evaluate transition on concrete valuation bitmask (for testing / flat table build)
    std::pair<uint32_t, uint32_t> evalTransition(const MiniBdd& bdd, uint32_t q, uint64_t letter) const;

    // Export compact DAG decision tree for O(depth) evaluation on CPU or OpenCL GPU
    DecisionTreeData buildDecisionTree(MiniBdd& bdd) const;
};

// Trivial 1-state TOP / BOTTOM DPAs
SymbolicDPA makeTopDpa(size_t n_aps);
SymbolicDPA makeBottomDpa(size_t n_aps);

// Exact complement: flips parity_odd and swaps is_top <-> is_bottom
SymbolicDPA complementDpa(const SymbolicDPA& dpa);

// Exact reachability + sink collapse + transient edge normalization + color compression + Moore minimization
SymbolicDPA minimizeDpa(const SymbolicDPA& dpa, MiniBdd& bdd);

// Exact SCC-based transition-parity emptiness check: returns true iff L(dpa) == empty
bool isDpaEmpty(const SymbolicDPA& dpa);

// Exact conjunction L(a) ∩ L(b) using safety/co-safety fast-paths and optimal Zielonka-Tree Memory (ZTM)
SymbolicDPA productAndDpa(const SymbolicDPA& a, const SymbolicDPA& b, MiniBdd& bdd);

// Exact k-way greedy round-robin conjunction of min-even DBAs (only 2 colors, linear counter)
SymbolicDPA productAndBuchiDpas(const std::vector<SymbolicDPA>& dbas, MiniBdd& bdd);

// Exact disjunction L(a) ∪ L(b) via De Morgan duality
SymbolicDPA productOrDpa(const SymbolicDPA& a, const SymbolicDPA& b, MiniBdd& bdd);

// Exact omega-language equivalence proof: L(a) == L(b)
bool areDpasEquivalent(const SymbolicDPA& a, const SymbolicDPA& b, MiniBdd& bdd);

// Check if a minimized DPA is a 2-color min-even DBA (eligible for k-way round-robin conjunction)
bool isMinEvenBuchiDpa(const SymbolicDPA& d);

// Check if a minimized DPA is pure safety (all non-sink transitions accepting)
bool isPureSafetyDpa(const SymbolicDPA& d);

// Check if a minimized DPA is pure co-safety (all non-sink transitions rejecting; acceptance only via TOP)
bool isPureCoSafetyDpa(const SymbolicDPA& d);

} // namespace omega_ltl
