/*
 * omega_pgame_construct.cl
 *
 * Pure OpenCL 1.2 data-parallel parity game arena constructor for pFaces.
 * Included into omega.cl via pfaces-include; all arguments are pFaces-managed
 * buffers declared in omega.mem (no direct host OpenCL API calls).
 */

#ifndef PG_NODE_TOP_ID
#define PG_NODE_TOP_ID 0xFFFFFFFDu
#endif

#ifndef PG_SCAN_WG
#define PG_SCAN_WG 256
#endif

#define PG_INVALID_ID 0xFFFFFFFFu
#define PG_CLAIMED_ID 0xFFFFFFFEu

/* Indices into pg_cfg[24] */
#define PG_CFG_N_X          0
#define PG_CFG_N_X_EXT      1
#define PG_CFG_N_U          2
#define PG_CFG_N_INIT       3
#define PG_CFG_Q0           4
#define PG_CFG_HAS_X_APS    5
#define PG_CFG_HAS_U_APS    6
#define PG_CFG_N_STATE_APS  7
#define PG_CFG_N_LETTERS    8
#define PG_CFG_N_QX_LO      9
#define PG_CFG_N_QX_HI      10
#define PG_CFG_N_QXU_LO     11
#define PG_CFG_N_QXU_HI     12
#define PG_CFG_FRONT_SZ     13
#define PG_CFG_FRONT_TOGGLE 14
#define PG_CFG_N_SYS        15
#define PG_CFG_N_ENV        16
#define PG_CFG_SYS_NB1      17
#define PG_CFG_SYS_NB2      18
#define PG_CFG_ENV_NB1      19
#define PG_CFG_ENV_NB2      20

inline ulong pgame_load_u64(__global const uint* cfg, const uint lo_idx, const uint hi_idx) {
    return (ulong)cfg[lo_idx] | ((ulong)cfg[hi_idx] << 32);
}

/*
 * Helper: compute post hyper-rectangle cell bounds & post count for (x, u)
 * directly from pFaces resident xu_posts_bags.
 */
inline uint pgame_compute_post_box(
    uint x,
    uint u,
    uint n_x,
    uint n_u,
    __global const xu_posts_t* xu_posts_bags,
    __constant const concrete_t* pg_grid_real,
    __constant const uint* pg_grid_int,
    uint* sym_lb,
    uint* dim_cnt,
    int* is_overflow
) {
    if (x >= n_x) {
        *is_overflow = 1;
        return 1u;
    }

    const ulong xu = (ulong)x * (ulong)n_u + (ulong)u;
    uint total = 1u;

    for (uint d = 0u; d < (uint)ssDim; ++d) {
        const concrete_t lb_v = xu_posts_bags[xu].cnc_dest_states_lb[d];
        const concrete_t ub_v = xu_posts_bags[xu].cnc_dest_states_ub[d];
        const concrete_t x_lb_d = pg_grid_real[d];
        const concrete_t x_ub_d = pg_grid_real[(uint)ssDim + d];
        if (lb_v < x_lb_d || ub_v > x_ub_d || lb_v > ub_v) {
            *is_overflow = 1;
            return 1u;
        }
        const concrete_t eta = pg_grid_real[(uint)(2 * ssDim) + d];
        const concrete_t half_eta = (concrete_t)0.5 * eta;
        int sl = (int)((lb_v - x_lb_d + half_eta) / eta);
        int su = (int)((ub_v - x_lb_d + half_eta) / eta);
        const int max_idx = (int)pg_grid_int[d] - 1;
        if (sl < 0) sl = 0;
        if (sl > max_idx) sl = max_idx;
        if (su < 0) su = 0;
        if (su > max_idx) su = max_idx;
        if (su < sl) su = sl;

        sym_lb[d] = (uint)sl;
        dim_cnt[d] = (uint)(su - sl + 1);
        total *= dim_cnt[d];
    }

    *is_overflow = 0;
    return total;
}

