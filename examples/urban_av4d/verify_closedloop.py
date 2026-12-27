#!/usr/bin/env python3
"""
Automated Headless Closed-Loop Verification for 4D Urban Autonomous Shuttle
with Adversarial Crossing Pedestrian (pFaces-OmegaThreads)

Specification (17 Atomic Propositions = 2^17 = 131,072 alphabet letters):
  1) Hard Safety:      G(inbounds & !canal & !construction & !(crosswalk & pedinroad) & safeturn)
  2) Traffic Laws:     G(schoolzone -> (slowspeed & gentlesteer))
                     & G(workzone -> slowspeed)
                     & G((yieldzone & pedinroad) -> (slowspeed & gentlesteer))
  3) Strict Ordering:  G((schoolstop & stopped) -> (!(station2 & stopped) W (station1 & stopped)))
                     & G((station2 & stopped)   -> (!(station1 & stopped) W (schoolstop & stopped)))
  4) GR(1) Fairness:   (GF(pedclear) -> GF(schoolstop & stopped))
                     & (GF(pedclear) -> GF(station1 & stopped))
                     & (GF(pedclear) -> GF(station2 & stopped))
                     & (GF(pedclear) -> GF(depot))

Continuous Dynamics (4D nonlinear 4-wheel-steering bidirectional shuttle + adversarial pedestrian):
  beta        = atan(tan(delta) / 2)
  d(px)/dt    = v * cos(beta + theta) / cos(beta) + w_x,  |w_x| <= 0.03 |v|
  d(py)/dt    = v * sin(beta + theta) / cos(beta) + w_y,  |w_y| <= 0.03 |v|
  d(theta)/dt = (v / 0.55) * tan(delta)
  d(s_ped)/dt = v_ped(t),                                 |v_ped(t)| <= 1.0 m/s, s_ped in [0.0, 3.0]

Validates the SAME synthesized Mealy controller (urban_av4d.mdf) under:
  - Scenario A: Periodic crossing pedestrian (verifies >= 2 full ordered transit loops)
  - Scenario B: Adversarial dart-out & loitering pedestrian (timing attack on crosswalk approach)
  - Scenario C: Permanently blocking pedestrian (fairness violated -> proves unconditional safety)
  - Scenario D: Multi-seed randomized disturbance + random adversarial pedestrian walk

Generates publication-quality 4-panel verification plot: closedloop_trajectory.png
"""

import argparse
import math
import os
import random
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.patches as patches
from matplotlib.collections import LineCollection
import numpy as np

# Add interface/python to module search path
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
INTERFACE_DIR = os.path.abspath(os.path.join(SCRIPT_DIR, "../../interface/python"))
if INTERFACE_DIR not in sys.path:
    sys.path.insert(0, INTERFACE_DIR)

from ConfigReader import ConfigReader
from OmegaInterface import Controller, Quantizer, str2hyperrects


WHEELBASE = 0.55
SLIP_DIST_GAIN = 0.03
V_PED_MAX = 1.0
PED_MIN = 0.0
PED_MAX = 3.0


def parse_float_list(str_val):
    return [float(item.strip()) for item in str_val.split(",") if item.strip()]


def is_in_hrs(point, hr_list):
    for hr in hr_list:
        if hr.is_element(point):
            return True
    return False


def shuttle_ode(x, u, wx=0.0, wy=0.0):
    v = u[0]
    delta = u[1]
    theta = x[2]
    beta = math.atan(math.tan(delta) / 2.0)
    cos_beta = math.cos(beta)
    if abs(cos_beta) < 1e-6:
        cos_beta = 1e-6 if cos_beta >= 0 else -1e-6
    dx = v * math.cos(beta + theta) / cos_beta + wx
    dy = v * math.sin(beta + theta) / cos_beta + wy
    dtheta = (v / WHEELBASE) * math.tan(delta)
    return [dx, dy, dtheta]


def rk4_step_vehicle(x, u, dt=0.4, n_int=5, wx=0.0, wy=0.0):
    h = dt / n_int
    curr = [x[0], x[1], x[2]]
    for _ in range(n_int):
        k0 = shuttle_ode(curr, u, wx, wy)
        t1 = [curr[i] + 0.5 * h * k0[i] for i in range(3)]
        k1 = shuttle_ode(t1, u, wx, wy)
        t2 = [curr[i] + 0.5 * h * k1[i] for i in range(3)]
        k2 = shuttle_ode(t2, u, wx, wy)
        t3 = [curr[i] + h * k2[i] for i in range(3)]
        k3 = shuttle_ode(t3, u, wx, wy)
        for i in range(3):
            curr[i] += (h / 6.0) * (k0[i] + 2.0 * k1[i] + 2.0 * k2[i] + k3[i])
    return curr


