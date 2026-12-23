#pragma once

#include <cmath>

// Oculus tracking space: right-handed, +X right, +Y up, -Z forward.
// Every helper below assumes that basis and nothing else.

namespace le {

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct Quat {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 1.0f;
};

inline Vec3 operator+(Vec3 a, Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
inline Vec3 operator-(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
inline Vec3 operator*(Vec3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
inline Vec3& operator+=(Vec3& a, Vec3 b) { a = a + b; return a; }
inline Vec3& operator-=(Vec3& a, Vec3 b) { a = a - b; return a; }

inline float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float length(Vec3 a) { return std::sqrt(dot(a, a)); }

inline Vec3 cross(Vec3 a, Vec3 b)
{
    return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
}

inline Vec3 normalize(Vec3 a)
{
    const float l = length(a);
    if (l < 1e-6f) {
        return { 0.0f, 0.0f, -1.0f };
    }
    return a * (1.0f / l);
}

// Drops the vertical component. Falls back to the raw vector when looking
// straight up or down so W still does something useful at the poles.
inline Vec3 flatten(Vec3 a)
{
    Vec3 flat{ a.x, 0.0f, a.z };
    if (length(flat) < 1e-4f) {
        return { a.x, 0.0f, a.z == 0.0f ? -1.0f : a.z };
    }
    return normalize(flat);
}

inline Quat qmul(Quat a, Quat b)
{
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

inline Quat qnormalize(Quat q)
{
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-6f) {
        return Quat{};
    }
    const float inv = 1.0f / n;
    return { q.x * inv, q.y * inv, q.z * inv, q.w * inv };
}

inline Vec3 qrotate(Quat q, Vec3 v)
{
    const Vec3 u{ q.x, q.y, q.z };
    const Vec3 t = cross(u, v) * 2.0f;
    return v + t * q.w + cross(u, t);
}

inline Quat qaxis(Vec3 axis, float radians)
{
    const Vec3  a = normalize(axis);
    const float half = radians * 0.5f;
    const float s = std::sin(half);
    return { a.x * s, a.y * s, a.z * s, std::cos(half) };
}

inline Quat qyaw(float radians)   { return qaxis({ 0.0f, 1.0f, 0.0f }, radians); }
inline Quat qpitch(float radians) { return qaxis({ 1.0f, 0.0f, 0.0f }, radians); }

inline Vec3 qforward(Quat q) { return qrotate(q, { 0.0f, 0.0f, -1.0f }); }
inline Vec3 qright(Quat q)   { return qrotate(q, { 1.0f, 0.0f, 0.0f }); }
inline Vec3 qup(Quat q)      { return qrotate(q, { 0.0f, 1.0f, 0.0f }); }

// A pose read straight out of the runtime is trusted only if the quaternion is
// plausibly unit length. A zeroed slot must never steer the camera.
inline bool quatPlausible(Quat q)
{
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return std::fabs(n - 1.0f) < 0.05f;
}

}