/* Kernel: Initialize sys_id_map and env_id_map to PG_INVALID_ID on device */
__kernel void pgame_init_maps(
    __global const uint* pg_cfg,
    __global uint* sys_id_map,
    __global uint* env_id_map
) {
    const ulong gid = (ulong)get_global_id(0);
    const ulong n_qx  = pgame_load_u64(pg_cfg, PG_CFG_N_QX_LO, PG_CFG_N_QX_HI);
    const ulong n_qxu = pgame_load_u64(pg_cfg, PG_CFG_N_QXU_LO, PG_CFG_N_QXU_HI);
    if (gid < n_qx) {
        sys_id_map[gid] = PG_INVALID_ID;
    }
    if (gid < n_qxu) {
        env_id_map[gid] = PG_INVALID_ID;
    }
}

/* Kernel: Seed initial SYS frontier from initial symbolic states X_0 at q0 */
__kernel void pgame_init_root(
    __global const uint* pg_cfg,
    __global const uint* init_states,
    __global uint* sys_id_map,
    __global uint* sys_node_qx,
    __global uint* sys_front_a,
    __global uint* env_deg,
    __global uint* pg_counts
) {
    const uint gid = (uint)get_global_id(0);
    const uint n_init  = pg_cfg[PG_CFG_N_INIT];
    const uint q0      = pg_cfg[PG_CFG_Q0];
    const uint n_x_ext = pg_cfg[PG_CFG_N_X_EXT];

    if (gid == 0u) {
        env_deg[0] = n_init;
    }
    if (gid < n_init) {
        const uint x0 = init_states[gid];
        const uint qx = q0 * n_x_ext + x0;
        if (atomic_cmpxchg(&sys_id_map[qx], PG_INVALID_ID, PG_CLAIMED_ID) == PG_INVALID_ID) {
            const uint sid = atomic_inc(&pg_counts[0]);
            sys_id_map[qx] = sid;
            sys_node_qx[sid] = qx;
            const uint fpos = atomic_inc(&pg_counts[2]);
            sys_front_a[fpos] = sid;
        }
    }
}

/* Helper: evaluate compact symbolic DPA decision tree (scales to 32 APs, zero 2^|AP| table!) */
inline uint pgame_eval_dpa_leaf(
    const uint q,
    const uint letter,
    __global const int* dpa_tree_roots,
    __global const int* dpa_tree_nodes
) {
    int cur = dpa_tree_roots[q];
    while (cur >= 0) {
        const int base = cur * 3;
        const uint v = (uint)dpa_tree_nodes[base];
        cur = ((letter >> v) & 1u) ? dpa_tree_nodes[base + 2] : dpa_tree_nodes[base + 1];
    }
    return (uint)(-1 - cur);
}

