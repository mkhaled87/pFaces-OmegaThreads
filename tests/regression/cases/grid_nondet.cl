/*
 * Non-deterministic 2D slippery grid dynamics for adversarial regression testing.
 * Controls: 0=left, 1=up, 2=right, 3=down, 4=stay
 * On the slippery band (1.8 <= x <= 3.2 and y <= 2.2), horizontal motion
 * produces a non-deterministic post box spanning [ny - 1.0, ny] (downward slip
 * risk toward y=0 obstacles!), forcing universal ENV quantification.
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

    // Slippery band in lower half: horizontal move can slip down by 1 cell
    if ((act == 0 || act == 2) && x[0] >= (concrete_t)1.0 && x[0] <= (concrete_t)3.0 && x[1] <= (concrete_t)2.0) {
        post_x_lb[1] = ny - (concrete_t)1.0;
    }
}
