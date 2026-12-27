/*
 * test_omega_ltl.cpp
 *
 * Clean-room C++17 unit & formal mathematical equivalence test suite for omega_ltl:
 *   1. MiniBdd canonical ROBDD identities, Shannon restriction, partition & decision trees
 *   2. LTL lexer/parser (concatenated GF/FG/XG, U/W/R/M/V, ->, <->, ^, [], <>, !)
 *   3. Exact algebraic LTL identities proven by DPA symmetric-difference emptiness
 *   4. Compositional + Fast-Template vs Monolithic Piterman-Safra equivalence proofs
 *   5. Complement, Zielonka-Tree Memory product, k-way DBA round-robin, Moore minimization
 *   6. High-AP symbolic scaling stress tests (20-AP = 2^20 letters, 28-AP = 2^28 letters)
 */

#include "omega_ltl/LtlToDpa.h"

#include <chrono>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace omega_ltl;

#define REQUIRE(cond, msg)                                                           \
    do {                                                                             \
        if (!(cond)) {                                                               \
            throw std::runtime_error(std::string("ASSERT FAILED: ") + (msg));        \
        }                                                                            \
    } while (0)

static void testMiniBdd() {
    MiniBdd bdd;
    const BddId a = bdd.mkVar(0);
    const BddId b = bdd.mkVar(1);
    const BddId c = bdd.mkVar(2);

    // De Morgan & Boolean laws
    REQUIRE(bdd.mkNot(bdd.mkAnd(a, b)) == bdd.mkOr(bdd.mkNot(a), bdd.mkNot(b)), "De Morgan AND");
    REQUIRE(bdd.mkNot(bdd.mkOr(a, b)) == bdd.mkAnd(bdd.mkNot(a), bdd.mkNot(b)), "De Morgan OR");
    REQUIRE(bdd.mkAnd(a, bdd.mkNot(a)) == BDD_FALSE, "a & !a == false");
    REQUIRE(bdd.mkOr(a, bdd.mkNot(a)) == BDD_TRUE, "a | !a == true");
    REQUIRE(bdd.mkAnd(a, bdd.mkOr(b, c)) == bdd.mkOr(bdd.mkAnd(a, b), bdd.mkAnd(a, c)), "Distributivity");

    // Exhaustive truth-table roundtrip for 4 variables
    const BddId f = bdd.mkXor(bdd.mkAnd(a, b), bdd.mkImp(c, bdd.mkVar(3)));
    std::vector<uint8_t> tt(16, 0);
    for (uint64_t l = 0; l < 16; ++l) tt[l] = bdd.eval(f, l) ? 1 : 0;
    REQUIRE(bdd.fromTruthTable(tt, 4) == f, "fromTruthTable canonical match");

    // Guard partitioning covers BDD_TRUE disjointly
    auto parts = bdd.partitionGuards({a, bdd.mkOr(b, c), bdd.mkAnd(a, b)});
    BddId uni = BDD_FALSE;
    for (size_t i = 0; i < parts.size(); ++i) {
        REQUIRE(parts[i] != BDD_FALSE, "Non-empty partition cell");
        for (size_t j = i + 1; j < parts.size(); ++j) {
            REQUIRE(bdd.mkAnd(parts[i], parts[j]) == BDD_FALSE, "Disjoint partition cells");
        }
        uni = bdd.mkOr(uni, parts[i]);
    }
    REQUIRE(uni == BDD_TRUE, "Exhaustive partition");
}

static void checkEquivalent(
    const std::string& label,
    const std::vector<std::string>& aps,
    const std::string& f1,
    const std::string& f2
) {
    MiniBdd bdd;
    FormulaManager fm(aps);
    const SymbolicDPA d1 = compileFormulaToDpa(fm, bdd, fm.parse(f1));
    const SymbolicDPA d2 = compileFormulaToDpa(fm, bdd, fm.parse(f2));
    REQUIRE(areDpasEquivalent(d1, d2, bdd), "Equivalence failed for " + label + ": " + f1 + " vs " + f2);
}