/* Kernel: Expand current SYS frontier in parallel over (cur_sys_frontier x U) */
__kernel void pgame_bfs_expand_sys(
    __global const uint* pg_cfg,
    __global const uint* sys_front_a,
    __global const uint* sys_front_b,
    __global const uint* sys_node_qx,
    __global const uint* x_aps_bags,
    __global const uint* u_aps_bags,
    __global const int* dpa_tree_roots,
    __global const int* dpa_tree_nodes,
    __global const uint* dpa_leaf_succ,
    __global const uchar* dpa_is_top,
    __global const uchar* dpa_is_bottom,
    __global uint* env_id_map,
    __global ulong* env_node_qxu,
    __global uint* env_front,
    __global uint* pg_counts
) {
    const uint front_sz = pg_cfg[PG_CFG_FRONT_SZ];
    const uint n_u      = pg_cfg[PG_CFG_N_U];
    const ulong gid     = (ulong)get_global_id(0);
    const ulong total   = (ulong)front_sz * (ulong)n_u;
    if (gid >= total) return;

    const uint toggle      = pg_cfg[PG_CFG_FRONT_TOGGLE];
    const uint n_x         = pg_cfg[PG_CFG_N_X];
    const uint n_x_ext     = pg_cfg[PG_CFG_N_X_EXT];
    const uint has_x_aps   = pg_cfg[PG_CFG_HAS_X_APS];
    const uint has_u_aps   = pg_cfg[PG_CFG_HAS_U_APS];
    const uint n_state_aps = pg_cfg[PG_CFG_N_STATE_APS];

    const uint f_idx = (uint)(gid / (ulong)n_u);
    const uint u     = (uint)(gid - (ulong)f_idx * (ulong)n_u);
    const uint sid   = (toggle == 0u) ? sys_front_a[f_idx] : sys_front_b[f_idx];
    const uint qx    = sys_node_qx[sid];
    const uint q     = qx / n_x_ext;
    const uint x     = qx - q * n_x_ext;

    const uint lx     = (x < n_x && has_x_aps != 0u) ? x_aps_bags[x] : 0u;
    const uint lu     = (has_u_aps != 0u) ? u_aps_bags[u] : 0u;
    const uint letter = lx | (lu << n_state_aps);
    const uint leaf   = pgame_eval_dpa_leaf(q, letter, dpa_tree_roots, dpa_tree_nodes);
    const uint q_next = dpa_leaf_succ[leaf];

    if (dpa_is_bottom[q_next] != 0 || dpa_is_top[q_next] != 0) {
        return;
    }

    const ulong qxu = ((ulong)q_next * (ulong)n_x_ext + (ulong)x) * (ulong)n_u + (ulong)u;
    if (atomic_cmpxchg(&env_id_map[qxu], PG_INVALID_ID, PG_CLAIMED_ID) == PG_INVALID_ID) {
        const uint eid = atomic_inc(&pg_counts[1]);
        env_id_map[qxu] = eid;
        env_node_qxu[eid] = qxu;
        const uint epos = atomic_inc(&pg_counts[3]);
        env_front[epos] = eid;
    }
}

/* Kernel: Expand current ENV frontier in parallel (1 work-item per active ENV node) */
__kernel void pgame_bfs_expand_env(
    __global const uint* pg_cfg,
    __global const uint* env_front,
    __global const ulong* env_node_qxu,
    __global const xu_posts_t* xu_posts_bags,
    __constant const concrete_t* pg_grid_real,
    __constant const uint* pg_grid_int,
    __global uint* sys_id_map,
    __global uint* sys_node_qx,
    __global uint* sys_front_a,
    __global uint* sys_front_b,
    __global uint* env_deg,
    __global uint* pg_counts
) {
    const uint front_sz = pg_cfg[PG_CFG_FRONT_SZ];
    const uint gid = (uint)get_global_id(0);
    if (gid >= front_sz) return;

    const uint toggle  = pg_cfg[PG_CFG_FRONT_TOGGLE];
    const uint n_x     = pg_cfg[PG_CFG_N_X];
    const uint n_x_ext = pg_cfg[PG_CFG_N_X_EXT];
    const uint n_u     = pg_cfg[PG_CFG_N_U];

    const uint eid = env_front[gid];
    const ulong qxu = env_node_qxu[eid];
    const uint u = (uint)(qxu % (ulong)n_u);
    const ulong tmp = qxu / (ulong)n_u;
    const uint x = (uint)(tmp % (ulong)n_x_ext);
    const uint q_next = (uint)(tmp / (ulong)n_x_ext);

    uint sym_lb[ssDim];
    uint dim_cnt[ssDim];
    int is_overflow = 0;
    const uint n_posts = pgame_compute_post_box(
        x, u, n_x, n_u, xu_posts_bags, pg_grid_real, pg_grid_int,
        sym_lb, dim_cnt, &is_overflow
    );

    env_deg[eid] = n_posts;

    if (is_overflow) {
        const uint qx = q_next * n_x_ext + n_x;
        if (atomic_cmpxchg(&sys_id_map[qx], PG_INVALID_ID, PG_CLAIMED_ID) == PG_INVALID_ID) {
            const uint sid = atomic_inc(&pg_counts[0]);
            sys_id_map[qx] = sid;
            sys_node_qx[sid] = qx;
            const uint spos = atomic_inc(&pg_counts[2]);
            if (toggle == 0u) sys_front_b[spos] = sid;
            else              sys_front_a[spos] = sid;
        }
        return;
    }

    uint cell[ssDim];
    for (uint d = 0u; d < (uint)ssDim; ++d) cell[d] = 0u;

    for (uint p = 0u; p < n_posts; ++p) {
        uint x_post = 0u;
        for (uint d = 0u; d < (uint)ssDim; ++d) {
            x_post += (sym_lb[d] + cell[d]) * pg_grid_int[(uint)ssDim + d];
        }

        const uint qx = q_next * n_x_ext + x_post;
        if (atomic_cmpxchg(&sys_id_map[qx], PG_INVALID_ID, PG_CLAIMED_ID) == PG_INVALID_ID) {
            const uint sid = atomic_inc(&pg_counts[0]);
            sys_id_map[qx] = sid;
            sys_node_qx[sid] = qx;
            const uint spos = atomic_inc(&pg_counts[2]);
            if (toggle == 0u) sys_front_b[spos] = sid;
            else              sys_front_a[spos] = sid;
        }

        cell[0]++;
        for (uint d = 0u; d + 1u < (uint)ssDim; ++d) {
            if (cell[d] == dim_cnt[d]) {
                cell[d] = 0u;
                cell[d + 1u]++;
            } else {
                break;
            }
        }
    }
}

