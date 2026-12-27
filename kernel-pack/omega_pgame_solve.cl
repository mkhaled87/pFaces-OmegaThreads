/*
 * omega_pgame_solve.cl
 *
 * Pure OpenCL 1.2 data-parallel Parity Game Strategy Iteration + Bellman-Ford
 * solver for pFaces. Included into omega.cl via pfaces-include; all arguments
 * are pFaces-managed buffers declared in omega.mem (no direct OpenCL API calls).
 */

#ifndef PG_NODE_TOP_ID
#define PG_NODE_TOP_ID 0xFFFFFFFDu
#endif

#ifndef PG_NODE_BOTTOM_ID
#define PG_NODE_BOTTOM_ID 0xFFFFFFFEu
#endif

#ifndef PG_EDGE_BOTTOM_ID
#define PG_EDGE_BOTTOM_ID 0xFFFFFFFFu
#endif

#define PGS_PLAYER_UNKNOWN ((char)0)
#define PGS_PLAYER_SYS     ((char)1)
#define PGS_PLAYER_ENV     ((char)-1)

#define PGS_DIST_INF     2147483646
#define PGS_DIST_NEG_INF (-2147483646)

#define PGS_MAX_REG_COLORS 16

/* Indices into ps_cfg[16] */
#define PS_CFG_N_SYS       0
#define PS_CFG_N_ENV       1
#define PS_CFG_N_SYS_EDGES 2
#define PS_CFG_N_COLORS    3
#define PS_CFG_PARITY      4
#define PS_CFG_PLAYER      5
#define PS_CFG_FORCE_ALL   6

inline int pgsolve_color_delta(const int parity, const uint c) {
    return 1 - (((parity + (int)c) & 1) << 1);
}

/* Kernel: Zero ps_status[0] (changed flag) on device without host sync */
__kernel void pgsolve_zero_u32(__global uint* ps_status) {
    if (get_global_id(0) == 0) {
        ps_status[0] = 0u;
    }
}

/* Kernel: Mark which colors appear on SYS edges */
__kernel void pgsolve_count_colors(
    __global const uint* ps_cfg,
    __global const uint* sys_succs_color,
    __global uint* color_buf
) {
    const uint n_sys_edges = ps_cfg[PS_CFG_N_SYS_EDGES];
    const uint gid = (uint)get_global_id(0);
    if (gid < n_sys_edges) {
        color_buf[sys_succs_color[gid]] = 1u;
    }
}

/* Kernel: Remap SYS edge colors in-place using reduced color map */
__kernel void pgsolve_remap_colors(
    __global const uint* ps_cfg,
    __global uint* sys_succs_color,
    __global const uint* color_buf
) {
    const uint n_sys_edges = ps_cfg[PS_CFG_N_SYS_EDGES];
    const uint gid = (uint)get_global_id(0);
    if (gid < n_sys_edges) {
        sys_succs_color[gid] = color_buf[sys_succs_color[gid]];
    }
}

/* Kernel: Initialize solver winner, strategy, and status arrays on device */
__kernel void pgsolve_init_state(
    __global const uint* ps_cfg,
    __global char* sys_winner,
    __global char* env_winner,
    __global uchar* sys_strategy,
    __global uint* env_strategy,
    __global uint* ps_status
) {
    const uint gid = (uint)get_global_id(0);
    const uint n_sys       = ps_cfg[PS_CFG_N_SYS];
    const uint n_env       = ps_cfg[PS_CFG_N_ENV];
    const uint n_sys_edges = ps_cfg[PS_CFG_N_SYS_EDGES];

    if (gid < n_sys) {
        sys_winner[gid] = PGS_PLAYER_UNKNOWN;
    }
    if (gid < n_env) {
        env_winner[gid] = PGS_PLAYER_UNKNOWN;
        env_strategy[gid] = PG_EDGE_BOTTOM_ID;
    }
    if (gid < n_sys_edges) {
        sys_strategy[gid] = 0;
    }
    if (gid == 0u) {
        ps_status[0] = 0u;
        ps_status[1] = 0u;
    }
}

