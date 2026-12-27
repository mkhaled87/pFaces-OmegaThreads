# 4D Urban Autonomous Shuttle with Adversarial Crosswalk (`urban_av4d`)

A flagship benchmark demonstrating the full capabilities of `pFaces-OmegaThreads`:
- **4D Continuous Nonlinear Dynamics + Two-Player Adversarial Nondeterminism**: 4-wheel-steering bidirectional urban shuttle $(p_x, p_y, \theta)$ with RK4 growth-bound abstraction and bounded tire-slip disturbance, coupled with a 1D adversarial crossing pedestrian $s_{\text{ped}} \in [0.0, 3.0]\,\text{m}$ whose velocity is chosen adversarially by the Environment player ($|v_{\text{ped}}(t)| \le 1.0\,\text{m/s}$).
- **17 Active Atomic Propositions ($2^{17} = 131{,}072$ alphabet letters)**: 13 state APs + 4 control APs compiled in **`~5.4 ms`** by `omega_ltl` into a **17-state, 3-color (`EVEN`, `max_color=2`)** symbolic DPA represented as a compact **4,849-node / 48-leaf GPU decision tree** (460× compression over an explicit $17 \times 2^{17}$ table).
- **True Multi-Color $\omega$-Regular Reactivity Beyond Büchi**: Combines a **GR(1) / Streett fairness implication** (`GF(pedclear) -> ...`), **Weak-Until (`W`) strict transit ordering** with express return, **unconditional hard safety**, and **zone-dependent speed/steering/rollover traffic laws**.
- **Pure-`pFaces` OpenCL GPU Synthesis**: Constructs and solves a **6.10M-node / 96.9M-edge** parity game (`5.81M` model nodes, `90.52M` model edges, `293K` controller nodes) in **`~2.3 s` GPU execution (`~9.9 s` total wall time)**, producing a **36,018-state** formally guaranteed Mealy machine controller (`urban_av4d.mdf`).

## Dynamical Model (`urban_av4d.cl`)

State $x = (p_x, p_y, \theta, s_{\text{ped}}) \in [0, 5] \times [0, 4] \times [-2, 2] \times [0, 3]$ ($42{,}483$ symbolic cells), control $u = (v, \delta) \in [-1.6, 1.6] \times [-0.9, 0.9]$ ($35$ discrete actions), sampling period $\Delta t = 0.4\,\text{s}$, effective 4-wheel-steering wheelbase $L = 0.55\,\text{m}$:

$$\beta = \arctan\!\left(\tfrac{1}{2}\tan\delta\right), \quad \dot{p}_x = v\frac{\cos(\beta+\theta)}{\cos\beta} + w_x, \quad \dot{p}_y = v\frac{\sin(\beta+\theta)}{\cos\beta} + w_y, \quad \dot{\theta} = \frac{v}{L}\tan\delta, \quad \dot{s}_{\text{ped}} = v_{\text{ped}}(t)$$

with speed-proportional tire-slip disturbances $|w_x|, |w_y| \le 0.03|v|$ and adversarial pedestrian velocity $|v_{\text{ped}}(t)| \le 1.0\,\text{m/s}$.

## LTL Specification (17 APs, 3 Parity Colors)

1. **Unconditional Hard Safety & Rollover Envelope**:
   $$\mathbf{G}\bigl(\text{inbounds} \land \neg\text{canal} \land \neg\text{construction} \land \neg(\text{crosswalk} \land \text{pedinroad}) \land \text{safeturn}\bigr)$$
   *(Including `G(inbounds)` prevents classic GR(1) assumption-falsification via domain overflow.)*
2. **Zone-Dependent Traffic & Actuator Laws**:
   $$\mathbf{G}(\text{schoolzone} \to (\text{slowspeed} \land \text{gentlesteer})) \land \mathbf{G}(\text{workzone} \to \text{slowspeed}) \land \mathbf{G}((\text{yieldzone} \land \text{pedinroad}) \to (\text{slowspeed} \land \text{gentlesteer}))$$
3. **Strict Route Ordering with Express Return (Weak Until `W`)**:
   $$\mathbf{G}((\text{schoolstop} \land \text{stopped}) \to (\neg(\text{station2} \land \text{stopped}) \mathbin{\mathbf{W}} (\text{station1} \land \text{stopped})))$$
   $$\mathbf{G}((\text{station2} \land \text{stopped}) \to (\neg(\text{station1} \land \text{stopped}) \mathbin{\mathbf{W}} (\text{schoolstop} \land \text{stopped})))$$
   *(Uses Weak Until `W` rather than strong `U` so the ordering holds unconditionally without contradicting safety when the pedestrian permanently blocks the crosswalk.)*
4. **GR(1) / Streett Fairness Reactivity** (provably non-Büchi, requires 3 parity colors):
   $$\mathbf{GF}(\text{pedclear}) \to \bigl(\mathbf{GF}(\text{schoolstop} \land \text{stopped}) \land \mathbf{GF}(\text{station1} \land \text{stopped}) \land \mathbf{GF}(\text{station2} \land \text{stopped}) \land \mathbf{GF}(\text{depot})\bigr)$$

## Running Synthesis & Adversarial Closed-Loop Verification

```bash
# 1. Synthesize the 4D Mealy controller on OpenCL GPU
./solve.sh
# or: pfaces -CG -d 1 -k omega@../../kernel-pack -cfg urban_av4d.cfg -p

# 2. Verify continuous RK4 closed-loop behavior across 4 adversarial scenarios
python3 verify_closedloop.py
```

`verify_closedloop.py` tests the **exact same synthesized Mealy controller** under:
- **Scenario A**: Periodic crossing pedestrian (verifies $\ge 2$ full strictly ordered loops `SCH -> ST1 -> ST2 -> SCH` with express return and full stops).
- **Scenario B**: Adversarial dart-out & loitering timing attack (pedestrian rushes into crosswalk whenever shuttle approaches `yieldzone`; verifies safe yield holds and 0 crosswalk overlap).
- **Scenario C**: Permanently blocking adversary (`G(pedinroad)`, fairness violated; verifies 0 crosswalk entries and unconditional safety).
- **Scenario D**: 5-seed Monte Carlo continuous RK4 simulation with bounded tire-slip disturbances and random fair pedestrian walks.

![4D Urban Autonomous Shuttle Closed-Loop Verification](closedloop_trajectory.png)