/* Kernel: Count outgoing non-bottom control edges per reachable SYS node */
__kernel void pgame_count_sys_deg(
    __global const uint* pg_cfg,
    __global const uint* sys_node_qx,
    __global const uint* x_aps_bags,
    __global const uint* u_aps_bags,
    __global const int* dpa_tree_roots,
    __global const int* dpa_tree_nodes,
    __global const uint* dpa_leaf_succ,
    __global const uchar* dpa_is_bottom,
    __global uint* sys_deg
) {
    const uint n_sys = pg_cfg[PG_CFG_N_SYS];
    const uint sid = (uint)get_global_id(0);
    if (sid >= n_sys) return;

    const uint n_x         = pg_cfg[PG_CFG_N_X];
    const uint n_x_ext     = pg_cfg[PG_CFG_N_X_EXT];
    const uint n_u         = pg_cfg[PG_CFG_N_U];
    const uint has_x_aps   = pg_cfg[PG_CFG_HAS_X_APS];
    const uint has_u_aps   = pg_cfg[PG_CFG_HAS_U_APS];
    const uint n_state_aps = pg_cfg[PG_CFG_N_STATE_APS];

    const uint qx = sys_node_qx[sid];
    const uint q  = qx / n_x_ext;
    const uint x  = qx - q * n_x_ext;
    const uint lx = (x < n_x && has_x_aps != 0u) ? x_aps_bags[x] : 0u;

    uint deg = 0u;
    for (uint u = 0u; u < n_u; ++u) {
        const uint lu = (has_u_aps != 0u) ? u_aps_bags[u] : 0u;
        const uint leaf = pgame_eval_dpa_leaf(q, lx | (lu << n_state_aps), dpa_tree_roots, dpa_tree_nodes);
        const uint q_next = dpa_leaf_succ[leaf];
        if (dpa_is_bottom[q_next] == 0) {
            deg++;
        }
    }
    sys_deg[sid] = deg;
}

/*
 * Shared workgroup Blelloch exclusive scan helper.
 * Must always be invoked from top-level uniform workgroup control flow
 * (never inside conditional branches or after early returns) so all OpenCL 1.2
 * compilers (including CPU work-group vectorizers like PoCL) treat every
 * barrier as unconditionally uniform across the workgroup.
 */