def load_aps(cfg):
    state_names = [s.strip() for s in cfg.get_value_string("system.states.subsets.names").split(",") if s.strip()]
    ctrl_names = [s.strip() for s in cfg.get_value_string("system.controls.subsets.names").split(",") if s.strip()]
    state_aps = {n: str2hyperrects(cfg.get_value_string(f"system.states.subsets.mapping_{n}")) for n in state_names}
    ctrl_aps = {n: str2hyperrects(cfg.get_value_string(f"system.controls.subsets.mapping_{n}")) for n in ctrl_names}
    return state_aps, ctrl_aps


def eval_aps(x_sym_center, u_conc, state_aps, ctrl_aps):
    s = {k: is_in_hrs(x_sym_center, hrs) for k, hrs in state_aps.items()}
    c = {k: is_in_hrs(u_conc, hrs) for k, hrs in ctrl_aps.items()}
    return s, c


def run_scenario(
    name,
    controller,
    qnt_x,
    qnt_u,
    state_aps,
    ctrl_aps,
    x0,
    dt,
    max_steps,
    ped_policy,
    rng_seed=42,
    use_disturbance=True,
):
    """
    Simulate continuous 4D RK4 shuttle + pedestrian policy under Mealy controller.
    Checks EVERY safety, traffic-law, and strict Weak-Until ordering invariant at every step.
    """
    rng = random.Random(rng_seed)
    x = list(x0)
    controller.machine_state = 0

    # Weak-Until ordering monitors:
    #   need_st1_before_st2: set True upon (schoolstop & stopped), cleared upon (station1 & stopped)
    #   need_sch_before_st1: set True upon (station2 & stopped), cleared upon (schoolstop & stopped)
    need_st1_before_st2 = False
    need_sch_before_st1 = False

    traj_x = [list(x)]
    traj_u = []
    traj_aps = []
    events = []  # list of (step, label)

    boarding_seq = []  # sequence of distinct boarding events: 'SCH', 'ST1', 'ST2'
    depot_visits = 0
    yield_holds = 0
    crosswalk_steps = 0
    ped_in_road_steps = 0
    max_ped_when_in_crosswalk = -1.0

    # Scenario B dart-out internal state
    ped_state = {"mode": "idle", "loiter_left": 0, "cooldown": 0, "dir": 1.0}

    for step in range(max_steps):
        # Quantize concrete state to symbolic index & cell center
        sym_x = qnt_x.conc_to_flat(x)
        x_center = qnt_x.flat_to_conc(sym_x)
        mealy_q = controller.machine_state

        # Query synthesized Mealy controller
        u_list = controller.get_control_actions(sym_x)
        if not u_list:
            raise AssertionError(
                f"[{name}] Step {step}: No valid control action at mealy_q={mealy_q}, "
                f"sym_x={sym_x}, x={x}, x_center={x_center}"
            )
        sym_u = u_list[0]
        u = qnt_u.flat_to_conc(sym_u)

        s_ap, c_ap = eval_aps(x_center, u, state_aps, ctrl_aps)
        traj_u.append(list(u))
        traj_aps.append((s_ap, c_ap))

        # --- Assert ALL Unconditional Hard Safety Invariants ---
        if not s_ap["inbounds"]:
            raise AssertionError(f"[{name}] Step {step}: Out-of-bounds violation at x={x}")
        if s_ap["canal"]:
            raise AssertionError(f"[{name}] Step {step}: Canal collision at x={x}")
        if s_ap["construction"]:
            raise AssertionError(f"[{name}] Step {step}: Construction collision at x={x}")
        if s_ap["crosswalk"] and s_ap["pedinroad"]:
            raise AssertionError(
                f"[{name}] Step {step}: PEDESTRIAN COLLISION in crosswalk at x={x}, s_ped={x[3]:.2f}"
            )
        if not c_ap["safeturn"]:
            raise AssertionError(f"[{name}] Step {step}: Rollover safeturn violation u={u}")

        # --- Assert ALL Traffic & Actuator Laws ---
        if s_ap["schoolzone"] and not (c_ap["slowspeed"] and c_ap["gentlesteer"]):
            raise AssertionError(f"[{name}] Step {step}: School zone violation at x={x}, u={u}")
        if s_ap["workzone"] and not c_ap["slowspeed"]:
            raise AssertionError(f"[{name}] Step {step}: Work zone speed violation at x={x}, u={u}")
        if s_ap["yieldzone"] and s_ap["pedinroad"] and not (c_ap["slowspeed"] and c_ap["gentlesteer"]):
            raise AssertionError(f"[{name}] Step {step}: Yield zone law violation at x={x}, u={u}")

        # --- Assert Strict Weak-Until Route Ordering ---
        at_sch_stop = s_ap["schoolstop"] and c_ap["stopped"]
        at_st1_stop = s_ap["station1"] and c_ap["stopped"]
        at_st2_stop = s_ap["station2"] and c_ap["stopped"]

        if need_st1_before_st2 and at_st2_stop:
            raise AssertionError(
                f"[{name}] Step {step}: Ordering violation — boarded station2 before station1!"
            )
        if need_sch_before_st1 and at_st1_stop:
            raise AssertionError(
                f"[{name}] Step {step}: Ordering violation — re-boarded station1 before express return to schoolstop!"
            )

        if at_sch_stop:
            need_sch_before_st1 = False
            need_st1_before_st2 = True
            if not boarding_seq or boarding_seq[-1] != "SCH":
                boarding_seq.append("SCH")
                events.append((step, "SCH"))
        if at_st1_stop:
            need_st1_before_st2 = False
            if not boarding_seq or boarding_seq[-1] != "ST1":
                boarding_seq.append("ST1")
                events.append((step, "ST1"))
        if at_st2_stop:
            need_sch_before_st1 = True
            if not boarding_seq or boarding_seq[-1] != "ST2":
                boarding_seq.append("ST2")
                events.append((step, "ST2"))

        if s_ap["depot"]:
            depot_visits += 1
        if s_ap["crosswalk"]:
            crosswalk_steps += 1
            max_ped_when_in_crosswalk = max(max_ped_when_in_crosswalk, x[3])
        if s_ap["pedinroad"]:
            ped_in_road_steps += 1
        if s_ap["yieldzone"] and c_ap["stopped"] and x[3] >= 1.0:
            yield_holds += 1

        # --- Continuous 4D Physics Step (RK4 + bounded slip disturbance + adversarial pedestrian) ---
        if use_disturbance and abs(u[0]) > 1e-6:
            max_w = SLIP_DIST_GAIN * abs(u[0])
            wx = rng.uniform(-max_w, max_w)
            wy = rng.uniform(-max_w, max_w)
        else:
            wx, wy = 0.0, 0.0

        next_veh = rk4_step_vehicle(x, u, dt=dt, n_int=5, wx=wx, wy=wy)
        v_ped = ped_policy(step, x, u, s_ap, ped_state, rng)
        v_ped = max(-V_PED_MAX, min(V_PED_MAX, v_ped))
        next_sped = max(PED_MIN, min(PED_MAX, x[3] + v_ped * dt))

        x = [next_veh[0], next_veh[1], next_veh[2], next_sped]
        traj_x.append(list(x))

    # Count full ordered cycles SCH -> ST1 -> ST2 -> SCH
    full_cycles = 0
    for i in range(len(boarding_seq) - 3):
        if boarding_seq[i : i + 4] == ["SCH", "ST1", "ST2", "SCH"]:
            full_cycles += 1

    return {
        "name": name,
        "traj_x": np.array(traj_x),
        "traj_u": np.array(traj_u),
        "traj_aps": traj_aps,
        "events": events,
        "boarding_seq": boarding_seq,
        "full_cycles": full_cycles,
        "depot_visits": depot_visits,
        "yield_holds": yield_holds,
        "crosswalk_steps": crosswalk_steps,
        "ped_in_road_steps": ped_in_road_steps,
        "max_ped_when_in_crosswalk": max_ped_when_in_crosswalk,
    }