/* Kernel: Bellman-Ford distance + dirty initialization for SYS nodes */
__kernel void pgsolve_bf_init_sys(
    __global const uint* ps_cfg,
    __global const char* sys_winner,
    __global int* sys_dist,
    __global uchar* sys_dirty
) {
    const uint n_sys    = ps_cfg[PS_CFG_N_SYS];
    const uint n_colors = ps_cfg[PS_CFG_N_COLORS];
    const int player    = (int)ps_cfg[PS_CFG_PLAYER];
    const uint i = (uint)get_global_id(0);
    if (i >= n_sys) return;

    const char w = sys_winner[i];
    const ulong k = (ulong)i * (ulong)n_colors;
    if ((int)w == player || (player == (int)PGS_PLAYER_ENV && w == PGS_PLAYER_UNKNOWN)) {
        sys_dist[k] = player * PGS_DIST_INF;
    } else {
        for (uint l = 0u; l < n_colors; ++l) {
            sys_dist[k + l] = 0;
        }
    }
    sys_dirty[i] = 1;
}

/* Kernel: Bellman-Ford distance + dirty initialization for ENV nodes */
__kernel void pgsolve_bf_init_env(
    __global const uint* ps_cfg,
    __global const char* env_winner,
    __global int* env_dist,
    __global uchar* env_dirty
) {
    const uint n_env    = ps_cfg[PS_CFG_N_ENV];
    const uint n_colors = ps_cfg[PS_CFG_N_COLORS];
    const int player    = (int)ps_cfg[PS_CFG_PLAYER];
    const uint i = (uint)get_global_id(0);
    if (i >= n_env) return;

    const char w = env_winner[i];
    const ulong k = (ulong)i * (ulong)n_colors;
    if ((int)w == player || (player == (int)PGS_PLAYER_SYS && w == PGS_PLAYER_UNKNOWN)) {
        env_dist[k] = player * PGS_DIST_INF;
    } else {
        for (uint l = 0u; l < n_colors; ++l) {
            env_dist[k + l] = 0;
        }
    }
    env_dirty[i] = 1;
}

