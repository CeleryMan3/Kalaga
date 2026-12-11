// Motion prediction shared by the client, the benchmark and (later) the server's validation.
// Pure functions: no clock, no I/O.
#pragma once
#include "types.hpp"

#include <algorithm>

namespace mp {

struct MotionSample {
    Vec3 pos, vel, acc; // acc and yaw_rate are estimated from two samples, zero if unknown
    float heading = 0;
    float yaw_rate = 0;
    uint64_t t_us = 0; // sample time, server clock
    uint8_t flags = 0;
};

enum class Model { None, Velocity, Accel, Auto };

// Fills acc and yaw_rate of `cur` from the sample before it. Left at zero when the
// two samples are too close or too far apart to say anything.
inline void estimate_derivatives(const MotionSample& prev, MotionSample& cur) {
    cur.acc = {};
    cur.yaw_rate = 0;
    if (cur.t_us <= prev.t_us) return;
    float dt = static_cast<float>(cur.t_us - prev.t_us) * 1e-6f;
    if (dt < 0.005f || dt > 0.3f) return;
    Vec3 a = (cur.vel - prev.vel) * (1.0f / dt);
    float len = a.length();
    const float max_acc = 15.0f;
    if (len > max_acc) a = a * (max_acc / len);
    cur.acc = a;
    cur.yaw_rate = std::clamp(wrap_angle(cur.heading - prev.heading) / dt, -3.0f, 3.0f);
}

// Where the entity is at server time `t_us`, extrapolating at most `max_horizon_s`.
inline Vec3 predict(const MotionSample& s, uint64_t t_us, Model model, float max_horizon_s) {
    if (model == Model::None || t_us <= s.t_us) return s.pos;
    float t = std::min(static_cast<float>(t_us - s.t_us) * 1e-6f, max_horizon_s);
    float speed = std::sqrt(s.vel.x * s.vel.x + s.vel.y * s.vel.y);
    if (model == Model::Auto && speed > 3.0f && std::fabs(s.yaw_rate) > 0.05f) {
        // Constant turn rate and speed: the path of a turning car is an arc, not a line.
        float h0 = std::atan2(s.vel.y, s.vel.x);
        float w = s.yaw_rate;
        float h1 = h0 + w * t;
        float r = speed / w;
        return {s.pos.x + r * (std::sin(h1) - std::sin(h0)), s.pos.y - r * (std::cos(h1) - std::cos(h0)), s.pos.z + s.vel.z * t};
    }
    Vec3 p = s.pos + s.vel * t;
    if (model == Model::Accel || model == Model::Auto) p = p + s.acc * (0.5f * t * t);
    return p;
}

// Which way the entity faces at `t_us`: the last heading carried on by its turn rate.
inline float predict_heading(const MotionSample& s, uint64_t t_us, Model model, float max_horizon_s) {
    if (model != Model::Auto || t_us <= s.t_us) return s.heading;
    float t = std::min(static_cast<float>(t_us - s.t_us) * 1e-6f, max_horizon_s);
    return wrap_angle(s.heading + s.yaw_rate * t);
}

} // namespace mp
