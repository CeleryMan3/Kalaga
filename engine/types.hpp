// Basic math and time. Everything in the engine uses one monotonic clock in microseconds.
#pragma once
#include <chrono>
#include <cmath>
#include <cstdint>

namespace mp {

struct Vec3 {
    float x = 0, y = 0, z = 0;
    Vec3 operator+(Vec3 o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(Vec3 o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
    float length2() const { return x * x + y * y + z * z; }
    float length() const { return std::sqrt(length2()); }
    bool finite() const { return std::isfinite(x) && std::isfinite(y) && std::isfinite(z); }
};

inline uint64_t now_us() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

inline float wrap_angle(float a) {
    const float pi = 3.14159265358979f;
    if (!std::isfinite(a)) return 0.0f; // a broken angle is no direction (and a loop below would never end)
    if (a > 8 * pi || a < -8 * pi) a = static_cast<float>(std::remainder(static_cast<double>(a), 2.0 * 3.14159265358979323846));
    while (a > pi) a -= 2 * pi;
    while (a < -pi) a += 2 * pi;
    return a;
}

// World limits the wire format can carry (see messages.hpp).
constexpr float kWorldXY = 80000.0f; // metres, +/-
constexpr float kWorldZ = 650.0f;    // metres, +/-

} // namespace mp