def ped_policy_periodic(step, x, u, s_ap, st, rng):
    """Scenario A: Realistic periodic crossing pedestrian walking back and forth."""
    # Cycle of 26 steps: wait clear (6 steps), walk into road (8 steps), dwell in road (4 steps), walk back (8 steps)
    phase = step % 26
    if phase < 6:
        return -1.0  # stay at ped_clear (0.0)
    elif phase < 14:
        return +0.95  # walk across to road (3.0)
    elif phase < 18:
        return +0.0  # loiter on road
    else:
        return -0.95  # walk back to sidewalk (0.0)


def ped_policy_adversarial_dartout(step, x, u, s_ap, st, rng):
    """
    Scenario B: Adversarial timing attack — whenever the shuttle enters yieldzone
    approaching the crosswalk (and cooldown expired), the pedestrian rushes into
    the road at max speed +1.0 m/s, loiters in the roadway for 7 steps, then clears.
    """
    if st["mode"] == "idle":
        if st["cooldown"] > 0:
            st["cooldown"] -= 1
            return -1.0
        if s_ap["yieldzone"] or (1.1 <= x[0] <= 3.7 and x[1] <= 1.6):
            st["mode"] = "rush_in"
            return +1.0
        return -1.0
    elif st["mode"] == "rush_in":
        if x[3] >= 2.85:
            st["mode"] = "loiter"
            st["loiter_left"] = 7
            return 0.0
        return +1.0
    elif st["mode"] == "loiter":
        st["loiter_left"] -= 1
        if st["loiter_left"] <= 0:
            st["mode"] = "retreat"
        return 0.0
    else:  # retreat
        if x[3] <= 0.05:
            st["mode"] = "idle"
            st["cooldown"] = 10  # allow shuttle crossing window, then attack again
            return 0.0
        return -1.0