/* Kernel: Bellman-Ford SYS iteration with bipartite dirty-flag propagation */
__kernel void pgsolve_bf_sys_iter(
    __global const uint* ps_cfg,
    __global const char* sys_winner,
    __global const uint* sys_succs_begin,
    __global const uint* sys_succs_node,
    __global const uint* sys_succs_color,
    __global const uchar* sys_strategy,
    __global int* sys_dist,
    __global const int* env_dist,
    __global uchar* sys_dirty,
    __global const uchar* env_dirty,
    __global uint* ps_status
) {
    __local uint wg_changed;
    const uint lid = (uint)get_local_id(0);
    if (lid == 0u) wg_changed = 0u;
    barrier(CLK_LOCAL_MEM_FENCE);

    const uint n_sys    = ps_cfg[PS_CFG_N_SYS];
    const uint n_env    = ps_cfg[PS_CFG_N_ENV];
    const uint n_colors = ps_cfg[PS_CFG_N_COLORS];
    const int parity    = (int)ps_cfg[PS_CFG_PARITY];
    const int player    = (int)ps_cfg[PS_CFG_PLAYER];
    const int force_all = (int)ps_cfg[PS_CFG_FORCE_ALL];

    const uint i = (uint)get_global_id(0);
    uint node_changed = 0u;

    if (i < n_sys) {
        if (sys_winner[i] != PGS_PLAYER_UNKNOWN) {
            sys_dirty[i] = 0;
        } else {
            const ulong k = (ulong)i * (ulong)n_colors;
            const uint e_begin = sys_succs_begin[i];
            const uint e_end   = sys_succs_begin[i + 1u];

            if (player == (int)PGS_PLAYER_SYS) {
                uint any_dirty = (force_all != 0) ? 1u : 0u;
                if (any_dirty == 0u) {
                    for (uint j = e_begin; j < e_end; ++j) {
                        if (sys_strategy[j] != 0) {
                            const uint succ = sys_succs_node[j];
                            if (succ < n_env && env_dirty[succ] != 0) {
                                any_dirty = 1u;
                                break;
                            }
                        }
                    }
                }

                if (any_dirty == 0u) {
                    sys_dirty[i] = 0;
                } else if (n_colors <= (uint)PGS_MAX_REG_COLORS) {
                    int old_d[PGS_MAX_REG_COLORS];
                    int cur_d[PGS_MAX_REG_COLORS];
                    for (uint l = 0u; l < n_colors; ++l) {
                        old_d[l] = sys_dist[k + l];
                        cur_d[l] = 0;
                    }

                    for (uint j = e_begin; j < e_end; ++j) {
                        if (sys_strategy[j] == 0) continue;
                        const uint succ = sys_succs_node[j];
                        if (succ == PG_NODE_BOTTOM_ID) continue;
                        if (succ == PG_NODE_TOP_ID) {
                            cur_d[0] = PGS_DIST_INF;
                            break;
                        }
                        const ulong m = (ulong)succ * (ulong)n_colors;
                        if (succ < n_env) {
                            const int env0 = env_dist[m];
                            if (env0 == PGS_DIST_INF) {
                                cur_d[0] = PGS_DIST_INF;
                                break;
                            } else if (env0 == PGS_DIST_NEG_INF) {
                                continue;
                            }
                        }

                        const uint c = sys_succs_color[j];
                        const long delta = (long)pgsolve_color_delta(parity, c);
                        uint local_better = 0u;
                        for (uint l = 0u; l < n_colors; ++l) {
                            const long d_succ = (succ < n_env) ? (long)env_dist[m + l] : 0L;
                            const long d_cur  = (long)cur_d[l] - ((l == c) ? delta : 0L);
                            if (local_better != 0u || d_succ > d_cur) {
                                cur_d[l] = (int)(d_succ + ((l == c) ? delta : 0L));
                                local_better = 1u;
                            } else if (d_succ != d_cur) {
                                break;
                            }
                        }
                    }

                    uint diff = (force_all != 0) ? 1u : 0u;
                    if (cur_d[0] != old_d[0]) {
                        diff = 1u;
                    } else if (cur_d[0] != PGS_DIST_INF) {
                        for (uint l = 1u; l < n_colors; ++l) {
                            if (cur_d[l] != old_d[l]) {
                                diff = 1u;
                                break;
                            }
                        }
                    }

                    if (diff != 0u) {
                        for (uint l = 0u; l < n_colors; ++l) {
                            sys_dist[k + l] = cur_d[l];
                        }
                    }
                    sys_dirty[i] = (uchar)diff;
                    node_changed = diff;
                } else {
                    for (uint l = 0u; l < n_colors; ++l) sys_dist[k + l] = 0;
                    for (uint j = e_begin; j < e_end; ++j) {
                        if (sys_strategy[j] == 0) continue;
                        const uint succ = sys_succs_node[j];
                        if (succ == PG_NODE_BOTTOM_ID) continue;
                        if (succ == PG_NODE_TOP_ID) { sys_dist[k] = PGS_DIST_INF; break; }
                        const ulong m = (ulong)succ * (ulong)n_colors;
                        if (succ < n_env) {
                            const int env0 = env_dist[m];
                            if (env0 == PGS_DIST_INF) { sys_dist[k] = PGS_DIST_INF; break; }
                            if (env0 == PGS_DIST_NEG_INF) continue;
                        }
                        const uint c = sys_succs_color[j];
                        const long delta = (long)pgsolve_color_delta(parity, c);
                        uint local_better = 0u;
                        for (uint l = 0u; l < n_colors; ++l) {
                            const long d_succ = (succ < n_env) ? (long)env_dist[m + l] : 0L;
                            const long d_cur  = (long)sys_dist[k + l] - ((l == c) ? delta : 0L);
                            if (local_better != 0u || d_succ > d_cur) {
                                sys_dist[k + l] = (int)(d_succ + ((l == c) ? delta : 0L));
                                local_better = 1u;
                            } else if (d_succ != d_cur) {
                                break;
                            }
                        }
                    }
                    sys_dirty[i] = 1;
                    node_changed = 1u;
                }
            } else {
                if (n_colors <= (uint)PGS_MAX_REG_COLORS) {
                    int cur_d[PGS_MAX_REG_COLORS];
                    cur_d[0] = sys_dist[k];
                    if (cur_d[0] == PGS_DIST_INF) {
                        sys_dirty[i] = 0;
                    } else {
                        for (uint l = 1u; l < n_colors; ++l) cur_d[l] = sys_dist[k + l];
                        for (uint j = e_begin; j < e_end; ++j) {
                            const uint succ = sys_succs_node[j];
                            if (succ == PG_NODE_BOTTOM_ID) continue;
                            if (succ == PG_NODE_TOP_ID) {
                                cur_d[0] = PGS_DIST_INF;
                                node_changed = 1u;
                                break;
                            }
                            if (force_all == 0 && succ < n_env && env_dirty[succ] == 0) {
                                continue;
                            }
                            const ulong m = (ulong)succ * (ulong)n_colors;
                            if (succ < n_env) {
                                const int env0 = env_dist[m];
                                if (env0 == PGS_DIST_INF) {
                                    cur_d[0] = PGS_DIST_INF;
                                    node_changed = 1u;
                                    break;
                                } else if (env0 == PGS_DIST_NEG_INF) {
                                    continue;
                                }
                            }
                            const uint c = sys_succs_color[j];
                            const long delta = (long)pgsolve_color_delta(parity, c);
                            uint local_better = 0u;
                            for (uint l = 0u; l < n_colors; ++l) {
                                const long d_succ = (succ < n_env) ? (long)env_dist[m + l] : 0L;
                                const long d_cur  = (long)cur_d[l] - ((l == c) ? delta : 0L);
                                if (local_better != 0u || d_succ > d_cur) {
                                    cur_d[l] = (int)(d_succ + ((l == c) ? delta : 0L));
                                    local_better = 1u;
                                } else if (d_succ != d_cur) {
                                    break;
                                }
                            }
                            if (local_better != 0u) node_changed = 1u;
                        }
                        if (node_changed != 0u) {
                            for (uint l = 0u; l < n_colors; ++l) sys_dist[k + l] = cur_d[l];
                        }
                        sys_dirty[i] = (uchar)node_changed;
                    }
                } else {
                    if (sys_dist[k] == PGS_DIST_INF) {
                        sys_dirty[i] = 0;
                    } else {
                        for (uint j = e_begin; j < e_end; ++j) {
                            const uint succ = sys_succs_node[j];
                            if (succ == PG_NODE_BOTTOM_ID) continue;
                            if (succ == PG_NODE_TOP_ID) { sys_dist[k] = PGS_DIST_INF; node_changed = 1u; break; }
                            if (force_all == 0 && succ < n_env && env_dirty[succ] == 0) continue;
                            const ulong m = (ulong)succ * (ulong)n_colors;
                            if (succ < n_env) {
                                const int env0 = env_dist[m];
                                if (env0 == PGS_DIST_INF) { sys_dist[k] = PGS_DIST_INF; node_changed = 1u; break; }
                                if (env0 == PGS_DIST_NEG_INF) continue;
                            }
                            const uint c = sys_succs_color[j];
                            const long delta = (long)pgsolve_color_delta(parity, c);
                            uint local_better = 0u;
                            for (uint l = 0u; l < n_colors; ++l) {
                                const long d_succ = (succ < n_env) ? (long)env_dist[m + l] : 0L;
                                const long d_cur  = (long)sys_dist[k + l] - ((l == c) ? delta : 0L);
                                if (local_better != 0u || d_succ > d_cur) {
                                    sys_dist[k + l] = (int)(d_succ + ((l == c) ? delta : 0L));
                                    local_better = 1u;
                                } else if (d_succ != d_cur) {
                                    break;
                                }
                            }
                            if (local_better != 0u) node_changed = 1u;
                        }
                        sys_dirty[i] = (uchar)node_changed;
                    }
                }
            }
        }
    }

    if (node_changed != 0u) wg_changed = 1u;
    barrier(CLK_LOCAL_MEM_FENCE);
    if (lid == 0u && wg_changed != 0u) {
        atomic_or(&ps_status[0], 1u);
    }
}