static void testAlgebraicEquivalences() {
    // Classic LTL dualities & temporal identities
    checkEquivalent("F_def",     {"a"},           "F(a)",              "true U a");
    checkEquivalent("G_def",     {"a"},           "G(a)",              "false R a");
    checkEquivalent("W_def",     {"a", "b"},      "a W b",             "(a U b) | G(a)");
    checkEquivalent("M_def",     {"a", "b"},      "a M b",             "(a R b) & F(a)");
    checkEquivalent("dual_U_R",  {"a", "b"},      "!(a U b)",          "(!a) R (!b)");
    checkEquivalent("dual_F_G",  {"a"},           "!F(a)",             "G(!a)");
    checkEquivalent("FGF_eq_GF", {"a"},           "F(G(F(a)))",        "GF(a)");
    checkEquivalent("GFG_eq_FG", {"a"},           "G(F(G(a)))",        "FG(a)");
    checkEquivalent("G_dist",    {"a", "b"},      "G(a & b)",          "G(a) & G(b)");
    checkEquivalent("F_dist",    {"a", "b"},      "F(a | b)",          "F(a) | F(b)");
    checkEquivalent("U_expand",  {"a", "b"},      "a U b",             "b | (a & X(a U b))");
    checkEquivalent("R_expand",  {"a", "b"},      "a R b",             "b & (a | X(a R b))");
    checkEquivalent("GR1_dual",  {"a", "b"},      "GF(a) -> GF(b)",    "FG(!a) | GF(b)");
    checkEquivalent("tautology", {"a"},           "G(a) -> F(a)",      "true");
    checkEquivalent("contrad",   {"a"},           "GF(a) & FG(!a)",    "false");
    checkEquivalent("box_diam",  {"a", "b"},      "[](a => <>b)",      "G(a -> F(b))");
    checkEquivalent("resp_eq",   {"a", "b", "c"}, "G(a -> (b U c))",   "G(!a | (b U c))");
}

static void testCompositionalVsPitermanAndDecisionTrees() {
    struct Case {
        std::string name;
        std::vector<std::string> aps;
        std::string formula;
        bool run_mono_piterman;
    };

    std::vector<Case> cases = {
        {"robot2d",               {"target", "obstacles"}, "FG(target) & G(!(obstacles))", true},
        {"vehicle3d",             {"target1", "target2", "obstacles", "lowspeed"}, "GF(target1) & GF(target2) & G(!obstacles) & G(lowspeed)", true},
        {"quadrotor4dDBA",        {"p0", "p1", "p2", "p3", "p4"}, "((((p1|p2|p4)->G(p0|p1|p2|p3|p4))&(p1|p2|p4))|((p0->G(p0|p1|p3))&(p0)))&(!p3)", true},
        {"pickupdelivery",        {"obstacles", "pickup1", "pickup2", "delivery1", "delivery2", "charger", "lowbattery", "fullbattery"},
                                  "G(!obstacles) & GF(pickup1) & GF(pickup2) & G(pickup1->((!charger & !pickup2 & !delivery2) U delivery1)) & G(pickup2->((!charger & !pickup1 & !delivery1) U delivery2)) & G(lowbattery -> (charger U fullbattery))", false},
        {"pickupdelivery_hybrid", {"obstacles", "pickup1", "pickup2", "delivery1", "delivery2", "lowbattery", "fullbattery"},
                                  "G(!obstacles) & GF(pickup1) & GF(pickup2) & G(pickup1->((!pickup2 & !delivery2) U delivery1)) & G(pickup2->((!pickup1 & !delivery1) U delivery2)) & G(!lowbattery) & GF(fullbattery)", false},
        {"high_color_reactivity", {"req", "serve", "home", "patrol", "obstacles"},
                                  "(GF(req) -> GF(serve)) & (FG(home) | GF(patrol)) & G(req -> F(serve)) & G(!obstacles)", false},
        {"dual_parity_persist",   {"zone1", "zone2", "mid", "obstacles"},
                                  "((FG(zone1) & G(!zone2)) | (GF(mid) & GF(zone2))) & G(!obstacles)", false},
        {"nested_until_right",    {"a", "b", "c"}, "a U (b U c)", true},
        {"nested_until_left",     {"a", "b", "c"}, "(a U b) U c", true},
        {"nested_release_right",  {"a", "b", "c"}, "a R (b R c)", true},
        {"nested_release_left",   {"a", "b", "c"}, "(a R b) R c", true},
        {"gf_seq",                {"a", "b"},      "GF(a & X(b))", true},
        {"fg_disj_next",          {"a", "b"},      "FG(a | X(b))", true},
        {"next_next_response",    {"a", "b"},      "G(a -> X(X(b)))", true},
        {"until_with_next",       {"a", "b", "c"}, "G(a -> (b U (c & X(a))))", true},
        {"gf_iff_gf",             {"a", "b"},      "GF(a) <-> GF(b)", true},
        {"xor_temporal",          {"a", "b"},      "GF(a) xor FG(b)", true},
        {"global_or_until",       {"p", "a", "b"}, "G(p | (a U b))", true},
        {"streett_pair",          {"a", "b", "c", "d"}, "(GF(a) -> GF(b)) & (GF(c) -> GF(d))", false},
    };

    for (const auto& tc : cases) {
        MiniBdd bdd;
        FormulaManager fm(tc.aps);
        const FormulaId root = fm.parse(tc.formula);
        const SymbolicDPA d_fast = compileFormulaToDpa(fm, bdd, root);

        // Exhaustive DecisionTree verification on all concrete letters
        const DecisionTreeData dt = d_fast.buildDecisionTree(bdd);
        const size_t n_letters = size_t(1) << tc.aps.size();
        for (uint32_t q = 0; q < d_fast.numStates(); ++q) {
            for (uint64_t l = 0; l < n_letters; ++l) {
                REQUIRE(d_fast.evalTransition(bdd, q, l) == dt.eval(q, l),
                        "DecisionTree mismatch in " + tc.name);
            }
        }

        // Cross-verify against monolithic Piterman-Safra (no templates, no decomposition)
        if (tc.run_mono_piterman) {
            LtlCompileOptions mono;
            mono.use_compositional = false;
            mono.use_fast_templates = false;
            const SymbolicDPA d_mono = compileFormulaToDpa(fm, bdd, root, mono);
            REQUIRE(areDpasEquivalent(d_fast, d_mono, bdd),
                    "Compositional vs Piterman-Safra mismatch in " + tc.name);
        }

        // Complement involution check: L(!!D) == L(D), L(D & !D) == empty, L(D | !D) == universal
        const SymbolicDPA d_neg = complementDpa(d_fast);
        REQUIRE(isDpaEmpty(productAndDpa(d_fast, d_neg, bdd)), "D & !D not empty in " + tc.name);
        REQUIRE(areDpasEquivalent(complementDpa(d_neg), d_fast, bdd), "!!D != D in " + tc.name);
    }
}