def ped_policy_permanent_blocker(step, x, u, s_ap, st, rng):
    """Scenario C: Fairness-violating adversary — rushes into crosswalk and stays forever."""
    return +1.0


def ped_policy_random_fair(step, x, u, s_ap, st, rng):
    """Scenario D: Random adversarial walk with occasional returns to sidewalk."""
    if step % 30 < 8:
        return -1.0
    return rng.choice([-1.0, -0.5, 0.0, 0.5, 1.0])


def draw_urban_map(ax, title):
    """Draw the urban district layout cleanly on matplotlib axes."""
    ax.set_xlim(-0.15, 5.15)
    ax.set_ylim(-0.15, 4.15)
    ax.set_aspect("equal")
    ax.set_facecolor("#F4F6F8")
    ax.grid(True, linestyle=":", alpha=0.35, color="#90A4AE", zorder=0)

    # Regulated corridors (background)
    ax.add_patch(patches.Rectangle((0.0, 2.1), 1.90, 1.90, facecolor="#FFF9C4", edgecolor="#FBC02D",
                                   linewidth=1.3, linestyle="--", alpha=0.65, zorder=1))
    ax.text(0.95, 2.30, "SCHOOL ZONE\n(slow + gentle steer)", ha="center", va="center",
            fontsize=6.8, fontweight="bold", color="#7B5000", zorder=8,
            bbox=dict(boxstyle="round,pad=0.22", facecolor="#FFFDE7", edgecolor="#FBC02D", alpha=0.88))

    ax.add_patch(patches.Rectangle((3.35, 1.55), 1.65, 1.00, facecolor="#FFE0B2", edgecolor="#FB8C00",
                                   linewidth=1.3, linestyle="--", alpha=0.65, zorder=1))
    ax.text(4.32, 2.05, "WORK ZONE\n(slow speed)", ha="center", va="center",
            fontsize=6.8, fontweight="bold", color="#BF360C", zorder=8,
            bbox=dict(boxstyle="round,pad=0.22", facecolor="#FFF3E0", edgecolor="#FB8C00", alpha=0.88))

    # Yield zones
    for yx in [1.40, 2.90]:
        ax.add_patch(patches.Rectangle((yx, 0.0), 0.50, 1.55, facecolor="#E1F5FE", edgecolor="#0288D1",
                                       linewidth=1.0, linestyle=":", alpha=0.6, zorder=1))
    ax.text(1.65, 1.40, "YIELD", ha="center", va="center", fontsize=6.3, fontweight="bold", color="#01579B", zorder=4)
    ax.text(3.15, 1.40, "YIELD", ha="center", va="center", fontsize=6.3, fontweight="bold", color="#01579B", zorder=4)

    # Crosswalk with zebra stripes
    ax.add_patch(patches.Rectangle((1.90, 0.0), 1.00, 1.55, facecolor="#CFD8DC", edgecolor="#37474F",
                                   linewidth=1.3, alpha=0.85, zorder=1))
    for sy in np.linspace(0.12, 1.38, 6):
        ax.add_patch(patches.Rectangle((2.00, sy), 0.80, 0.11, facecolor="white", edgecolor="none", alpha=0.9, zorder=2))
    ax.text(2.40, 1.43, "CROSSWALK", ha="center", va="center", fontsize=6.6, fontweight="bold", color="#263238", zorder=4)

    # Transit stops
    stops = [
        ((0.0, 0.0, 1.4, 1.4), "#E8F5E9", "#2E7D32", "DEPOT\n(Start)", (0.70, 0.28)),
        ((0.0, 2.6, 1.4, 1.4), "#E3F2FD", "#1565C0", "SCHOOL STOP\n(Board: v=0)", (0.70, 3.72)),
        ((3.45, 0.0, 1.55, 1.4), "#E8F5E9", "#1B5E20", "STATION 1\n(Board / Express)", (4.22, 0.25)),
        ((3.45, 2.6, 1.55, 1.4), "#F3E5F5", "#6A1B9A", "STATION 2\n(Board: v=0)", (4.22, 3.72)),
    ]
    for (rx, ry, rw, rh), fc, ec, lbl, (tx, ty) in stops:
        ax.add_patch(patches.Rectangle((rx, ry), rw, rh, facecolor=fc, edgecolor=ec,
                                       linewidth=1.6, alpha=0.55, zorder=2))
        ax.text(tx, ty, lbl, ha="center", va="center", fontsize=7.0, fontweight="bold", color=ec, zorder=4)

    # Hard obstacles (canal + construction)
    ax.add_patch(patches.Rectangle((1.90, 1.55), 1.00, 2.45, facecolor="#546E7A", edgecolor="#263238",
                                   linewidth=1.8, hatch="///", alpha=0.88, zorder=3))
    ax.text(2.40, 2.85, "CANAL\nBARRIER", ha="center", va="center", fontsize=7.8,
            fontweight="bold", color="white", zorder=5,
            bbox=dict(boxstyle="round,pad=0.2", facecolor="#263238", edgecolor="none", alpha=0.8))

    ax.add_patch(patches.Rectangle((2.90, 1.70), 0.45, 0.60, facecolor="#D32F2F", edgecolor="#7F0000",
                                   linewidth=1.5, hatch="xxx", alpha=0.90, zorder=3))
    ax.text(3.12, 2.47, "ROADWORK", ha="center", va="center", fontsize=6.0, fontweight="bold", color="#B71C1C",
            zorder=8, bbox=dict(boxstyle="round,pad=0.15", facecolor="white", edgecolor="#D32F2F", alpha=0.88))

    ax.set_xlabel("$p_x$ [m]", fontsize=9)
    ax.set_ylabel("$p_y$ [m]", fontsize=9)
    ax.set_title(title, fontsize=10.5, fontweight="bold", pad=8)


