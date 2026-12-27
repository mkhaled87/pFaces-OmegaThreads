/*
 * Deterministic 2D grid robot dynamics for regression testing.
 * Controls: 0=left, 1=up, 2=right, 3=down, 4=stay (if u_ub >= 4)
 * Note: Intentionally does NOT clamp boundary moves so out-of-domain
 * OVERFLOW_STATE handling is explicitly exercised.
 */
void model_post(concrete_t* post_x_lb, concrete_t* post_x_ub, const concrete_t* x, const concrete_t* u) {
    concrete_t nx = x[0];
    concrete_t ny = x[1];
    int act = (int)(u[0] + (concrete_t)0.5);

    if (act == 0) {
        nx -= (concrete_t)1.0;
    } else if (act == 1) {
        ny += (concrete_t)1.0;
    } else if (act == 2) {
        nx += (concrete_t)1.0;
    } else if (act == 3) {
        ny -= (concrete_t)1.0;
    }

    post_x_lb[0] = nx;
    post_x_ub[0] = nx;
    post_x_lb[1] = ny;
    post_x_ub[1] = ny;
}
