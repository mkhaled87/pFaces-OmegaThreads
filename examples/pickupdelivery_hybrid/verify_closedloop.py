#!/usr/bin/env python3
"""
Automated Headless Closed-Loop Verification for Hybrid Pickup-Delivery Drone
(pFaces-OmegaThreads / examples/pickupdelivery_hybrid)

Specification:
  G(!obstacles) & GF(pickup1) & GF(pickup2) &
  G(pickup1 -> ((!pickup2 & !delivery2) U delivery1)) &
  G(pickup2 -> ((!pickup1 & !delivery1) U delivery2)) &
  G(!lowbattery) & GF(fullbattery)

Simulates the continuous RK4 unicycle + discrete battery dynamics from simulate.py
against the synthesized Mealy machine (pickupdelivery.mdf) and asserts every LTL clause.
"""

import math
import os
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
INTERFACE_DIR = os.path.abspath(os.path.join(SCRIPT_DIR, "../../interface/python"))
if INTERFACE_DIR not in sys.path:
    sys.path.insert(0, INTERFACE_DIR)

from ConfigReader import ConfigReader
from OmegaInterface import Controller, Quantizer, RungeKuttaSolver, str2hyperrects


def parse_float_list(str_val):
    return [float(item.strip()) for item in str_val.split(",") if item.strip()]


def is_in_hyperrects(point, hr_list):
    return any(hr.is_element(point) for hr in hr_list)


sampling_period = 0.1


def unicycle_ode(x, u):
    return [15.0 * u[0] * math.cos(u[1]), 15.0 * u[0] * math.sin(u[1])]


ode = RungeKuttaSolver(unicycle_ode, 5)


def system_post(x, u):
    xy_next = ode.RK4([x[0], x[1]], u, sampling_period)
    bat = x[2]
    is_charging = (6.0 <= x[0] <= 9.0) and (0.0 <= x[1] <= 3.0)
    if is_charging:
        bat = min(99.0, bat + 20.0)
    else:
        bat = max(0.0, bat - 1.0)
    return [xy_next[0], xy_next[1], bat]


def verify_closed_loop(cfg_path, mdf_path, max_steps=400, min_cycles=2):
    cfg = ConfigReader(cfg_path)
    controller = Controller(mdf_path)

    x_lb = parse_float_list(cfg.get_value_string("system.states.first_symbol"))
    x_ub = parse_float_list(cfg.get_value_string("system.states.last_symbol"))
    x_eta = parse_float_list(cfg.get_value_string("system.states.quantizers"))

    u_lb = parse_float_list(cfg.get_value_string("system.controls.first_symbol"))
    u_ub = parse_float_list(cfg.get_value_string("system.controls.last_symbol"))
    u_eta = parse_float_list(cfg.get_value_string("system.controls.quantizers"))

    qnt_x = Quantizer(x_lb, x_eta, x_ub)
    qnt_u = Quantizer(u_lb, u_eta, u_ub)

    p1_HRs   = str2hyperrects(cfg.get_value_string("system.states.subsets.mapping_pickup1"))
    p2_HRs   = str2hyperrects(cfg.get_value_string("system.states.subsets.mapping_pickup2"))
    d1_HRs   = str2hyperrects(cfg.get_value_string("system.states.subsets.mapping_delivery1"))
    d2_HRs   = str2hyperrects(cfg.get_value_string("system.states.subsets.mapping_delivery2"))
    obs_HRs  = str2hyperrects(cfg.get_value_string("system.states.subsets.mapping_obstacles"))
    low_HRs  = str2hyperrects(cfg.get_value_string("system.states.subsets.mapping_lowbattery"))
    full_HRs = str2hyperrects(cfg.get_value_string("system.states.subsets.mapping_fullbattery"))

    state = parse_float_list(cfg.get_value_string("simulation.initial_state"))
    controller.machine_state = 0

    carrying_p1 = False
    carrying_p2 = False
    p1_count = 0
    p2_count = 0
    d1_count = 0
    d2_count = 0
    full_count = 0
    min_bat = state[2]

    for step in range(max_steps):
        assert not is_in_hyperrects(state, obs_HRs), f"Step {step}: obstacle violation at {state}"
        assert not is_in_hyperrects(state, low_HRs), f"Step {step}: lowbattery violation at {state}"
        min_bat = min(min_bat, state[2])

        in_p1   = is_in_hyperrects(state, p1_HRs)
        in_p2   = is_in_hyperrects(state, p2_HRs)
        in_d1   = is_in_hyperrects(state, d1_HRs)
        in_d2   = is_in_hyperrects(state, d2_HRs)
        in_full = is_in_hyperrects(state, full_HRs)

        if in_full:
            full_count += 1
        if carrying_p1:
            if in_d1:
                carrying_p1 = False
                d1_count += 1
            else:
                assert not in_p2 and not in_d2, f"Step {step}: violated pickup1 Until delivery1 at {state}"
        if carrying_p2:
            if in_d2:
                carrying_p2 = False
                d2_count += 1
            else:
                assert not in_p1 and not in_d1, f"Step {step}: violated pickup2 Until delivery2 at {state}"
        if in_p1 and not carrying_p1:
            carrying_p1 = True
            p1_count += 1
        if in_p2 and not carrying_p2:
            carrying_p2 = True
            p2_count += 1

        x_sym = qnt_x.conc_to_flat(state)
        actions = controller.get_control_actions(x_sym)
        assert len(actions) > 0, f"Step {step}: no control action for state {state} (sym={x_sym})"
        u = qnt_u.flat_to_conc(actions[0])
        state = system_post(state, u)

    assert p1_count >= min_cycles and d1_count >= min_cycles, f"Insufficient P1->D1 cycles: p1={p1_count}, d1={d1_count}"
    assert p2_count >= min_cycles and d2_count >= min_cycles, f"Insufficient P2->D2 cycles: p2={p2_count}, d2={d2_count}"
    assert full_count >= min_cycles, f"Insufficient fullbattery recurrences: {full_count}"

    print(
        f"[PASS] pickupdelivery_hybrid closed-loop verified over {max_steps} steps: "
        f"P1->D1={d1_count}, P2->D2={d2_count}, fullbattery={full_count}, min_battery={min_bat:.1f}%, 0 violations"
    )


if __name__ == "__main__":
    cfg_p = os.path.join(SCRIPT_DIR, "pickupdelivery.cfg")
    mdf_p = os.path.join(SCRIPT_DIR, "pickupdelivery.mdf")
    verify_closed_loop(cfg_p, mdf_p)
