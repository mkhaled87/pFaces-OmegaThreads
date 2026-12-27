/*
* omegaDpa.cpp
*
*  date    : 10.09.2020
*  author  : M. Khaled
*  details : Symbolic & Total DPA implementation backed by clean-room omega_ltl.
*/

#include "omegaDpa.h"
#include "omegaUtils.h"

#include <bitset>

namespace pFacesOmegaKernels {

// ------------------------------------------
// class TotalDpaEdge
// ------------------------------------------
TotalDpaEdge::TotalDpaEdge(
    const strix_aut::letter_t& letter,
    const strix_aut::product_state_t successor,
    const strix_aut::ColorScore& cs,
    const size_t succ_idx)
    : letter(letter), successor(successor), cs(cs), successor_idx(succ_idx) {
}

TotalDpaEdge TotalDpaEdge::parse(
    const std::string& str,
    const std::vector<strix_aut::product_state_t>& states) {

    if (str.empty() || str[0] != '{' || str[str.size() - 1] != '}')
        throw std::runtime_error("TotalDpaEdge:parse: Input is not a valid TotalDpaEdge. passed: (" + str + ")");

    std::stringstream inner(str.substr(1, str.size() - 2));
    std::string segment;
    size_t idx = 0;
    strix_aut::letter_t letter = 0;
    size_t successor_idx = 0;
    strix_aut::ColorScore cs;
    while (std::getline(inner, segment, ',')) {
        std::stringstream tmp_ss(segment);
        if (idx == 0)
            tmp_ss >> letter;
        else if (idx == 1)
            tmp_ss >> successor_idx;
        else if (idx == 2)
            tmp_ss >> cs.color;
        else if (idx == 3)
            tmp_ss >> cs.score;
        else
            throw std::runtime_error("TotalDpaEdge:parse: parse failed: found additional element.");
        idx++;
    }

    if (successor_idx >= states.size())
        throw std::runtime_error(
            "TotalDpaEdge:parse: parse failed: index out of bound:" +
            std::to_string(successor_idx) + " inside: " + str);

    return TotalDpaEdge(letter, states[successor_idx], cs, successor_idx);
}

// ------------------------------------------
// class TotalDPA
// ------------------------------------------
void TotalDPA::syncSinkArrays() {
    const size_t n_states = states.size();
    flat_is_top.resize(n_states);
    flat_is_bottom.resize(n_states);
    for (size_t q = 0; q < n_states; ++q) {
        flat_is_top[q]    = states_is_top[q] ? 1u : 0u;
        flat_is_bottom[q] = states_is_bottom[q] ? 1u : 0u;
    }
    n_possible_letters = (n_io_vars < 63) ? (size_t(1) << n_io_vars) : 0;
}

TotalDPA::TotalDPA(const std::string& filename) {
    loadFromFile(filename);
    syncSinkArrays();
}

TotalDPA::TotalDPA(
    const std::vector<std::string>& _inVars,
    const std::vector<std::string>& _outVars,
    const std::string& _ltl_formula,
    bool simplify_spec) {

    inVars = _inVars;
    outVars = _outVars;
    ltl_formula = _ltl_formula;
    n_io_vars = inVars.size() + outVars.size();
    simplified_ltl = simplify_spec;

    std::vector<std::string> all_aps;
    all_aps.reserve(n_io_vars);
    all_aps.insert(all_aps.end(), inVars.begin(), inVars.end());
    all_aps.insert(all_aps.end(), outVars.begin(), outVars.end());

    // Compile LTL -> Minimal Symbolic DPA using the built-in C++17 omega_ltl engine
    omega_ltl::LtlCompileResult compiled = omega_ltl::compileLtlToDpa(ltl_formula, all_aps);
    const omega_ltl::SymbolicDPA& sdpa = compiled.dpa;

    parity = sdpa.parity_odd ? strix_aut::Parity::ODD : strix_aut::Parity::EVEN;
    max_color = static_cast<strix_aut::color_t>(sdpa.max_color);
    product_state_size = 1;

    statuses.resize(n_io_vars);
    for (size_t i = 0; i < n_io_vars; ++i) {
        statuses[i] = compiled.ap_used[i] ? atomic_proposition_status_t::USED
                                          : atomic_proposition_status_t::UNUSED;
    }

    const size_t n_states = sdpa.numStates();
    states.resize(n_states);
    states_is_top.resize(n_states);
    states_is_bottom.resize(n_states);
    for (size_t q = 0; q < n_states; ++q) {
        states[q] = {static_cast<strix_aut::node_id_t>(q)};
        states_is_top[q] = sdpa.is_top[q];
        states_is_bottom[q] = sdpa.is_bottom[q];
    }

    // Export compact symbolic decision tree directly (O(tree_size), independent of 2^|AP|!)
    dtree = sdpa.buildDecisionTree(compiled.bdd);
    syncSinkArrays();
}

symbolic_t TotalDPA::getInitialState() {
    return 0;
}

strix_aut::Parity TotalDPA::getParity() {
    return parity;
}

strix_aut::color_t TotalDPA::getMaxColor() {
    return max_color;
}

atomic_proposition_status_t TotalDPA::getVariableStatus(int variable) {
    return statuses[variable];
}

size_t TotalDPA::getStatesCount() const {
    return states.size();
}

size_t TotalDPA::getLettersCount() const {
    return n_possible_letters;
}

std::vector<std::string> TotalDPA::getInVars() {
    return inVars;
}

std::vector<std::string> TotalDPA::getOutVars() {
    return outVars;
}

std::string TotalDPA::getLtlFormula() {
    return ltl_formula;
}

strix_aut::ColorScore TotalDPA::getSuccessor(
    const symbolic_t& state_idx,
    symbolic_t& successor_idx,
    const strix_aut::letter_t& io_letter) {

    if (state_idx >= states.size())
        throw std::runtime_error("getSuccessor: The state is not found in the list of states.");

    const auto [succ, col] = dtree.eval(static_cast<uint32_t>(state_idx), static_cast<uint64_t>(io_letter));
    successor_idx = static_cast<symbolic_t>(succ);
    return strix_aut::ColorScore(static_cast<strix_aut::color_t>(col), 0.0, 1.0);
}

bool TotalDPA::isTopState(const symbolic_t& state_idx) {
    if (state_idx >= states_is_top.size())
        throw std::runtime_error("isTopState: The state is not found in the list of states.");
    return states_is_top[state_idx];
}

bool TotalDPA::isBottomState(const symbolic_t& state_idx) {
    if (state_idx >= states_is_bottom.size())
        throw std::runtime_error("isBottomState: The state is not found in the list of states.");
    return states_is_bottom[state_idx];
}

void TotalDPA::dumpDPA(std::vector<symbolic_t>& dpa_data) {
    if (n_io_vars > 20)
        throw std::runtime_error("TotalDPA::dumpDPA: alphabet size 2^" + std::to_string(n_io_vars) + " too large for flat dump.");

    const size_t num_dpa_states = getStatesCount();
    const size_t num_dpa_letters = getLettersCount();
    dpa_data.reserve(2 * num_dpa_states * num_dpa_letters);

    for (size_t state_idx = 0; state_idx < num_dpa_states; state_idx++) {
        for (size_t letter_idx = 0; letter_idx < num_dpa_letters; letter_idx++) {
            auto [succ, col] = dtree.eval(static_cast<uint32_t>(state_idx), letter_idx);
            (void)col;
            dpa_data.push_back(static_cast<symbolic_t>(succ));
        }
        for (size_t letter_idx = 0; letter_idx < num_dpa_letters; letter_idx++) {
            auto [succ, col] = dtree.eval(static_cast<uint32_t>(state_idx), letter_idx);
            (void)succ;
            dpa_data.push_back(static_cast<symbolic_t>(col));
        }
    }
}

void TotalDPA::printInfo() {
    const size_t n_states = states.size();
    std::cout << "The DPA has " << n_states << " states ("
              << dtree.node_var.size() << " symbolic decision-tree nodes, "
              << dtree.leaf_succ.size() << " leaves)." << std::endl;
    std::cout << "Parity: " << parity << std::endl;
    std::cout << "Max Color: " << max_color << std::endl;
    std::cout << "Statuses: "; OmegaUtils::print_vector(statuses); std::cout << std::endl;
    if (n_io_vars <= 10) {
        std::cout << "Transitions: " << std::endl;
        for (size_t i = 0; i < n_states; i++) {
            std::cout << "q_" << i << " ";
            OmegaUtils::print_vector(states[i]);
            if (states_is_top[i]) std::cout << "[TOP]";
            if (states_is_bottom[i]) std::cout << "[BOTTOM]";
            std::cout << ":" << std::endl;
            for (size_t l = 0; l < n_possible_letters; l++) {
                auto [succ, col] = dtree.eval(static_cast<uint32_t>(i), l);
                std::cout << "\t --(b_IO: " << std::bitset<8>(l)
                          << ", Clr:" << col << ")--> q_" << succ << std::endl;
            }
            std::cout << std::endl;
        }
    }
}

void TotalDPA::loadFromFile(const std::string& filename) {
    std::ifstream ifs(filename);
    if (!ifs.is_open())
        throw std::runtime_error("TotalDPA::loadFromFile: cannot open file: " + filename);

    std::string scanned;

    ifs >> scanned;
    if (scanned != std::string("in_vars:"))
        throw std::runtime_error(err_invalid_input + "cant find in_vars.");
    else
        OmegaUtils::scan_vector(inVars, ifs);

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("out_vars:"))
        throw std::runtime_error(err_invalid_input + "cant find out_vars.");
    else
        OmegaUtils::scan_vector(outVars, ifs);

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("ltl_formula:"))
        throw std::runtime_error(err_invalid_input + "cant find ltl_formula.");
    else {
        std::getline(ifs, ltl_formula);
        ltl_formula = pfacesUtils::strTrim(ltl_formula);
    }

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("n_io_vars:"))
        throw std::runtime_error(err_invalid_input + "cant find n_io_vars.");
    else
        ifs >> n_io_vars;

    if (n_io_vars != (inVars.size() + outVars.size()))
        throw std::runtime_error(err_invalid_input + "invalid number of IO vars.");

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("product_state_size:"))
        throw std::runtime_error(err_invalid_input + "cant find product_state_size.");
    else
        ifs >> product_state_size;

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("simplified_ltl:"))
        throw std::runtime_error(err_invalid_input + "cant find simplified_ltl.");
    else
        ifs >> simplified_ltl;

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("parity:"))
        throw std::runtime_error(err_invalid_input + "cant find parity.");
    else {
        size_t p;
        ifs >> p;
        parity = (p == 0) ? strix_aut::Parity::EVEN : strix_aut::Parity::ODD;
    }

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("max_color:"))
        throw std::runtime_error(err_invalid_input + "cant find max_color.");
    else
        ifs >> max_color;

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("statuses:"))
        throw std::runtime_error(err_invalid_input + "cant find statuses.");
    else
        OmegaUtils::scan_vector(statuses, ifs);

    size_t n_states = 0;
    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("n_states:"))
        throw std::runtime_error(err_invalid_input + "cant find n_states.");
    else
        ifs >> n_states;

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("states:"))
        throw std::runtime_error(err_invalid_input + "cant find states.");
    else {
        std::string states_line;
        std::getline(ifs, states_line);
        states_line = pfacesUtils::strTrim(states_line);

        std::stringstream ss_states(states_line);
        std::string str_state;
        while (std::getline(ss_states, str_state, ';')) {
            std::stringstream ss_state(str_state);
            strix_aut::product_state_t state;
            OmegaUtils::scan_vector(state, ss_state);
            states.push_back(state);
        }
    }

    if (states.size() != n_states)
        throw std::runtime_error(err_invalid_input + "invalid number of states elements.");

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("states_is_top:"))
        throw std::runtime_error(err_invalid_input + "cant find states_is_top.");
    else
        OmegaUtils::scan_vector(states_is_top, ifs);

    if (states_is_top.size() != n_states)
        throw std::runtime_error(err_invalid_input + "invalid number of states_is_top elements.");

    scanned = "";
    ifs >> scanned;
    if (scanned != std::string("states_is_bottom:"))
        throw std::runtime_error(err_invalid_input + "cant find states_is_bottom.");
    else
        OmegaUtils::scan_vector(states_is_bottom, ifs);

    if (states_is_bottom.size() != n_states)
        throw std::runtime_error(err_invalid_input + "invalid number of states_is_bottom elements.");

    // Parse flat .pa edges and compress into compact symbolic DecisionTreeData via MiniBdd
    const size_t n_letters = size_t(1) << n_io_vars;
    omega_ltl::MiniBdd bdd;
    omega_ltl::SymbolicDPA sdpa;
    sdpa.n_aps = n_io_vars;
    sdpa.parity_odd = (parity == strix_aut::Parity::ODD);
    sdpa.max_color = static_cast<uint32_t>(max_color);
    sdpa.init_state = 0;
    sdpa.edges.resize(n_states);
    sdpa.is_top = states_is_top;
    sdpa.is_bottom = states_is_bottom;

    for (size_t i = 0; i < n_states; i++) {
        std::string state_label = std::string("state_") + std::to_string(i) + std::string("_edges:");
        scanned = "";
        ifs >> scanned;
        if (scanned != state_label)
            throw std::runtime_error(err_invalid_input + "cant find " + state_label);

        std::string edges_line;
        std::getline(ifs, edges_line);
        edges_line = pfacesUtils::strTrim(edges_line);

        std::map<std::pair<uint32_t, uint32_t>, std::vector<uint8_t>> tables;
        std::stringstream ss_edges(edges_line);
        std::string str_edge;
        while (std::getline(ss_edges, str_edge, ';')) {
            TotalDpaEdge e = TotalDpaEdge::parse(str_edge, states);
            if (e.letter >= n_letters)
                throw std::runtime_error(err_invalid_input + "letter out of range in " + state_label);
            auto key = std::make_pair(static_cast<uint32_t>(e.successor_idx), static_cast<uint32_t>(e.cs.color));
            auto it = tables.find(key);
            if (it == tables.end()) {
                auto ins = tables.emplace(key, std::vector<uint8_t>(n_letters, 0));
                ins.first->second[e.letter] = 1;
            } else {
                it->second[e.letter] = 1;
            }
        }
        for (const auto& kv : tables) {
            const omega_ltl::BddId g = bdd.fromTruthTable(kv.second, static_cast<uint32_t>(n_io_vars));
            if (g != omega_ltl::BDD_FALSE) {
                sdpa.edges[i].push_back(omega_ltl::SymDpaEdge{g, kv.first.first, kv.first.second});
            }
        }
    }

    dtree = sdpa.buildDecisionTree(bdd);
}