inline void pgame_wg_blelloch(__local uint* sdata, __local uint* s_block_sum, const uint lid) {
    barrier(CLK_LOCAL_MEM_FENCE);
    for (uint offset = 1u; offset < (uint)PG_SCAN_WG; offset <<= 1u) {
        const uint idx = (lid + 1u) * (offset << 1u) - 1u;
        if (idx < (uint)PG_SCAN_WG) {
            sdata[idx] += sdata[idx - offset];
        }
        barrier(CLK_LOCAL_MEM_FENCE);
    }
    if (lid == 0u) {
        *s_block_sum = sdata[PG_SCAN_WG - 1];
        sdata[PG_SCAN_WG - 1] = 0u;
    }
    barrier(CLK_LOCAL_MEM_FENCE);
    for (uint offset = (uint)(PG_SCAN_WG >> 1); offset > 0u; offset >>= 1u) {
        const uint idx = (lid + 1u) * (offset << 1u) - 1u;
        if (idx < (uint)PG_SCAN_WG) {
            const uint t = sdata[idx - offset];
            sdata[idx - offset] = sdata[idx];
            sdata[idx] += t;
        }
        barrier(CLK_LOCAL_MEM_FENCE);
    }
}

/*
 * Dual-array 3-level Blelloch exclusive prefix-sum (supports up to PG_SCAN_WG^3 elements).
 * scan_l1_buf layout:
 *   [0 .. sys_nb1-1]                         : sys_b1
 *   [sys_nb1 .. 2*sys_nb1-1]                 : sys_o1
 *   [2*sys_nb1 .. 2*sys_nb1+env_nb1-1]       : env_b1
 *   [2*sys_nb1+env_nb1 .. 2*(sys_nb1+env_nb1)-1] : env_o1
 * scan_l2_buf layout (size 4*PG_SCAN_WG + 4):
 *   [0 .. PG_SCAN_WG-1]                      : sys_b2
 *   [PG_SCAN_WG .. 2*PG_SCAN_WG-1]           : sys_o2
 *   [2*PG_SCAN_WG .. 3*PG_SCAN_WG-1]         : env_b2
 *   [3*PG_SCAN_WG .. 4*PG_SCAN_WG-1]         : env_o2
 *   [4*PG_SCAN_WG + 0]                       : total_sys_edges
 *   [4*PG_SCAN_WG + 1]                       : total_env_edges
 */
__kernel void pgame_scan_l0(
    __global const uint* pg_cfg,
    __global const uint* sys_deg,
    __global uint* sys_succs_begin,
    __global const uint* env_deg,
    __global uint* env_succs_begin,
    __global uint* scan_l1_buf
) {
    __local uint sdata[PG_SCAN_WG];
    __local uint s_bsum;
    const uint lid     = (uint)get_local_id(0);
    const uint bid     = (uint)get_group_id(0);
    const uint sys_nb1 = pg_cfg[PG_CFG_SYS_NB1];
    const uint env_nb1 = pg_cfg[PG_CFG_ENV_NB1];

    uint val = 0u;
    if (bid < sys_nb1) {
        const uint n_sys = pg_cfg[PG_CFG_N_SYS];
        const uint gid = bid * (uint)PG_SCAN_WG + lid;
        if (gid < n_sys) val = sys_deg[gid];
    } else {
        const uint ebid = bid - sys_nb1;
        if (ebid < env_nb1) {
            const uint n_env = pg_cfg[PG_CFG_N_ENV];
            const uint gid = ebid * (uint)PG_SCAN_WG + lid;
            if (gid < n_env) val = env_deg[gid];
        }
    }
    sdata[lid] = val;

    pgame_wg_blelloch(sdata, &s_bsum, lid);

    if (bid < sys_nb1) {
        const uint n_sys = pg_cfg[PG_CFG_N_SYS];
        const uint gid = bid * (uint)PG_SCAN_WG + lid;
        if (lid == 0u) scan_l1_buf[bid] = s_bsum;
        if (gid < n_sys) sys_succs_begin[gid] = sdata[lid];
    } else {
        const uint ebid = bid - sys_nb1;
        if (ebid < env_nb1) {
            const uint n_env = pg_cfg[PG_CFG_N_ENV];
            const uint gid = ebid * (uint)PG_SCAN_WG + lid;
            if (lid == 0u) scan_l1_buf[2u * sys_nb1 + ebid] = s_bsum;
            if (gid < n_env) env_succs_begin[gid] = sdata[lid];
        }
    }
}

