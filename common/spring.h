#pragma once

#include <algorithm>
#include <cmath>

// A damped spring toward target, for every animated value.
struct Spring {
    float x = 0, v = 0, target = 0;

    bool active(float eps_x = 0.0005f, float eps_v = 0.005f) const {
        return std::abs(target - x) > eps_x || std::abs(v) > eps_v;
    }
    // Advances the spring; returns true if it was active (moved this step).
    bool step(float dt, float stiffness, float damping, float eps_x = 0.0005f, float eps_v = 0.005f) {
        if (!active(eps_x, eps_v)) {
            x = target;
            v = 0;
            return false;
        }
        // Small fixed substeps keep the integration stable at any frame time.
        for (float left = dt; left > 0; left -= 1.f / 240) {
            float h = std::min(left, 1.f / 240);
            v += ((target - x) * stiffness - v * damping) * h;
            x += v * h;
        }
        if (!active(eps_x, eps_v)) {
            x = target;
            v = 0;
        }
        return true;
    }
    void snap(float value) { x = target = value, v = 0; }
};