void TotalDPA::writeToFile(const std::string& filename) {
    if (n_io_vars > 16)
        throw std::runtime_error(
            "TotalDPA::writeToFile: legacy flat .dpa export only supports <= 16 APs (got " +
            std::to_string(n_io_vars) + ").");

    std::ofstream ofs(filename);

    ofs << "in_vars: ";
    OmegaUtils::print_vector(inVars, ofs);
    ofs << std::endl;

    ofs << "out_vars: ";
    OmegaUtils::print_vector(outVars, ofs);
    ofs << std::endl;

    ofs << "ltl_formula: " << ltl_formula << std::endl;
    ofs << "n_io_vars: " << n_io_vars << std::endl;
    ofs << "product_state_size: " << product_state_size << std::endl;
    ofs << "simplified_ltl: " << simplified_ltl << std::endl;
    ofs << "parity: " << parity << std::endl;
    ofs << "max_color: " << max_color << std::endl;

    ofs << "statuses: ";
    OmegaUtils::print_vector(statuses, ofs);
    ofs << std::endl;

    ofs << "n_states: " << states.size() << std::endl;
    ofs << "states: ";
    for (const auto& state : states) {
        OmegaUtils::print_vector(state, ofs);
        ofs << ";";
    }
    ofs << std::endl;

    ofs << "states_is_top: ";
    OmegaUtils::print_vector(states_is_top, ofs);
    ofs << std::endl;

    ofs << "states_is_bottom: ";
    OmegaUtils::print_vector(states_is_bottom, ofs);
    ofs << std::endl;

    const size_t n_letters = size_t(1) << n_io_vars;
    for (size_t q = 0; q < states.size(); ++q) {
        ofs << "state_" << q << "_edges: ";
        for (size_t l = 0; l < n_letters; ++l) {
            const auto [succ, col] = dtree.eval(static_cast<uint32_t>(q), l);
            ofs << "{" << l << "," << succ << "," << col << ",0}";
            if (l + 1 != n_letters) ofs << ";";
        }
        ofs << std::endl;
    }
    ofs << std::endl;
}

} // namespace pFacesOmegaKernels