__kernel void pgame_scan_l1(
    __global const uint* pg_cfg,
    __global uint* scan_l1_buf,
    __global uint* scan_l2_buf
) {
    __local uint sdata[PG_SCAN_WG];
    __local uint s_bsum;
    const uint lid     = (uint)get_local_id(0);
    const uint bid     = (uint)get_group_id(0);
    const uint sys_nb1 = pg_cfg[PG_CFG_SYS_NB1];
    const uint sys_nb2 = pg_cfg[PG_CFG_SYS_NB2];
    const uint env_nb1 = pg_cfg[PG_CFG_ENV_NB1];
    const uint env_nb2 = pg_cfg[PG_CFG_ENV_NB2];

    uint val = 0u;
    if (bid < sys_nb2) {
        const uint gid = bid * (uint)PG_SCAN_WG + lid;
        if (gid < sys_nb1) val = scan_l1_buf[gid];
    } else {
        const uint ebid = bid - sys_nb2;
        if (ebid < env_nb2) {
            const uint gid = ebid * (uint)PG_SCAN_WG + lid;
            if (gid < env_nb1) val = scan_l1_buf[2u * sys_nb1 + gid];
        }
    }
    sdata[lid] = val;

    pgame_wg_blelloch(sdata, &s_bsum, lid);

    if (bid < sys_nb2) {
        const uint gid = bid * (uint)PG_SCAN_WG + lid;
        if (lid == 0u) scan_l2_buf[bid] = s_bsum;
        if (gid < sys_nb1) scan_l1_buf[sys_nb1 + gid] = sdata[lid];
    } else {
        const uint ebid = bid - sys_nb2;
        if (ebid < env_nb2) {
            const uint gid = ebid * (uint)PG_SCAN_WG + lid;
            if (lid == 0u) scan_l2_buf[2u * (uint)PG_SCAN_WG + ebid] = s_bsum;
            if (gid < env_nb1) scan_l1_buf[2u * sys_nb1 + env_nb1 + gid] = sdata[lid];
        }
    }
}

__kernel void pgame_scan_l2(
    __global const uint* pg_cfg,
    __global uint* scan_l2_buf
) {
    __local uint sdata[PG_SCAN_WG];
    __local uint s_bsum;
    const uint lid = (uint)get_local_id(0);
    const uint bid = (uint)get_group_id(0);

    uint val = 0u;
    if (bid == 0u) {
        const uint sys_nb2 = pg_cfg[PG_CFG_SYS_NB2];
        if (lid < sys_nb2) val = scan_l2_buf[lid];
    } else if (bid == 1u) {
        const uint env_nb2 = pg_cfg[PG_CFG_ENV_NB2];
        if (lid < env_nb2) val = scan_l2_buf[2u * (uint)PG_SCAN_WG + lid];
    }
    sdata[lid] = val;

    pgame_wg_blelloch(sdata, &s_bsum, lid);

    if (bid == 0u) {
        const uint sys_nb2 = pg_cfg[PG_CFG_SYS_NB2];
        if (lid == 0u) scan_l2_buf[4u * (uint)PG_SCAN_WG + 0u] = s_bsum;
        if (lid < sys_nb2) scan_l2_buf[(uint)PG_SCAN_WG + lid] = sdata[lid];
    } else if (bid == 1u) {
        const uint env_nb2 = pg_cfg[PG_CFG_ENV_NB2];
        if (lid == 0u) scan_l2_buf[4u * (uint)PG_SCAN_WG + 1u] = s_bsum;
        if (lid < env_nb2) scan_l2_buf[3u * (uint)PG_SCAN_WG + lid] = sdata[lid];
    }
}

