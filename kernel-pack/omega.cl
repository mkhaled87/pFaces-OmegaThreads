/*
* omega.cl
*
*  date    : 19.08.2020
*  author  : M. Khaled
*/

/* some defines needed later */
#define concrete_t @@concrete_t_name@@
#define symbolic_t @@symbolic_t_name@@

#define PG_NODE_TOP_ID     @@PG_NODE_TOP_ID@@
#define PG_NODE_BOTTOM_ID  @@PG_NODE_BOTTOM_ID@@
#define PG_EDGE_BOTTOM_ID  @@PG_EDGE_BOTTOM_ID@@
#ifndef PG_SCAN_WG
#define PG_SCAN_WG         @@PG_SCAN_WG@@
#endif

// load some values from the config file
#define ssDim @pfaces-configValue:"system.states.dimension"
#define ssQnt @pfaces-configValue:"system.states.quantizers"
#define ssLb @pfaces-configValue:"system.states.first_symbol"
#define ssUb @pfaces-configValue:"system.states.last_symbol"
#define isDim @pfaces-configValue:"system.controls.dimension"
#define isQnt @pfaces-configValue:"system.controls.quantizers"
#define isLb @pfaces-configValue:"system.controls.first_symbol"
#define isUb @pfaces-configValue:"system.controls.last_symbol"

/* pfaces things */
#include "pfaces.cl"

/* utility functions */
@pfaces-include:"omega_utils.cl"

/* kernel functions for identifying the atomic propositions */
@pfaces-include:"omega_aps.cl"

/* a kernel function for constructing the symbolic model */
@pfaces-include:"omega_symmodel.cl"

/* kernel functions for data-parallel parity game construction */
@pfaces-include:"omega_pgame_construct.cl"

/* kernel functions for data-parallel parity game solving */
@pfaces-include:"omega_pgame_solve.cl"
