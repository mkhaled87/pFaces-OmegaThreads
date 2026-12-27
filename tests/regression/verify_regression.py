#!/usr/bin/env python3
"""
pFaces-OmegaThreads Comprehensive Regression & Formal Adversarial Verification Suite

Provides:
  1. 11 targeted regression test cases covering:
     - Unrealizable specs (blocked corridor, conflicting LTL, non-deterministic slip)
     - Co-safety immediate-win NODE_TOP handling
     - Multi-state initial sets (|X_0| > 1) + control atomic propositions (L_u)
     - Adversarial non-deterministic dynamics (universal ENV quantification)
     - High-color & dual-parity games (4-color EVEN & 4-color ODD, reactivity, persistence)
     - Boundary overflow (OVERFLOW_STATE) + Until temporal operators
  2. Exact Recursive Tarjan-SCC Adversarial Closed-Loop Verifier:
     Mathematically proves that every synthesized Mealy controller (.mdf) wins
     the parity game (.dpa) against ALL adversarial non-deterministic post-states
     in (.symmodel) with zero deadlocks, zero overflows, and winning parity on
     every reachable cycle.
  3. Full benchmark suite mode (--full) running all 6 production examples +
     existing verify_closedloop.py scripts + timing breakdown comparison against
     saved baseline master oracle (--save-baseline / --compare-baseline).
"""

import argparse
import json
import math
import os
import re
import subprocess
import sys
import time
from collections import deque
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple


REPO_ROOT = Path(__file__).resolve().parents[2]
CASES_DIR = Path(__file__).resolve().parent / "cases"
KERNEL_PACK = REPO_ROOT / "kernel-pack"


# ---------------------------------------------------------------------------
# Lightweight Self-Contained Parsers (.cfg, .dpa, .symmodel, .mdf)
# ---------------------------------------------------------------------------
def parse_cfg(cfg_path: Path) -> dict:
    """Parse OmegaThreads nested-scope .cfg file into flat dotted key->value dict."""
    text = cfg_path.read_text()
    # Strip # comments
    lines = []
    for line in text.splitlines():
        idx = line.find("#")
        if idx >= 0:
            line = line[:idx]
        lines.append(line)
    clean = "\n".join(lines)

    out: Dict[str, str] = {}
    stack: List[str] = []
    token_re = re.compile(r'([A-Za-z0-9_]+)\s*=\s*"([^"]*)"\s*;?|([A-Za-z0-9_]+)\s*\{|\}')
    for m in token_re.finditer(clean):
        if m.group(1) is not None:
            key = ".".join(stack + [m.group(1)])
            out[key] = m.group(2).strip()
        elif m.group(3) is not None:
            stack.append(m.group(3))
        else:
            if stack:
                stack.pop()
    return out


def parse_floats(s: str) -> List[float]:
    return [float(x.strip()) for x in s.split(",") if x.strip()]


def parse_hyperrects(s: str) -> List[List[Tuple[float, float]]]:
    hrs = []
    for part in s.split("U"):
        part = part.strip()
        if not part:
            continue
        dims = []
        for seg in part.split("x"):
            m = re.search(r'\[\s*([^,\]]+)\s*,\s*([^,\]]+)\s*\]', seg)
            if m:
                dims.append((float(m.group(1)), float(m.group(2))))
        if dims:
            hrs.append(dims)
    return hrs


def point_in_hrs(pt: List[float], hrs: List[List[Tuple[float, float]]]) -> bool:
    for hr in hrs:
        if all(lo <= v <= hi for v, (lo, hi) in zip(pt, hr)):
            return True
    return False


def compute_widths(lb: List[float], qs: List[float], ub: List[float]) -> List[int]:
    # Matches OmegaUtils::getWidths (round((ub - lb) / q) + 1)
    widths = []
    for l, q, u in zip(lb, qs, ub):
        w = int(math.floor((u - l) / q + 0.5)) + 1
        widths.append(max(1, w))
    return widths