__kernel void pgame_scan_add(
    __global const uint* pg_cfg,
    __global uint* sys_succs_begin,
    __global uint* env_succs_begin,
    __global const uint* scan_l1_buf,
    __global const uint* scan_l2_buf
) {
    const uint lid     = (uint)get_local_id(0);
    const uint bid     = (uint)get_group_id(0);
    const uint sys_nb1 = pg_cfg[PG_CFG_SYS_NB1];
    const uint env_nb1 = pg_cfg[PG_CFG_ENV_NB1];

    if (bid < sys_nb1) {
        const uint n_sys = pg_cfg[PG_CFG_N_SYS];
        const uint gid = bid * (uint)PG_SCAN_WG + lid;
        if (gid < n_sys) {
            const uint off = scan_l1_buf[sys_nb1 + bid] + scan_l2_buf[(uint)PG_SCAN_WG + (bid / (uint)PG_SCAN_WG)];
            sys_succs_begin[gid] += off;
        }
        if (gid == 0u) {
            sys_succs_begin[n_sys] = scan_l2_buf[4u * (uint)PG_SCAN_WG + 0u];
        }
    } else {
        const uint ebid = bid - sys_nb1;
        if (ebid >= env_nb1) return;
        const uint n_env = pg_cfg[PG_CFG_N_ENV];
        const uint gid = ebid * (uint)PG_SCAN_WG + lid;
        if (gid < n_env) {
            const uint off = scan_l1_buf[2u * sys_nb1 + env_nb1 + ebid] +
                             scan_l2_buf[3u * (uint)PG_SCAN_WG + (ebid / (uint)PG_SCAN_WG)];
            env_succs_begin[gid] += off;
        }
        if (gid == 0u) {
            env_succs_begin[n_env] = scan_l2_buf[4u * (uint)PG_SCAN_WG + 1u];
        }
    }
}

/* Kernel: Fill compact SYS CSR arrays in parallel */
__kernel void pgame_fill_sys_csr(
    __global const uint* pg_cfg,
    __global const uint* sys_node_qx,
    __global const uint* sys_succs_begin,
    __global const uint* x_aps_bags,
    __global const uint* u_aps_bags,
    __global const int* dpa_tree_roots,
    __global const int* dpa_tree_nodes,
    __global const uint* dpa_leaf_succ,
    __global const uint* dpa_leaf_color,
    __global const uchar* dpa_is_top,
    __global const uchar* dpa_is_bottom,
    __global const uint* env_id_map,
    __global uint* sys_succs_node,
    __global uint* sys_succs_color,
    __global uint* sys_output_u
) {
    const uint n_sys = pg_cfg[PG_CFG_N_SYS];
    const uint sid = (uint)get_global_id(0);
    if (sid >= n_sys) return;

    const uint n_x         = pg_cfg[PG_CFG_N_X];
    const uint n_x_ext     = pg_cfg[PG_CFG_N_X_EXT];
    const uint n_u         = pg_cfg[PG_CFG_N_U];
    const uint has_x_aps   = pg_cfg[PG_CFG_HAS_X_APS];
    const uint has_u_aps   = pg_cfg[PG_CFG_HAS_U_APS];
    const uint n_state_aps = pg_cfg[PG_CFG_N_STATE_APS];

    const uint qx = sys_node_qx[sid];
    const uint q  = qx / n_x_ext;
    const uint x  = qx - q * n_x_ext;
    const uint lx = (x < n_x && has_x_aps != 0u) ? x_aps_bags[x] : 0u;

    uint pos = sys_succs_begin[sid];
    for (uint u = 0u; u < n_u; ++u) {
        const uint lu = (has_u_aps != 0u) ? u_aps_bags[u] : 0u;
        const uint leaf = pgame_eval_dpa_leaf(q, lx | (lu << n_state_aps), dpa_tree_roots, dpa_tree_nodes);
        const uint q_next = dpa_leaf_succ[leaf];
        if (dpa_is_bottom[q_next] != 0) {
            continue;
        }
        uint succ = PG_NODE_TOP_ID;
        if (dpa_is_top[q_next] == 0) {
            const ulong qxu = ((ulong)q_next * (ulong)n_x_ext + (ulong)x) * (ulong)n_u + (ulong)u;
            succ = env_id_map[qxu];
        }
        sys_succs_node[pos]  = succ;
        sys_succs_color[pos] = dpa_leaf_color[leaf];
        sys_output_u[pos]    = u;
        pos++;
    }
}