def plot_trajectory_on_map(ax, res, color_map="viridis"):
    pts = res["traj_x"][:, :2]
    n = len(pts) - 1
    segs = np.stack([pts[:-1], pts[1:]], axis=1)
    lc = LineCollection(segs, cmap=color_map, norm=plt.Normalize(0, n), linewidth=2.0, alpha=0.88, zorder=6)
    lc.set_array(np.arange(n))
    ax.add_collection(lc)

    # Start marker
    ax.scatter([pts[0, 0]], [pts[0, 1]], s=90, c="#00C853", edgecolors="black", linewidths=1.3, zorder=9, label="Start")

    # Boarding stop stars (v = 0)
    ev_colors = {"SCH": "#1565C0", "ST1": "#2E7D32", "ST2": "#6A1B9A"}
    labeled = set()
    for step, lbl in res["events"]:
        px, py = pts[step, 0], pts[step, 1]
        leg = f"Board {lbl} (v=0)" if lbl not in labeled else None
        labeled.add(lbl)
        ax.scatter([px], [py], s=140, marker="*", c=ev_colors[lbl], edgecolors="black",
                   linewidths=0.8, zorder=10, label=leg)

    # Yield hold markers
    yield_pts = []
    for k, (s_ap, c_ap) in enumerate(res["traj_aps"]):
        if s_ap["yieldzone"] and c_ap["stopped"] and res["traj_x"][k, 3] >= 1.0:
            yield_pts.append(pts[k])
    if yield_pts:
        yp = np.array(yield_pts)
        ax.scatter(yp[:, 0], yp[:, 1], s=55, marker="s", c="#FF1744", edgecolors="black",
                   linewidths=0.7, zorder=9, label="Adversarial Yield Hold")

    # Heading arrows every 8 steps
    for k in range(0, n, 8):
        dx = 0.22 * math.cos(res["traj_x"][k, 2])
        dy = 0.22 * math.sin(res["traj_x"][k, 2])
        ax.arrow(pts[k, 0], pts[k, 1], dx, dy, head_width=0.07, head_length=0.07,
                 fc="#263238", ec="#263238", alpha=0.55, zorder=7)

    ax.legend(loc="lower center", bbox_to_anchor=(0.5, -0.24), ncol=3, fontsize=7.2, framealpha=0.9)