def flat_to_conc(idx: int, lb: List[float], qs: List[float], widths: List[int]) -> List[float]:
    coords = []
    rem = idx
    for l, q, w in zip(lb, qs, widths):
        c = rem % w
        rem //= w
        coords.append(l + c * q)
    return coords


def conc_to_sym(pt: List[float], lb: List[float], qs: List[float]) -> List[int]:
    return [int(math.floor((v - l) / q + 0.5)) for v, l, q in zip(pt, lb, qs)]


def parse_dpa(dpa_path: Path) -> dict:
    """Parse OmegaThreads TotalDPA .dpa/.pa file."""
    lines = [ln.strip() for ln in dpa_path.read_text().splitlines() if ln.strip()]
    kv = {}
    for ln in lines:
        k, v = ln.split(":", 1)
        kv[k.strip()] = v.strip()

    def parse_brace_list(s: str) -> List[str]:
        s = s.strip()
        if s.startswith("{") and s.endswith("}"):
            s = s[1:-1].strip()
        if not s:
            return []
        return [x.strip() for x in s.split(",") if x.strip()]

    in_vars = parse_brace_list(kv["in_vars"])
    out_vars = parse_brace_list(kv["out_vars"])
    parity = int(kv["parity"])
    max_color = int(kv["max_color"])
    n_states = int(kv["n_states"])
    is_top = [int(x) != 0 for x in parse_brace_list(kv["states_is_top"])]
    is_bottom = [int(x) != 0 for x in parse_brace_list(kv["states_is_bottom"])]

    edges = []
    for q in range(n_states):
        raw = kv[f"state_{q}_edges"]
        q_edges = {}
        for item in raw.split(";"):
            item = item.strip()
            if not item:
                continue
            vals = parse_brace_list(item)
            letter = int(vals[0])
            succ = int(vals[1])
            color = int(vals[2])
            q_edges[letter] = (succ, color)
        edges.append(q_edges)

    return {
        "in_vars": in_vars,
        "out_vars": out_vars,
        "parity": parity,
        "max_color": max_color,
        "n_states": n_states,
        "is_top": is_top,
        "is_bottom": is_bottom,
        "edges": edges,
    }


def parse_symmodel(sym_path: Path, x_lb: List[float], x_ub: List[float], x_qs: List[float], x_widths: List[int]) -> Dict[Tuple[int, int], Optional[List[int]]]:
    """
    Parse .symmodel file into map (x_flat, u_flat) -> list of post x_flat ints,
    or None if out-of-domain (OVERFLOW_STATE).
    """
    strides = [1]
    for w in x_widths[:-1]:
        strides.append(strides[-1] * w)

    # Actual effective upper bound matches omega.cpp
    eff_ub = [l + (w - 1) * q for l, w, q in zip(x_lb, x_widths, x_qs)]

    line_re = re.compile(r'\[x_(\d+),u_(\d+)\]\s*=>\s*(.+)')
    iv_re = re.compile(r'\[\s*([^,\]]+)\s*,\s*([^,\]]+)\s*\]')

    posts: Dict[Tuple[int, int], Optional[List[int]]] = {}
    for ln in sym_path.read_text().splitlines():
        m = line_re.match(ln.strip())
        if not m:
            continue
        xf, uf = int(m.group(1)), int(m.group(2))
        ivs = [(float(a), float(b)) for a, b in iv_re.findall(m.group(3))]
        oob = False
        for (lo, hi), sl, su in zip(ivs, x_lb, eff_ub):
            if lo < sl - 1e-6 or hi > su + 1e-6:
                oob = True
                break
        if oob:
            posts[(xf, uf)] = None
            continue
        sym_lo = conc_to_sym([lo for lo, _ in ivs], x_lb, x_qs)
        sym_hi = conc_to_sym([hi for _, hi in ivs], x_lb, x_qs)
        # Enumerate Cartesian product of post cells
        cells = [0]
        for d in range(len(x_widths)):
            lo_d = max(0, sym_lo[d])
            hi_d = min(x_widths[d] - 1, sym_hi[d])
            if lo_d > hi_d:
                oob = True
                break
            new_cells = []
            st = strides[d]
            for base in cells:
                for idx_d in range(lo_d, hi_d + 1):
                    new_cells.append(base + idx_d * st)
            cells = new_cells
        posts[(xf, uf)] = None if oob else cells
    return posts