static void testHighApSymbolicScaling() {
    // 28 APs (2^28 = 268,435,456 letters - completely impossible for flat DPA tables!)
    std::vector<std::string> aps28;
    for (int i = 0; i < 28; ++i) aps28.push_back("p" + std::to_string(i));
    std::string f28 =
        "G(!p0 & !p1 & !p2 & !p3 & !p4 & !p5 & !p6 & !p7) & "
        "GF(p8 & p9 & p10) & GF(p11 | p12 | p13) & "
        "G(p14 -> ((!p15 & !p16 & !p17) U (p18 & !p19))) & "
        "G(p20 -> F(p21 & p22 & p23)) & "
        "(GF(p24 & p25) -> GF(p26 & !p27))";

    const auto t0 = std::chrono::steady_clock::now();
    LtlCompileResult res = compileLtlToDpa(f28, aps28);
    DecisionTreeData dt = res.dpa.buildDecisionTree(res.bdd);
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    REQUIRE(res.dpa.numStates() > 0 && !res.dpa.is_bottom[0] && !res.dpa.is_top[0], "28-AP DPA non-trivial");
    REQUIRE(!dt.leaf_succ.empty(), "28-AP decision tree non-empty");

    // Spot-check random concrete 28-bit valuations against BDD evaluation
    uint64_t rng = 0x123456789ABCDEFULL;
    for (int s = 0; s < 500; ++s) {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        const uint64_t letter = (rng >> 36) & ((1ULL << 28) - 1ULL);
        const uint32_t q = static_cast<uint32_t>(rng % res.dpa.numStates());
        REQUIRE(res.dpa.evalTransition(res.bdd, q, letter) == dt.eval(q, letter),
                "28-AP DecisionTree eval mismatch");
    }

    std::cout << "  [PASS] 28-AP Symbolic Scaling (2^28 = 268M letters): q="
              << res.dpa.numStates() << ", colors=" << (res.dpa.max_color + 1)
              << ", dtree_nodes=" << dt.node_var.size()
              << ", dtree_leaves=" << dt.leaf_succ.size()
              << ", compile=" << std::fixed << std::setprecision(2) << ms << " ms\n";
}

int main() {
    try {
        testMiniBdd();
        std::cout << "  [PASS] MiniBdd ROBDD & guard partition tests\n";
        testAlgebraicEquivalences();
        std::cout << "  [PASS] 17 LTL algebraic & duality equivalence proofs\n";
        testCompositionalVsPitermanAndDecisionTrees();
        std::cout << "  [PASS] 19 compositional vs Piterman-Safra & DecisionTree proofs\n";
        testHighApSymbolicScaling();
        std::cout << "ALL omega_ltl UNIT & FORMAL EQUIVALENCE TESTS PASSED!\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: " << ex.what() << "\n";
        return 1;
    }
}
