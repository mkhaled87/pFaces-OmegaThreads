#pragma once
/*
 * OmegaAutTypes.h
 *
 * Clean-room C++17 automaton, parity game, and atomic proposition type
 * definitions for pFaces-OmegaThreads.
 */

#include <cstdint>
#include <limits>
#include <vector>

// Atomic proposition status (compatible with legacy .pa/.dpa file format)
typedef enum {
    CONSTANT_TRUE  = 0,
    CONSTANT_FALSE = 1,
    USED           = 2,
    UNUSED         = 3
} atomic_proposition_status_t;

namespace strix_aut {

    typedef uint32_t node_id_t;
    typedef uint32_t edge_id_t;
    typedef uint32_t color_t;
    typedef uint64_t letter_t;

    constexpr letter_t MIN_LETTER         = std::numeric_limits<letter_t>::min();
    constexpr letter_t MAX_LETTER         = std::numeric_limits<letter_t>::max();
    constexpr node_id_t NODE_BOTTOM       = std::numeric_limits<node_id_t>::max() - 1;
    constexpr node_id_t NODE_TOP          = std::numeric_limits<node_id_t>::max() - 2;
    constexpr node_id_t NODE_NONE         = std::numeric_limits<node_id_t>::max() - 3;
    constexpr node_id_t NODE_NONE_BOTTOM  = std::numeric_limits<node_id_t>::max() - 4;
    constexpr node_id_t NODE_NONE_TOP     = std::numeric_limits<node_id_t>::max() - 5;
    constexpr edge_id_t EDGE_BOTTOM       = std::numeric_limits<edge_id_t>::max();

    enum Parity {
        EVEN = 0,
        ODD  = 1
    };

    enum class ParityType : uint8_t {
        MAX = 0,
        MIN = 1
    };

    enum Player : int8_t {
        SYS_PLAYER     = 1,
        ENV_PLAYER     = -1,
        UNKNOWN_PLAYER = 0
    };

    typedef std::vector<node_id_t> product_state_t;

    struct ColorScore {
        color_t color;
        double score;
        double weight;

        ColorScore() : color(0), score(0.0), weight(1.0) {}
        ColorScore(const color_t c, const double s, const double w)
            : color(c), score(s), weight(w) {}
    };

} // namespace strix_aut
