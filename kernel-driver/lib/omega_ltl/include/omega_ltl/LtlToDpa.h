#pragma once
/*
 * LtlToDpa.h
 *
 * Clean-room C++17 LTL -> Minimal Symbolic Transition-Based DPA compiler.
 * Combines:
 *   1. Algebraic NNF simplification & top-level Boolean decomposition
 *   2. Exact zero-blowup fast-path templates (safety, co-safety, Büchi,
 *      co-Büchi, Until, Release, response/bounded-obligation DBAs)
 *   3. Exact k-way greedy Büchi product & Zielonka-Tree Memory (ZTM) product
 *   4. Complete general-LTL Couvreur Symbolic TGBA -> TBA -> Piterman-Safra DPA
 *   5. Exact SCC sink collapse, color compression, and Moore minimization
 */

#include "omega_ltl/LtlFormula.h"
#include "omega_ltl/SymbolicDpa.h"

#include <string>
#include <vector>

namespace omega_ltl {

struct LtlCompileOptions {
    bool use_compositional = true;
    bool use_fast_templates = true;
};

struct LtlCompileResult {
    MiniBdd bdd;
    SymbolicDPA dpa;
    std::vector<uint8_t> ap_used; // 1 if AP appears in simplified formula, else 0
};

// Compile an LTL formula string over `ap_names` into a minimal SymbolicDPA
LtlCompileResult compileLtlToDpa(
    const std::string& ltl_formula,
    const std::vector<std::string>& ap_names,
    const LtlCompileOptions& opts = LtlCompileOptions{});

// Compile a parsed FormulaId directly using existing FormulaManager & MiniBdd
SymbolicDPA compileFormulaToDpa(
    FormulaManager& fm,
    MiniBdd& bdd,
    FormulaId formula,
    const LtlCompileOptions& opts = LtlCompileOptions{});

} // namespace omega_ltl
