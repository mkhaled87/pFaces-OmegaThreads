#pragma once

/*
* omegaDpa.h
*
*  date    : 10.09.2020
*  author  : M. Khaled
*  details : Symbolic & Total DPA wrapper powered by clean-room omega_ltl.
*/

#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <omega_ltl/LtlToDpa.h>
#include <omega_ltl/OmegaAutTypes.h>
#include <pfaces-sdk.h>

namespace pFacesOmegaKernels {

// Edge of a DPA (used for .pa/.dpa file serialization)
class TotalDpaEdge {
public:
    strix_aut::letter_t letter;
    strix_aut::product_state_t successor;
    strix_aut::ColorScore cs;
    size_t successor_idx;

    TotalDpaEdge(
        const strix_aut::letter_t& letter,
        const strix_aut::product_state_t successor,
        const strix_aut::ColorScore& cs,
        const size_t succ_idx);

    static TotalDpaEdge parse(
        const std::string& str,
        const std::vector<strix_aut::product_state_t>& states);
};

// DPA container backed by compact symbolic decision trees (scales to 32+ APs
// without 2^|AP| table blowup) with full .pa/.dpa file format compatibility.
class TotalDPA {

    // Specification metadata
    std::vector<std::string> inVars;
    std::vector<std::string> outVars;
    std::string ltl_formula;
    size_t n_io_vars = 0;
    size_t n_possible_letters = 0;
    size_t product_state_size = 1;

    // DPA metadata
    bool simplified_ltl = false;
    strix_aut::Parity parity = strix_aut::Parity::EVEN;
    strix_aut::color_t max_color = 0;
    std::vector<atomic_proposition_status_t> statuses;

    // State list & sink flags
    std::vector<strix_aut::product_state_t> states;
    std::vector<bool> states_is_top;
    std::vector<bool> states_is_bottom;

    // Compact symbolic decision tree (primary representation for CPU & GPU!)
    omega_ltl::DecisionTreeData dtree;
    std::vector<uint8_t> flat_is_top;
    std::vector<uint8_t> flat_is_bottom;

    const std::string err_invalid_input = "Invalid input file: ";

    void syncSinkArrays();

public:
    TotalDPA(const std::string& filename);
    TotalDPA(
        const std::vector<std::string>& _inVars,
        const std::vector<std::string>& _outVars,
        const std::string& _ltl_formula,
        bool simplify_spec = false);

    // Getters
    symbolic_t getInitialState();
    strix_aut::Parity getParity();
    strix_aut::color_t getMaxColor();
    atomic_proposition_status_t getVariableStatus(int variable);
    size_t getStatesCount() const;
    size_t getLettersCount() const;
    std::vector<std::string> getInVars();
    std::vector<std::string> getOutVars();
    std::string getLtlFormula();

    // O(depth <= |AP|) deterministic successor lookup via compact decision tree
    strix_aut::ColorScore getSuccessor(
        const symbolic_t& state_idx,
        symbolic_t& successor_idx,
        const strix_aut::letter_t& io_letter);

    bool isTopState(const symbolic_t& state_idx);
    bool isBottomState(const symbolic_t& state_idx);

    // Compact symbolic decision tree & sink getters for direct pFaces GPU upload
    const omega_ltl::DecisionTreeData& getDecisionTree() const { return dtree; }
    const std::vector<uint8_t>& getFlatIsTop() const { return flat_is_top; }
    const std::vector<uint8_t>& getFlatIsBottom() const { return flat_is_bottom; }

    // Legacy dump helper (for n_io_vars <= 20)
    void dumpDPA(std::vector<symbolic_t>& dpa_data);

    // Print DPA info
    void printInfo();

    // Legacy .pa / .dpa file I/O
    void loadFromFile(const std::string& filename);
    void writeToFile(const std::string& filename);
};

} // namespace pFacesOmegaKernels