/* Kernel: Bellman-Ford ENV iteration with bipartite dirty-flag propagation */
__kernel void pgsolve_bf_env_iter(
    __global const uint* ps_cfg,
    __global const char* env_winner,
    __global const uint* env_succs_begin,
    __global const uint* env_succs_node,
    __global const uint* env_strategy,
    __global const int* sys_dist,
    __global int* env_dist,
    __global const uchar* sys_dirty,
    __global uchar* env_dirty,
    __global uint* ps_status
) {
    __local uint wg_changed;
    const uint lid = (uint)get_local_id(0);
    if (lid == 0u) wg_changed = 0u;
    barrier(CLK_LOCAL_MEM_FENCE);

    const uint n_env    = ps_cfg[PS_CFG_N_ENV];
    const uint n_colors = ps_cfg[PS_CFG_N_COLORS];
    const int player    = (int)ps_cfg[PS_CFG_PLAYER];
    const int force_all = (int)ps_cfg[PS_CFG_FORCE_ALL];

    const uint i = (uint)get_global_id(0);
    uint node_changed = 0u;

    if (i < n_env) {
        if (env_winner[i] != PGS_PLAYER_UNKNOWN) {
            env_dirty[i] = 0;
        } else {
            const ulong k = (ulong)i * (ulong)n_colors;
            if (player == (int)PGS_PLAYER_SYS) {
                const uint e_begin = env_succs_begin[i];
                const uint e_end   = env_succs_begin[i + 1u];

                uint any_dirty = (force_all != 0) ? 1u : 0u;
                if (any_dirty == 0u) {
                    for (uint j = e_begin; j < e_end; ++j) {
                        if (sys_dirty[env_succs_node[j]] != 0) {
                            any_dirty = 1u;
                            break;
                        }
                    }
                }

                if (any_dirty == 0u) {
                    env_dirty[i] = 0;
                } else if (n_colors <= (uint)PGS_MAX_REG_COLORS) {
                    int cur_d[PGS_MAX_REG_COLORS];
                    for (uint l = 0u; l < n_colors; ++l) cur_d[l] = env_dist[k + l];

                    for (uint j = e_begin; j < e_end; ++j) {
                        const uint succ = env_succs_node[j];
                        if (force_all == 0 && sys_dirty[succ] == 0) continue;
                        const ulong m = (ulong)succ * (ulong)n_colors;
                        if (sys_dist[m] < PGS_DIST_INF) {
                            uint local_better = 0u;
                            for (uint l = 0u; l < n_colors; ++l) {
                                const int d_succ = sys_dist[m + l];
                                const int d_cur  = cur_d[l];
                                if (local_better != 0u || d_succ < d_cur) {
                                    cur_d[l] = d_succ;
                                    local_better = 1u;
                                } else if (d_succ != d_cur) {
                                    break;
                                }
                            }
                            if (local_better != 0u) node_changed = 1u;
                        }
                    }
                    if (node_changed != 0u) {
                        for (uint l = 0u; l < n_colors; ++l) env_dist[k + l] = cur_d[l];
                    }
                    env_dirty[i] = (uchar)node_changed;
                } else {
                    for (uint j = e_begin; j < e_end; ++j) {
                        const uint succ = env_succs_node[j];
                        if (force_all == 0 && sys_dirty[succ] == 0) continue;
                        const ulong m = (ulong)succ * (ulong)n_colors;
                        if (sys_dist[m] < PGS_DIST_INF) {
                            uint local_better = 0u;
                            for (uint l = 0u; l < n_colors; ++l) {
                                const int d_succ = sys_dist[m + l];
                                const int d_cur  = env_dist[k + l];
                                if (local_better != 0u || d_succ < d_cur) {
                                    env_dist[k + l] = d_succ;
                                    local_better = 1u;
                                } else if (d_succ != d_cur) {
                                    break;
                                }
                            }
                            if (local_better != 0u) node_changed = 1u;
                        }
                    }
                    env_dirty[i] = (uchar)node_changed;
                }
            } else {
                const uint j = env_strategy[i];
                if (j == PG_EDGE_BOTTOM_ID) {
                    env_dirty[i] = (uchar)(force_all != 0 ? 1 : 0);
                } else {
                    const uint succ = env_succs_node[j];
                    if (force_all == 0 && sys_dirty[succ] == 0) {
                        env_dirty[i] = 0;
                    } else {
                        const ulong m = (ulong)succ * (ulong)n_colors;
                        for (uint l = 0u; l < n_colors; ++l) {
                            env_dist[k + l] = sys_dist[m + l];
                        }
                        env_dirty[i] = 1;
                    }
                }
            }
        }
    }

    if (node_changed != 0u) wg_changed = 1u;
    barrier(CLK_LOCAL_MEM_FENCE);
    if (lid == 0u && wg_changed != 0u) {
        atomic_or(&ps_status[0], 1u);
    }
}