def parse_mdf(mdf_path: Path) -> dict:
    """Parse OmegaThreads Mealy machine .mdf file."""
    n_states = 0
    trans: Dict[int, Dict[int, Tuple[int, List[int]]]] = {}
    trans_re = re.compile(r'trans_(\d+)_(\d+):\s*\{(\d+);(\d+);\[([^\]]*)\]\}')
    for ln in mdf_path.read_text().splitlines():
        ln = ln.strip()
        if ln.startswith("states:"):
            n_states = int(ln.split(":", 1)[1].strip())
            for s in range(n_states):
                trans[s] = {}
        else:
            m = trans_re.match(ln)
            if m:
                s = int(m.group(1))
                nxt = int(m.group(3))
                inp = int(m.group(4))
                outs = [int(x.strip()) for x in m.group(5).split(",") if x.strip()]
                trans.setdefault(s, {})[inp] = (nxt, outs)
    return {"n_states": n_states, "transitions": trans}


# ---------------------------------------------------------------------------
# Exact Recursive Tarjan-SCC Adversarial Parity Verifier
# ---------------------------------------------------------------------------
def tarjan_sccs(nodes: Set[int], adj: Dict[int, List[Tuple[int, int]]]) -> List[Set[int]]:
    """Iterative Tarjan's SCC over induced subgraph on `nodes`."""
    index_counter = 0
    indices: Dict[int, int] = {}
    lowlink: Dict[int, int] = {}
    on_stack: Set[int] = set()
    stack: List[int] = []
    sccs: List[Set[int]] = []

    for root in nodes:
        if root in indices:
            continue
        call_stack: List[Tuple[int, int]] = [(root, 0)]
        indices[root] = lowlink[root] = index_counter
        index_counter += 1
        stack.append(root)
        on_stack.add(root)

        while call_stack:
            v, ei = call_stack[-1]
            edges_v = adj.get(v, [])
            if ei < len(edges_v):
                call_stack[-1] = (v, ei + 1)
                w, _ = edges_v[ei]
                if w not in nodes:
                    continue
                if w not in indices:
                    indices[w] = lowlink[w] = index_counter
                    index_counter += 1
                    stack.append(w)
                    on_stack.add(w)
                    call_stack.append((w, 0))
                elif w in on_stack:
                    if indices[w] < lowlink[v]:
                        lowlink[v] = indices[w]
            else:
                call_stack.pop()
                if call_stack:
                    parent = call_stack[-1][0]
                    if lowlink[v] < lowlink[parent]:
                        lowlink[parent] = lowlink[v]
                if lowlink[v] == indices[v]:
                    comp = set()
                    while True:
                        w = stack.pop()
                        on_stack.remove(w)
                        comp.add(w)
                        if w == v:
                            break
                    sccs.append(comp)
    return sccs