/* Kernel: Fill compact ENV CSR arrays in parallel */
__kernel void pgame_fill_env_csr(
    __global const uint* pg_cfg,
    __global const uint* init_states,
    __global const ulong* env_node_qxu,
    __global const uint* env_succs_begin,
    __global const xu_posts_t* xu_posts_bags,
    __constant const concrete_t* pg_grid_real,
    __constant const uint* pg_grid_int,
    __global const uint* sys_id_map,
    __global uint* env_succs_node,
    __global uint* env_input_x
) {
    const uint n_env = pg_cfg[PG_CFG_N_ENV];
    const uint eid = (uint)get_global_id(0);
    if (eid >= n_env) return;

    const uint n_init  = pg_cfg[PG_CFG_N_INIT];
    const uint q0      = pg_cfg[PG_CFG_Q0];
    const uint n_x     = pg_cfg[PG_CFG_N_X];
    const uint n_x_ext = pg_cfg[PG_CFG_N_X_EXT];
    const uint n_u     = pg_cfg[PG_CFG_N_U];

    uint pos = env_succs_begin[eid];
    if (eid == 0u) {
        for (uint i = 0u; i < n_init; ++i) {
            const uint x0 = init_states[i];
            env_succs_node[pos] = sys_id_map[q0 * n_x_ext + x0];
            env_input_x[pos]    = x0;
            pos++;
        }
        return;
    }

    const ulong qxu = env_node_qxu[eid];
    const uint u = (uint)(qxu % (ulong)n_u);
    const ulong tmp = qxu / (ulong)n_u;
    const uint x = (uint)(tmp % (ulong)n_x_ext);
    const uint q_next = (uint)(tmp / (ulong)n_x_ext);

    uint sym_lb[ssDim];
    uint dim_cnt[ssDim];
    int is_overflow = 0;
    const uint n_posts = pgame_compute_post_box(
        x, u, n_x, n_u, xu_posts_bags, pg_grid_real, pg_grid_int,
        sym_lb, dim_cnt, &is_overflow
    );

    if (is_overflow) {
        env_succs_node[pos] = sys_id_map[q_next * n_x_ext + n_x];
        env_input_x[pos]    = n_x;
        return;
    }

    uint cell[ssDim];
    for (uint d = 0u; d < (uint)ssDim; ++d) cell[d] = 0u;

    for (uint p = 0u; p < n_posts; ++p) {
        uint x_post = 0u;
        for (uint d = 0u; d < (uint)ssDim; ++d) {
            x_post += (sym_lb[d] + cell[d]) * pg_grid_int[(uint)ssDim + d];
        }
        env_succs_node[pos] = sys_id_map[q_next * n_x_ext + x_post];
        env_input_x[pos]    = x_post;
        pos++;

        cell[0]++;
        for (uint d = 0u; d + 1u < (uint)ssDim; ++d) {
            if (cell[d] == dim_cnt[d]) {
                cell[d] = 0u;
                cell[d + 1u]++;
            } else {
                break;
            }
        }
    }
}