/* Kernel: Strategy Improvement for SYS_PLAYER */
__kernel void pgsolve_si_sys(
    __global const uint* ps_cfg,
    __global const char* sys_winner,
    __global const char* env_winner,
    __global const uint* sys_succs_begin,
    __global const uint* sys_succs_node,
    __global const uint* sys_succs_color,
    __global uchar* sys_strategy,
    __global const int* sys_dist,
    __global const int* env_dist,
    __global uint* ps_status
) {
    __local uint wg_changed;
    const uint lid = (uint)get_local_id(0);
    if (lid == 0u) wg_changed = 0u;
    barrier(CLK_LOCAL_MEM_FENCE);

    const uint n_sys    = ps_cfg[PS_CFG_N_SYS];
    const uint n_env    = ps_cfg[PS_CFG_N_ENV];
    const uint n_colors = ps_cfg[PS_CFG_N_COLORS];
    const int parity    = (int)ps_cfg[PS_CFG_PARITY];

    const uint i = (uint)get_global_id(0);
    uint node_changed = 0u;

    if (i < n_sys && sys_winner[i] == PGS_PLAYER_UNKNOWN) {
        const ulong k = (ulong)i * (ulong)n_colors;
        if (sys_dist[k] < PGS_DIST_INF) {
            const uint e_begin = sys_succs_begin[i];
            const uint e_end   = sys_succs_begin[i + 1u];

            int cur_d[PGS_MAX_REG_COLORS];
            if (n_colors <= (uint)PGS_MAX_REG_COLORS) {
                for (uint l = 0u; l < n_colors; ++l) cur_d[l] = sys_dist[k + l];
            }

            for (uint j = e_begin; j < e_end; ++j) {
                sys_strategy[j] = 0;
                const uint succ = sys_succs_node[j];
                if (succ == PG_NODE_TOP_ID) {
                    sys_strategy[j] = 1;
                    node_changed = 1u;
                } else if (succ < n_env && env_winner[succ] != PGS_PLAYER_ENV) {
                    int improvement = 1;
                    const ulong m = (ulong)succ * (ulong)n_colors;
                    const int env0 = env_dist[m];
                    if (env0 == PGS_DIST_INF) {
                        node_changed = 1u;
                    } else if (env0 == PGS_DIST_NEG_INF) {
                        improvement = 0;
                    } else {
                        const uint c = sys_succs_color[j];
                        const long delta = (long)pgsolve_color_delta(parity, c);

                        for (uint l = 0u; l < n_colors; ++l) {
                            const long d_base = (n_colors <= (uint)PGS_MAX_REG_COLORS) ? (long)cur_d[l] : (long)sys_dist[k + l];
                            const long d_cur  = d_base - ((l == c) ? delta : 0L);
                            const long d_succ = (long)env_dist[m + l];
                            if (d_succ > d_cur) {
                                node_changed = 1u;
                                break;
                            } else if (d_succ != d_cur) {
                                improvement = 0;
                                break;
                            }
                        }
                    }
                    if (improvement != 0) {
                        sys_strategy[j] = 1;
                    }
                }
            }
        }
    }

    if (node_changed != 0u) wg_changed = 1u;
    barrier(CLK_LOCAL_MEM_FENCE);
    if (lid == 0u && wg_changed != 0u) {
        atomic_or(&ps_status[0], 1u);
    }
}