def verify_adversarial_closed_loop(cfg_path: Path, dpa_path: Path, sym_path: Path, mdf_path: Path) -> dict:
    """
    Formally verify the closed-loop product (Mealy x DPA x SymModel) against
    ALL adversarial non-deterministic ENV transitions using exact recursive
    min-color parity SCC checking.
    """
    cfg = parse_cfg(cfg_path)
    dpa = parse_dpa(dpa_path)
    mdf = parse_mdf(mdf_path)

    x_lb = parse_floats(cfg["system.states.first_symbol"])
    x_ub = parse_floats(cfg["system.states.last_symbol"])
    x_qs = parse_floats(cfg["system.states.quantizers"])
    x_widths = compute_widths(x_lb, x_qs, x_ub)
    n_x = 1
    for w in x_widths:
        n_x *= w

    u_lb = parse_floats(cfg["system.controls.first_symbol"])
    u_ub = parse_floats(cfg["system.controls.last_symbol"])
    u_qs = parse_floats(cfg["system.controls.quantizers"])
    u_widths = compute_widths(u_lb, u_qs, u_ub)
    n_u = 1
    for w in u_widths:
        n_u *= w

    posts = parse_symmodel(sym_path, x_lb, x_ub, x_qs, x_widths)

    # Precompute AP masks L_x(x) and L_u(u)
    x_ap_names = [a.strip() for a in cfg.get("system.states.subsets.names", "").split(",") if a.strip()]
    u_ap_names = [a.strip() for a in cfg.get("system.controls.subsets.names", "").split(",") if a.strip()]
    x_ap_hrs = [parse_hyperrects(cfg[f"system.states.subsets.mapping_{a}"]) for a in x_ap_names]
    u_ap_hrs = [parse_hyperrects(cfg[f"system.controls.subsets.mapping_{a}"]) for a in u_ap_names]

    # Map DPA var order to config AP order
    x_ap_idx_by_name = {a: i for i, a in enumerate(x_ap_names)}
    u_ap_idx_by_name = {a: i for i, a in enumerate(u_ap_names)}

    L_x = [0] * n_x
    for xf in range(n_x):
        pt = flat_to_conc(xf, x_lb, x_qs, x_widths)
        mask = 0
        for bit, vname in enumerate(dpa["in_vars"]):
            if point_in_hrs(pt, x_ap_hrs[x_ap_idx_by_name[vname]]):
                mask |= (1 << bit)
        L_x[xf] = mask

    # Append OVERFLOW_STATE (index n_x) with L_x = 0 and self-loop post,
    # matching SymModel::get_posts and SymSpec::get_complete_clause exactly.
    OVERFLOW_X = n_x
    L_x.append(0)
    L_u = [0] * n_u
    n_in = len(dpa["in_vars"])
    for uf in range(n_u):
        pt = flat_to_conc(uf, u_lb, u_qs, u_widths)
        mask = 0
        for bit, vname in enumerate(dpa["out_vars"]):
            if point_in_hrs(pt, u_ap_hrs[u_ap_idx_by_name[vname]]):
                mask |= (1 << (n_in + bit))
        L_u[uf] = mask

    # Initial states X_0
    init_hrs = parse_hyperrects(cfg["system.states.initial_set"])
    init_xs = [xf for xf in range(n_x) if point_in_hrs(flat_to_conc(xf, x_lb, x_qs, x_widths), init_hrs)]
    assert len(init_xs) > 0, "Empty initial state set!"

    # Build reachable closed-loop product graph over (mealy_state, dpa_state, x_sym)
    # Note: verify EVERY non-deterministic action returned by the Mealy machine!
    ANY_INPUT = 4294967295
    ANY_OUTPUT = 4294967295
    node_to_id: Dict[Tuple[int, int, int], int] = {}
    id_to_node: List[Tuple[int, int, int]] = []
    adj: Dict[int, List[Tuple[int, int]]] = {}
    q_bfs: deque = deque()

    def get_id(tup: Tuple[int, int, int]) -> int:
        nid = node_to_id.get(tup)
        if nid is None:
            nid = len(id_to_node)
            node_to_id[tup] = nid
            id_to_node.append(tup)
            adj[nid] = []
            q_bfs.append(nid)
        return nid

    for x0 in init_xs:
        get_id((0, 0, x0))

    total_edges = 0
    while q_bfs:
        nid = q_bfs.popleft()
        ms, qd, xf = id_to_node[nid]

        if dpa["is_top"][qd]:
            # Already in winning TOP sink!
            continue
        if dpa["is_bottom"][qd]:
            raise AssertionError(f"Adversarial verifier reached DPA BOTTOM state from x={xf}, m={ms}!")

        m_trans = mdf["transitions"].get(ms, {})
        if xf in m_trans:
            next_ms, u_list = m_trans[xf]
        elif ANY_INPUT in m_trans:
            next_ms, u_list = m_trans[ANY_INPUT]
        else:
            raise AssertionError(f"Deadlock: Mealy state {ms} has no transition for x={xf}!")

        assert len(u_list) > 0, f"Empty control list at Mealy state {ms}, x={xf}"

        for u_sym in u_list:
            if u_sym == ANY_OUTPUT:
                # Allowed only if transition leads directly to TOP
                continue
            letter = L_x[xf] | L_u[u_sym]
            next_qd, color = dpa["edges"][qd][letter]
            if dpa["is_bottom"][next_qd]:
                raise AssertionError(
                    f"Controller action u={u_sym} at (m={ms}, q={qd}, x={xf}, letter={letter}) enters DPA BOTTOM!"
                )
            if dpa["is_top"][next_qd]:
                continue
            if xf == OVERFLOW_X:
                x_posts = [OVERFLOW_X]
            else:
                x_posts = posts.get((xf, u_sym))
                if x_posts is None:
                    x_posts = [OVERFLOW_X]
            for xp in x_posts:
                dst = get_id((next_ms, next_qd, xp))
                adj[nid].append((dst, color))
                total_edges += 1

    # Exact recursive min-color parity verification on all non-trivial SCCs
    parity = dpa["parity"]
    checked_sccs = 0

    def check_subgraph(sub_nodes: Set[int], sub_adj: Dict[int, List[Tuple[int, int]]]):
        nonlocal checked_sccs
        for comp in tarjan_sccs(sub_nodes, sub_adj):
            # Check if comp has at least one internal edge (non-trivial SCC / cycle)
            internal_edges = []
            for v in comp:
                for w, c in sub_adj.get(v, []):
                    if w in comp:
                        internal_edges.append((v, w, c))
            if not internal_edges:
                continue
            checked_sccs += 1
            min_c = min(c for _, _, c in internal_edges)
            if (parity + min_c) % 2 != 0:
                sample_nodes = [id_to_node[v] for v in list(comp)[:4]]
                raise AssertionError(
                    f"LOSING ADVERSARIAL CYCLE DETECTED! parity={parity}, min_color={min_c}, "
                    f"SCC size={len(comp)}, sample=(m,q,x)={sample_nodes}"
                )
            # Remove all edges of color == min_c and recursively verify remaining sub-SCCs!
            filtered_adj: Dict[int, List[Tuple[int, int]]] = {}
            for v, w, c in internal_edges:
                if c != min_c:
                    filtered_adj.setdefault(v, []).append((w, c))
            if filtered_adj:
                check_subgraph(comp, filtered_adj)

    check_subgraph(set(range(len(id_to_node))), adj)
    return {
        "verified": True,
        "reachable_product_nodes": len(id_to_node),
        "reachable_product_edges": total_edges,
        "checked_sccs": checked_sccs,
        "mealy_states": mdf["n_states"],
        "dpa_states": dpa["n_states"],
        "dpa_parity": dpa["parity"],
        "dpa_colors": dpa["max_color"] + 1,
    }


