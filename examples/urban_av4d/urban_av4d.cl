/*-----------------------------------------------------------------------
 * File: urban_av4d.cl
 * Desc: 4D Continuous Nonlinear Urban Autonomous Shuttle + Adversarial
 *       Crossing Pedestrian Dynamics with Growth-Bound Over-Approximation.
 *
 * State vector x = (px, py, theta, s_ped):
 *   x[0] = px    : Longitudinal position in urban corridor [m]
 *   x[1] = py    : Lateral position in urban corridor [m]
 *   x[2] = theta : Vehicle heading angle [rad] (bidirectional shuttle)
 *   x[3] = s_ped : Adversarial pedestrian position along crosswalk axis [m]
 *                  (0.0 = far sidewalk/clear, >= 2.25 = physically in roadway)
 *
 * Control vector u = (v, delta):
 *   u[0] = v     : Bidirectional longitudinal velocity [m/s]
 *   u[1] = delta : Front-wheel steering angle [rad]
 *
 * Continuous ODE (integrated via 4th-order Runge-Kutta):
 *   beta       = atan(tan(delta) / 2)
 *   d(px)/dt   = v * cos(beta + theta) / cos(beta) + w_x
 *   d(py)/dt   = v * sin(beta + theta) / cos(beta) + w_y
 *   d(theta)/dt = v * tan(delta) + w_theta
 *   d(s_ped)/dt = v_ped,  with adversarial |v_ped(t)| <= V_PED_MAX
 *-----------------------------------------------------------------------*/

#define SAMPLING_PERIOD STEP_TIME

/* Bounded speed-proportional tire-slip / road disturbance (zero drift when parked at v=0) */
#define SLIP_DIST_GAIN  0.03f

/* Effective wheelbase of 4-wheel-steering bidirectional urban shuttle [m] */
#define WHEELBASE       0.55f

/* Adversarial pedestrian walking envelope along [PED_MIN, PED_MAX] */
#define V_PED_MAX  1.0f
#define PED_MIN    0.0f
#define PED_MAX    3.0f

/* Nominal continuous ODE */
void post_dynamics(concrete_t* xx, const concrete_t* x, const concrete_t* u);
void post_dynamics(concrete_t* xx, const concrete_t* x, const concrete_t* u) {
    const concrete_t beta = atan((float)(tan(u[1]) / 2.0f));
    const concrete_t cos_beta = cos((float)beta);
    xx[0] = u[0] * cos((float)(beta + x[2])) / cos_beta;
    xx[1] = u[0] * sin((float)(beta + x[2])) / cos_beta;
    xx[2] = (u[0] / (concrete_t)WHEELBASE) * tan((float)u[1]);
    xx[3] = 0.0f;
}

/* Growth-bound radius dynamics (Lipschitz Jacobian + tire-slip disturbance + adversarial pedestrian) */
void radius_dynamics(concrete_t* rr, const concrete_t* r, const concrete_t* u);
void radius_dynamics(concrete_t* rr, const concrete_t* r, const concrete_t* u) {
    const concrete_t tan_d = tan((float)u[1]);
    const concrete_t abs_v = fabs((float)u[0]);
    const concrete_t speed_gain = abs_v * sqrt((float)(tan_d * tan_d / 4.0f + 1.0f));
    const concrete_t slip_dist = SLIP_DIST_GAIN * abs_v;
    rr[0] = r[0] + (speed_gain * r[2] + slip_dist) * SAMPLING_PERIOD;
    rr[1] = r[1] + (speed_gain * r[2] + slip_dist) * SAMPLING_PERIOD;
    rr[2] = r[2];
    rr[3] = r[3] + V_PED_MAX * SAMPLING_PERIOD;
}

/* Include the 4th-order Runge-Kutta solver from pFaces */
#include "rk4ode.cl"

/* Compute sound over-approximated reachable hyperrectangle [post_x_lb, post_x_ub] */
void model_post(concrete_t* post_x_lb, concrete_t* post_x_ub, const concrete_t* x, const concrete_t* u) {
    concrete_t Q[ssDim] = {ssQnt};
    concrete_t xx[ssDim];
    concrete_t rr[ssDim];
    concrete_t r[ssDim];

    for (unsigned int i = 0; i < ssDim; i++) {
        r[i] = Q[i] / 2.0f;
    }

    rk4OdeSolver(xx, x, u, 'x');
    radius_dynamics(rr, r, u);

    /* Vehicle state (px, py, theta): half-open cell upper bound prevents zero-velocity spillover;
     * out-of-domain transitions are treated as overflow (forbidden by G(inbounds)). */
    for (unsigned int i = 0; i < 3; i++) {
        const concrete_t cell_eps = (concrete_t)1e-4f * Q[i];
        post_x_lb[i] = xx[i] - rr[i];
        post_x_ub[i] = xx[i] + rr[i] - cell_eps;
    }

    /* Adversarial pedestrian s_ped: bounded sidewalk-to-road corridor [PED_MIN, PED_MAX] */
    post_x_lb[3] = fmax((concrete_t)PED_MIN, xx[3] - rr[3]);
    post_x_ub[3] = fmin((concrete_t)PED_MAX, xx[3] + rr[3] - (concrete_t)1e-4f * Q[3]);
}