/* Kernel: Strategy Improvement for ENV_PLAYER */
__kernel void pgsolve_si_env(
    __global const uint* ps_cfg,
    __global const char* sys_winner,
    __global const char* env_winner,
    __global const uint* env_succs_begin,
    __global const uint* env_succs_node,
    __global uint* env_strategy,
    __global const int* sys_dist,
    __global const int* env_dist,
    __global uint* ps_status
) {
    __local uint wg_changed;
    const uint lid = (uint)get_local_id(0);
    if (lid == 0u) wg_changed = 0u;
    barrier(CLK_LOCAL_MEM_FENCE);

    const uint n_env    = ps_cfg[PS_CFG_N_ENV];
    const uint n_colors = ps_cfg[PS_CFG_N_COLORS];

    const uint i = (uint)get_global_id(0);
    uint node_changed = 0u;

    if (i < n_env && env_winner[i] == PGS_PLAYER_UNKNOWN) {
        const ulong k = (ulong)i * (ulong)n_colors;
        if (env_dist[k] > PGS_DIST_NEG_INF) {
            const uint e_begin = env_succs_begin[i];
            const uint e_end   = env_succs_begin[i + 1u];

            int cur_d[PGS_MAX_REG_COLORS];
            if (n_colors <= (uint)PGS_MAX_REG_COLORS) {
                for (uint l = 0u; l < n_colors; ++l) cur_d[l] = env_dist[k + l];
            }

            for (uint j = e_begin; j < e_end; ++j) {
                const uint succ = env_succs_node[j];
                if (sys_winner[succ] != PGS_PLAYER_SYS) {
                    int improvement = 0;
                    const ulong m = (ulong)succ * (ulong)n_colors;
                    if (sys_dist[m] == PGS_DIST_NEG_INF) {
                        improvement = 1;
                    } else {
                        for (uint l = 0u; l < n_colors; ++l) {
                            const int d_cur  = (n_colors <= (uint)PGS_MAX_REG_COLORS) ? cur_d[l] : env_dist[k + l];
                            const int d_succ = sys_dist[m + l];
                            if (d_succ < d_cur) {
                                improvement = 1;
                                break;
                            } else if (d_succ != d_cur) {
                                break;
                            }
                        }
                    }
                    if (improvement != 0) {
                        node_changed = 1u;
                        env_strategy[i] = j;
                        break;
                    }
                }
            }
        }
    }

    if (node_changed != 0u) wg_changed = 1u;
    barrier(CLK_LOCAL_MEM_FENCE);
    if (lid == 0u && wg_changed != 0u) {
        atomic_or(&ps_status[0], 1u);
    }
}