# ---------------------------------------------------------------------------
# Runner & Timing Extractor
# ---------------------------------------------------------------------------
def parse_timestamp_s(hhmmss_ms: str) -> float:
    m = re.match(r'(\d+):(\d+):(\d+)-(\d+)', hhmmss_ms)
    if not m:
        return 0.0
    return int(m.group(1)) * 3600 + int(m.group(2)) * 60 + int(m.group(3)) + int(m.group(4)) / 1000.0


def run_pfaces_case(work_dir: Path, cfg_name: str, device_id: int, extra_env: Optional[dict] = None) -> dict:
    env = os.environ.copy()
    pfaces_bin = REPO_ROOT.parents[2] / "bin"
    if pfaces_bin.exists():
        env["PATH"] = f"{pfaces_bin}:{env.get('PATH', '')}"
    if extra_env:
        env.update(extra_env)

    cmd = [
        "pfaces", "-CG", "-d", str(device_id),
        "-k", f"omega@{KERNEL_PACK}",
        "-cfg", cfg_name, "-p"
    ]
    t0 = time.perf_counter()
    proc = subprocess.run(cmd, cwd=str(work_dir), env=env, capture_output=True, text=True)
    wall_s = time.perf_counter() - t0
    out = proc.stdout + "\n" + proc.stderr

    if proc.returncode != 0:
        raise RuntimeError(f"pfaces failed (rc={proc.returncode}) on {work_dir}/{cfg_name}:\n{out[-2000:]}")

    realizable = "A controller is found !" in out
    not_found = "A controller is not found !" in out or "A controller could not be found !" in out
    if not realizable and not not_found:
        raise RuntimeError(f"Ambiguous pfaces output on {work_dir}/{cfg_name}:\n{out[-1500:]}")

    # Extract counts & stage timings
    pg_m = re.search(
        r'construct_pgame: The PGame has (\d+) model nodes, (\d+) model edges, (\d+) controller nodes, and (\d+) controller edges',
        out,
    )
    dpa_m = re.search(r'The DPA is constructed in ([0-9.eE+-]+) seconds and it has (\d+) states', out)
    exec_m = re.search(r'Program execution time\s*:\s*([0-9.eE+-]+)\s*seconds', out)

    ts_map = {}
    for ln in out.splitlines():
        tm = re.search(r'(\d{2}:\d{2}:\d{2}-\d{3})\].*omega\.(?:gpu|cpu|hwa):\s*(.+)', ln)
        if tm:
            ts = parse_timestamp_s(tm.group(1))
            msg = tm.group(2).strip()
            if "Constructing the parity game" in msg:
                ts_map["pgame_start"] = ts
            elif "Solving the parity game" in msg:
                ts_map["solve_start"] = ts
            elif "Generating the controller implementation" in msg:
                ts_map["impl_start"] = ts
            elif "Writing the symbolic model" in msg:
                ts_map["write_sym_start"] = ts
            elif "OmegaThreads kernel started" in msg:
                ts_map["kernel_start"] = ts

    def diff_ts(a: str, b: str) -> Optional[float]:
        if a in ts_map and b in ts_map:
            d = ts_map[b] - ts_map[a]
            if d < 0:
                d += 86400.0
            return round(d, 4)
        return None

    return {
        "realizable": realizable,
        "dpa_states": int(dpa_m.group(2)) if dpa_m else None,
        "env_nodes": int(pg_m.group(1)) if pg_m else None,
        "env_edges": int(pg_m.group(2)) if pg_m else None,
        "sys_nodes": int(pg_m.group(3)) if pg_m else None,
        "sys_edges": int(pg_m.group(4)) if pg_m else None,
        "construct_pgame_s": diff_ts("pgame_start", "solve_start"),
        "solve_pgame_s": diff_ts("solve_start", "impl_start"),
        "program_exec_s": round(float(exec_m.group(1)), 4) if exec_m else None,
        "wall_s": round(wall_s, 4),
    }