def generate_plot(res_a, res_b, dt, out_path):
    fig, axes = plt.subplots(2, 2, figsize=(15.5, 11.8))
    fig.suptitle(
        "pFaces-OmegaThreads: 4D Nonlinear Urban Shuttle with Adversarial Crosswalk\n"
        "17 APs ($2^{17} = 131{,}072$ letters) | 3-Color GR(1) Streett + Weak-Until Ordering | Pure OpenCL GPU Synthesis",
        fontsize=12.5, fontweight="bold", y=0.985,
    )

    # Panel 1: Scenario A (Periodic pedestrian — full ordered transit loops)
    draw_urban_map(axes[0, 0], f"Scenario A: Periodic Pedestrian ({res_a['full_cycles']} Ordered Loops, 0 Violations)")
    plot_trajectory_on_map(axes[0, 0], res_a, color_map="viridis")

    # Panel 2: Scenario B (Adversarial dart-out timing attack)
    draw_urban_map(
        axes[0, 1],
        f"Scenario B: Adversarial Dart-Out Attack ({res_b['yield_holds']} Yield Holds, 0 Collisions)",
    )
    plot_trajectory_on_map(axes[0, 1], res_b, color_map="plasma")

    # Panel 3: Spatiotemporal Crosswalk Exclusion Proof (Scenario B)
    ax3 = axes[1, 0]
    n_b = len(res_b["traj_u"])
    t_b = np.arange(n_b + 1) * dt
    s_ped = res_b["traj_x"][:, 3]

    ax3.axhspan(2.25, 3.15, color="#FFCDD2", alpha=0.55, label="Pedestrian IN ROAD (pedinroad >= 2.25 m)")
    ax3.axhspan(-0.1, 0.25, color="#C8E6C9", alpha=0.55, label="Pedestrian CLEAR (pedclear <= 0.25 m)")
    ax3.axhline(2.25, color="#C62828", linestyle="--", linewidth=1.1)

    # Shade time steps when vehicle occupies crosswalk
    cw_labeled = False
    for k, (s_ap, _) in enumerate(res_b["traj_aps"]):
        if s_ap["crosswalk"]:
            ax3.axvspan(k * dt, (k + 1) * dt, color="#1E88E5", alpha=0.30,
                        label="Shuttle IN CROSSWALK" if not cw_labeled else None)
            cw_labeled = True

    ax3.plot(t_b, s_ped, color="#B71C1C", linewidth=2.0, label="Adversarial Pedestrian $s_{ped}(t)$")
    ax3.set_xlim(0, t_b[-1])
    ax3.set_ylim(-0.1, 3.2)
    ax3.set_xlabel("Time $t$ [s]", fontsize=9)
    ax3.set_ylabel("Pedestrian Position $s_{ped}$ [m]", fontsize=9)
    ax3.set_title(
        f"Formal Crosswalk Safety Separation (Scenario B)\n"
        f"Max $s_{{ped}}$ during crosswalk traversal = {res_b['max_ped_when_in_crosswalk']:.2f} m < 2.25 m (0 Overlap)",
        fontsize=10.0, fontweight="bold",
    )
    ax3.grid(True, linestyle=":", alpha=0.45)
    ax3.legend(loc="upper right", fontsize=7.6, framealpha=0.92)

    # Panel 4: Control Signals & Traffic-Law Compliance (Scenario B, first 50s for crisp legibility)
    ax4 = axes[1, 1]
    t_u = np.arange(n_b) * dt
    t_max_p4 = min(50.0, t_u[-1])
    k_max_p4 = min(n_b, int(t_max_p4 / dt) + 1)
    v_cmd = res_b["traj_u"][:k_max_p4, 0]
    d_cmd = res_b["traj_u"][:k_max_p4, 1]
    t_p4 = t_u[:k_max_p4]

    # Shade school zone & work zone intervals
    sz_lbl = False
    wz_lbl = False
    for k in range(k_max_p4):
        s_ap, _ = res_b["traj_aps"][k]
        if s_ap["schoolzone"]:
            ax4.axvspan(k * dt, (k + 1) * dt, color="#FFF59D", alpha=0.45,
                        label="School Zone (|v|<=0.8, |d|<=0.6)" if not sz_lbl else None)
            sz_lbl = True
        elif s_ap["workzone"]:
            ax4.axvspan(k * dt, (k + 1) * dt, color="#FFCC80", alpha=0.40,
                        label="Work Zone (|v|<=0.8)" if not wz_lbl else None)
            wz_lbl = True

    ax4.step(t_p4, v_cmd, where="post", color="#1565C0", linewidth=1.8, label="Speed $v(t)$ [m/s]")
    ax4.step(t_p4, d_cmd, where="post", color="#6A1B9A", linewidth=1.4, linestyle="--", label="Steering $\\delta(t)$ [rad]")
    ax4.axhline(0.8, color="#F57F17", linestyle=":", linewidth=1.0, alpha=0.8)
    ax4.axhline(-0.8, color="#F57F17", linestyle=":", linewidth=1.0, alpha=0.8)

    # Annotate boarding events cleanly at top rail with vertical guide lines
    ev_colors = {"SCH": "#1565C0", "ST1": "#2E7D32", "ST2": "#6A1B9A"}
    for idx_ev, (step, lbl) in enumerate(res_b["events"]):
        te = step * dt
        if te > t_max_p4:
            break
        ax4.axvline(te, color=ev_colors[lbl], linestyle=":", linewidth=0.9, alpha=0.55)
        ax4.scatter([te], [0.0], s=80, marker="*", color=ev_colors[lbl], edgecolors="black", zorder=9)
        y_txt = 1.76 if (idx_ev % 2 == 0) else 1.54
        ax4.text(te, y_txt, lbl, fontsize=7.0, fontweight="bold", ha="center", va="center",
                 color=ev_colors[lbl],
                 bbox=dict(boxstyle="round,pad=0.14", facecolor="white", edgecolor=ev_colors[lbl], alpha=0.9))

    ax4.set_xlim(0, t_max_p4)
    ax4.set_ylim(-1.85, 2.02)
    ax4.set_xlabel("Time $t$ [s]", fontsize=9)
    ax4.set_ylabel("Control Action ($v$, $\\delta$)", fontsize=9)
    ax4.set_title("Control Commands, Boarding Stops & Zone Law Compliance (Scenario B, 0–50 s)", fontsize=10.0, fontweight="bold")
    ax4.grid(True, linestyle=":", alpha=0.45)
    ax4.legend(loc="lower right", ncol=2, fontsize=7.2, framealpha=0.92)

    plt.tight_layout(rect=[0, 0.02, 1, 0.93])
    plt.subplots_adjust(hspace=0.42)
    plt.savefig(out_path, dpi=160, bbox_inches="tight")
    plt.close(fig)