/* Kernel: Mark newly won ENV nodes & publish env_winner[0] in ps_status[1] */
__kernel void pgsolve_update_env_nodes(
    __global const uint* ps_cfg,
    __global char* env_winner,
    __global const int* env_dist,
    __global uint* ps_status
) {
    const uint n_env    = ps_cfg[PS_CFG_N_ENV];
    const uint n_colors = ps_cfg[PS_CFG_N_COLORS];
    const int player    = (int)ps_cfg[PS_CFG_PLAYER];
    const uint i = (uint)get_global_id(0);
    if (i >= n_env) return;

    if (env_winner[i] == PGS_PLAYER_UNKNOWN && env_dist[(ulong)i * (ulong)n_colors] == player * PGS_DIST_INF) {
        env_winner[i] = (char)player;
    }
    if (i == 0u) {
        ps_status[1] = (uint)(int)env_winner[0];
    }
}

/* Kernel: Mark newly won SYS nodes & prune non-winning strategy edges */
__kernel void pgsolve_update_sys_nodes(
    __global const uint* ps_cfg,
    __global char* sys_winner,
    __global const char* env_winner,
    __global const uint* sys_succs_begin,
    __global const uint* sys_succs_node,
    __global uchar* sys_strategy,
    __global const int* sys_dist,
    __global const int* env_dist
) {
    const uint n_sys    = ps_cfg[PS_CFG_N_SYS];
    const uint n_env    = ps_cfg[PS_CFG_N_ENV];
    const uint n_colors = ps_cfg[PS_CFG_N_COLORS];
    const int player    = (int)ps_cfg[PS_CFG_PLAYER];
    const uint i = (uint)get_global_id(0);
    if (i >= n_sys) return;

    if (sys_winner[i] == PGS_PLAYER_UNKNOWN && sys_dist[(ulong)i * (ulong)n_colors] == player * PGS_DIST_INF) {
        sys_winner[i] = (char)player;
        if (player == (int)PGS_PLAYER_SYS) {
            const uint e_begin = sys_succs_begin[i];
            const uint e_end   = sys_succs_begin[i + 1u];
            for (uint j = e_begin; j < e_end; ++j) {
                if (sys_strategy[j] != 0) {
                    const uint succ = sys_succs_node[j];
                    if (succ < n_env &&
                        env_winner[succ] == PGS_PLAYER_UNKNOWN &&
                        env_dist[(ulong)succ * (ulong)n_colors] < PGS_DIST_INF) {
                        sys_strategy[j] = 0;
                    }
                }
            }
        }
    }
}