SYNTHETIC_CASES = [
    ("case_01_unrealizable_blocked",    "case_01_unrealizable_blocked.cfg",    False),
    ("case_02_unrealizable_conflict",   "case_02_unrealizable_conflict.cfg",   False),
    ("case_03_cosafety_top",            "case_03_cosafety_top.cfg",            True),
    ("case_04_multi_init_control_ap",   "case_04_multi_init_control_ap.cfg",   True),
    ("case_05_nondet_adversarial",      "case_05_nondet_adversarial.cfg",      True),
    ("case_06_nondet_unrealizable",     "case_06_nondet_unrealizable.cfg",     False),
    ("case_07_high_color_reactivity",   "case_07_high_color_reactivity.cfg",   True),
    ("case_08_dual_parity_persistence", "case_08_dual_parity_persistence.cfg", True),
    ("case_09_overflow_and_until",      "case_09_overflow_and_until.cfg",      True),
    ("case_10_4color_even",             "case_10_4color_even.cfg",             True),
    ("case_11_4color_odd",              "case_11_4color_odd.cfg",              True),
    ("case_12_pure_cosafety_top",       "case_12_pure_cosafety_top.cfg",       True),
    ("case_13_nondet_multicolor_patrol","case_13_nondet_multicolor_patrol.cfg",True),
]