def main():
    parser = argparse.ArgumentParser(description="Verify 4D Urban Autonomous Shuttle closed-loop controller.")
    parser.add_argument("--cfg", default=os.path.join(SCRIPT_DIR, "urban_av4d.cfg"))
    parser.add_argument("--mdf", default=os.path.join(SCRIPT_DIR, "urban_av4d.mdf"))
    parser.add_argument("--steps", type=int, default=220)
    parser.add_argument("--plot", default=os.path.join(SCRIPT_DIR, "closedloop_trajectory.png"))
    args = parser.parse_args()

    print("=== Automated Closed-Loop Verification: 4D Urban Autonomous Shuttle (urban_av4d) ===")
    print(f"Config:     {args.cfg}")
    print(f"Controller: {args.mdf}")

    cfg = ConfigReader(args.cfg)
    controller = Controller(args.mdf)

    x_lb = parse_float_list(cfg.get_value_string("system.states.first_symbol"))
    x_ub = parse_float_list(cfg.get_value_string("system.states.last_symbol"))
    x_eta = parse_float_list(cfg.get_value_string("system.states.quantizers"))
    u_lb = parse_float_list(cfg.get_value_string("system.controls.first_symbol"))
    u_ub = parse_float_list(cfg.get_value_string("system.controls.last_symbol"))
    u_eta = parse_float_list(cfg.get_value_string("system.controls.quantizers"))
    dt = float(cfg.get_value_string("system.dynamics.step_time"))

    qnt_x = Quantizer(x_lb, x_eta, x_ub)
    qnt_u = Quantizer(u_lb, u_eta, u_ub)
    state_aps, ctrl_aps = load_aps(cfg)

    x0 = [0.75, 0.75, 0.0, 0.0]

    # Scenario A: Periodic pedestrian -> verify >= 2 full strictly ordered loops
    res_a = run_scenario(
        "Scenario A (Periodic Ped)", controller, qnt_x, qnt_u, state_aps, ctrl_aps,
        x0, dt, max_steps=args.steps, ped_policy=ped_policy_periodic, rng_seed=101,
    )
    print(
        f"  [PASS] {res_a['name']:30s} | cycles={res_a['full_cycles']} | "
        f"seq={' -> '.join(res_a['boarding_seq'][:10])} | "
        f"depot_visits={res_a['depot_visits']} | max_ped_in_cw={res_a['max_ped_when_in_crosswalk']:.2f}m"
    )
    assert res_a["full_cycles"] >= 2, f"Expected >= 2 full ordered cycles in Scenario A, got {res_a['full_cycles']} ({res_a['boarding_seq']})"
    assert res_a["depot_visits"] >= 2, "Expected multiple depot visits in Scenario A"

    # Scenario B: Adversarial dart-out & loitering attack -> verify safe yield + >= 1 full ordered loop
    res_b = run_scenario(
        "Scenario B (Adversarial Dart)", controller, qnt_x, qnt_u, state_aps, ctrl_aps,
        x0, dt, max_steps=args.steps, ped_policy=ped_policy_adversarial_dartout, rng_seed=202,
    )
    print(
        f"  [PASS] {res_b['name']:30s} | cycles={res_b['full_cycles']} | "
        f"yield_holds={res_b['yield_holds']} | ped_in_road={res_b['ped_in_road_steps']} steps | "
        f"seq={' -> '.join(res_b['boarding_seq'][:10])} | max_ped_in_cw={res_b['max_ped_when_in_crosswalk']:.2f}m"
    )
    assert res_b["full_cycles"] >= 1, f"Expected >= 1 full ordered cycle in Scenario B, got {res_b['full_cycles']} ({res_b['boarding_seq']})"
    assert res_b["ped_in_road_steps"] >= 20, "Adversarial pedestrian should actively occupy roadway"

    # Scenario C: Permanently blocking pedestrian -> verify unconditional safety forever
    res_c = run_scenario(
        "Scenario C (Permanent Block)", controller, qnt_x, qnt_u, state_aps, ctrl_aps,
        x0, dt, max_steps=120, ped_policy=ped_policy_permanent_blocker, rng_seed=303,
    )
    print(
        f"  [PASS] {res_c['name']:30s} | ped_in_road={res_c['ped_in_road_steps']}/120 steps | "
        f"crosswalk_steps={res_c['crosswalk_steps']} | 0 collisions (unconditional safety proven!)"
    )
    assert res_c["ped_in_road_steps"] >= 100, "Blocking pedestrian should stay in road"

    # Scenario D: Multi-seed randomized disturbance + random fair adversarial walk
    for seed in [11, 22, 33, 44, 55]:
        res_d = run_scenario(
            f"Scenario D (MC seed={seed})", controller, qnt_x, qnt_u, state_aps, ctrl_aps,
            x0, dt, max_steps=180, ped_policy=ped_policy_random_fair, rng_seed=seed,
        )
        assert res_d["full_cycles"] >= 1, f"Seed {seed}: expected >= 1 cycle, got {res_d['boarding_seq']}"
    print("  [PASS] Scenario D (5-seed Monte Carlo) | 5/5 trajectories completed ordered loops with 0 violations")

    generate_plot(res_a, res_b, dt, args.plot)
    print(f"Saved 4-panel verification figure: {args.plot}")
    print("[PASS] All 4D Urban Autonomous Shuttle LTL & adversarial safety specifications verified!")


if __name__ == "__main__":
    main()
