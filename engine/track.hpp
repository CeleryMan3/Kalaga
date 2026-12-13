// The path of one thing as its samples tell it, kept for a while, and where it was at a moment
// between two of them. The replay of a player (replay.hpp) reads it. No clock, no I/O.
#pragma once
#include "predictor.hpp"

#include <deque>

namespace mp {

// Between two samples: the curve that leaves the first with its velocity and arrives at the
// second with its own. Where the two velocities do not fit the distance (a collision, a sample
// lost in between) that curve would swing out: then a straight line.
inline Vec3 between(const MotionSample& a, const MotionSample& b, float u) {
    const float dt = static_cast<float>(b.t_us - a.t_us) * 1e-6f;
    const Vec3 line = a.pos + (b.pos - a.pos) * u;
    if (dt <= 0.0f || dt > 1.0f) return line;
    const float u2 = u * u, u3 = u2 * u;
    const Vec3 curve = a.pos * (2 * u3 - 3 * u2 + 1) + a.vel * ((u3 - 2 * u2 + u) * dt) + b.pos * (3 * u2 - 2 * u3) + b.vel * ((u3 - u2) * dt);
    const float most = 0.5f * (b.pos - a.pos).length() + 0.1f;
    return (curve - line).length2() > most * most ? line : curve;
}
inline float heading_between(float a, float b, float u) { return wrap_angle(a + wrap_angle(b - a) * u); }

template <class Extra>
class Track {
public:
    struct Point { MotionSample s; Extra extra; };
    void clear() { points_.clear(); }
    bool empty() const { return points_.empty(); }
    size_t size() const { return points_.size(); }
    const Point& front() const { return points_.front(); }
    const Point& back() const { return points_.back(); }
    // Samples come in the order of their time; an older one than the last is not taken.
    bool push(const MotionSample& s, const Extra& extra) {
        if (!points_.empty() && s.t_us <= points_.back().s.t_us) return false;
        points_.push_back({s, extra});
        return true;
    }
    // Forgets what is older than `t_us`, but keeps the point that is in force then.
    void trim(uint64_t t_us, size_t most) {
        while (points_.size() > 1 && (points_[1].s.t_us <= t_us || points_.size() > most)) points_.pop_front();
    }
    // The place, velocity and heading at `t_us`, with the flags and the extra of the point in
    // force (the last one at or before it). `ahead`: there is a point after it. False before the first.
    bool at(uint64_t t_us, MotionSample& out, const Extra** extra, bool* ahead) const {
        size_t lo = 0, hi = points_.size(); // the first point after t_us
        while (lo < hi) { const size_t mid = (lo + hi) / 2; if (points_[mid].s.t_us <= t_us) lo = mid + 1; else hi = mid; }
        if (lo == 0) return false;
        const Point& a = points_[lo - 1];
        out = a.s;
        if (extra) *extra = &a.extra;
        const bool more = lo < points_.size();
        if (ahead) *ahead = more;
        if (!more) { // the last there is: if nothing came after it for a while, it does not go on
            if (t_us - a.s.t_us > 300'000) out.vel = {};
            return true;
        }
        const MotionSample& b = points_[lo].s;
        if (b.flags & 2 /* kFlagTeleport */) return true; // it jumps there: until then it is where it was
        const float u = static_cast<float>(t_us - a.s.t_us) / static_cast<float>(b.t_us - a.s.t_us);
        out.pos = between(a.s, b, u);
        out.vel = a.s.vel + (b.vel - a.s.vel) * u;
        out.heading = heading_between(a.s.heading, b.heading, u);
        return true;
    }

private:
    std::deque<Point> points_;
};

} // namespace mp