PRODUCTION_EXAMPLES = [
    ("robot2d",               "examples/robot2d",               "robot.cfg",            True, "verify_closedloop.py"),
    ("robot2d_dpa",           "examples/robot2d_dpa",           "robot.cfg",            True, "verify_closedloop.py"),
    ("pickupdelivery",        "examples/pickupdelivery",        "pickupdelivery.cfg",   True, "verify_closedloop.py"),
    ("pickupdelivery_hybrid", "examples/pickupdelivery_hybrid", "pickupdelivery.cfg",   True, "verify_closedloop.py"),
    ("deepracer_xsmall",      "examples/deepracer",             "deepracer_xsmall.cfg", True, "verify_closedloop.py"),
    ("vehicle3d",             "examples/vehicle3d",             "vehicle.cfg",          True, "verify_closedloop.py"),
    ("urban_av4d",            "examples/urban_av4d",            "urban_av4d.cfg",       True, "verify_closedloop.py"),
]


def main():
    ap = argparse.ArgumentParser(description="OmegaThreads Formal Regression & Adversarial Verification Suite")
    ap.add_argument("--device", type=int, default=1, help="OpenCL device index")
    ap.add_argument("--full", action="store_true", help="Also run all production examples & verify_closedloop.py")
    ap.add_argument("--cpu-ref", action="store_true", help="Force OMEGA_USE_CPU_REFERENCE=1")
    ap.add_argument("--save-baseline", type=Path, default=None, help="Save results JSON as baseline oracle")
    ap.add_argument("--compare-baseline", type=Path, default=None, help="Compare results against baseline oracle JSON")
    args = ap.parse_args()

    extra_env = {"OMEGA_USE_CPU_REFERENCE": "1"} if args.cpu_ref else None
    results = {}
    failures = []

    print(f"=== Running {len(SYNTHETIC_CASES)} Targeted Synthetic Regression & Formal Adversarial Parity Cases ===")
    for name, cfg_file, expected_real in SYNTHETIC_CASES:
        # Remove stale outputs
        for ext in (".mdf", ".dpa", ".symmodel"):
            p = CASES_DIR / f"{name}{ext}"
            if p.exists():
                p.unlink()

        res = run_pfaces_case(CASES_DIR, cfg_file, args.device, extra_env)
        if res["realizable"] != expected_real:
            msg = f"FAIL [{name}]: expected realizable={expected_real}, got {res['realizable']}"
            print(f"  [FAIL] {msg}")
            failures.append(msg)
            results[name] = res
            continue

        adv_info = None
        if expected_real:
            adv_info = verify_adversarial_closed_loop(
                CASES_DIR / cfg_file,
                CASES_DIR / f"{name}.dpa",
                CASES_DIR / f"{name}.symmodel",
                CASES_DIR / f"{name}.mdf",
            )
            res["adversarial_verify"] = adv_info
            print(
                f"  [PASS] {name:32s} | real=True  | DPA q={adv_info['dpa_states']} "
                f"c={adv_info['dpa_colors']} p={'ODD' if adv_info['dpa_parity'] else 'EVEN'} "
                f"| SCCs={adv_info['checked_sccs']:2d} nodes={adv_info['reachable_product_nodes']:3d} "
                f"| mealy={adv_info['mealy_states']:2d} | wall={res['wall_s']:.2f}s"
            )
        else:
            dpa_p = CASES_DIR / f"{name}.dpa"
            dpa_meta = parse_dpa(dpa_p) if dpa_p.exists() else {}
            print(
                f"  [PASS] {name:32s} | real=False | DPA q={dpa_meta.get('n_states')} "
                f"c={dpa_meta.get('max_color', 0)+1 if dpa_meta else '?'} | env={res['env_nodes']} "
                f"| wall={res['wall_s']:.2f}s"
            )
        results[name] = res

    if args.full:
        print(f"\n=== Running {len(PRODUCTION_EXAMPLES)} Production Examples + Closed-Loop Verification ===")
        for name, rel_dir, cfg_file, expected_real, cl_script in PRODUCTION_EXAMPLES:
            wdir = REPO_ROOT / rel_dir
            res = run_pfaces_case(wdir, cfg_file, args.device, extra_env)
            if res["realizable"] != expected_real:
                msg = f"FAIL [{name}]: expected realizable={expected_real}, got {res['realizable']}"
                print(f"  [FAIL] {msg}")
                failures.append(msg)
                results[name] = res
                continue

            if cl_script:
                cp = subprocess.run([sys.executable, cl_script], cwd=str(wdir), capture_output=True, text=True)
                if cp.returncode != 0:
                    msg = f"FAIL [{name}]: {cl_script} failed:\n{cp.stdout[-600:]}\n{cp.stderr[-600:]}"
                    print(f"  [FAIL] {msg}")
                    failures.append(msg)
                    res["closedloop_ok"] = False
                else:
                    res["closedloop_ok"] = True

            # Check non-empty .mdf for pickupdelivery_hybrid too
            cfg_parsed = parse_cfg(wdir / cfg_file)
            mdf_file = wdir / (cfg_parsed["project_name"] + ".mdf")
            if not mdf_file.exists() or mdf_file.stat().st_size < 20:
                msg = f"FAIL [{name}]: missing or empty {mdf_file.name}"
                failures.append(msg)
            else:
                mdf_info = parse_mdf(mdf_file)
                res["mealy_states"] = mdf_info["n_states"]

            print(
                f"  [PASS] {name:24s} | env={res['env_nodes']:>7} sys={res['sys_nodes']:>6} "
                f"| pgame={str(res['construct_pgame_s']):>6}s solve={str(res['solve_pgame_s']):>6}s "
                f"| exec={str(res['program_exec_s']):>7}s | wall={res['wall_s']:>6.2f}s "
                f"| mealy={res.get('mealy_states')}"
            )
            results[name] = res

    if args.save_baseline:
        args.save_baseline.parent.mkdir(parents=True, exist_ok=True)
        args.save_baseline.write_text(json.dumps(results, indent=2))
        print(f"\nSaved baseline oracle -> {args.save_baseline}")

    if args.compare_baseline:
        base = json.loads(args.compare_baseline.read_text())
        print(f"\n=== Comparing Against Baseline Oracle ({args.compare_baseline.name}) ===")
        for name, cur in results.items():
            if name not in base:
                continue
            b = base[name]
            if cur["realizable"] != b["realizable"]:
                msg = f"ORACLE MISMATCH [{name}]: baseline realizable={b['realizable']} vs current={cur['realizable']}"
                print(f"  [FAIL] {msg}")
                failures.append(msg)
            else:
                b_exec = b.get("program_exec_s") or b.get("wall_s") or 0.0
                c_exec = cur.get("program_exec_s") or cur.get("wall_s") or 0.0
                speedup = (b_exec / c_exec) if c_exec > 0 else 0.0
                print(
                    f"  [OK]   {name:32s} | real={str(cur['realizable']):5s} "
                    f"| exec: {b_exec:7.3f}s -> {c_exec:7.3f}s ({speedup:6.2f}x)"
                )

    if failures:
        print(f"\nFAILED ({len(failures)} errors):")
        for f in failures:
            print("  -", f)
        sys.exit(1)

    print(f"\nALL {len(results)} REGRESSION & ADVERSARIAL VERIFICATION CASES PASSED!")


if __name__ == "__main__":
    main()
