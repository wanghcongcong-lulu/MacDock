#pragma once

// Native adaptation of bilalgursen/liquid-glass, engine.ts and controls/Switch.tsx.
// Copyright (c) 2026 Bilal Abdullah Gürşen. MIT, see THIRD_PARTY_NOTICES.md.
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace LiquidGlass::optics {

inline float Unit(float v) { return std::clamp(v, 0.0f, 1.0f); }
inline float Smooth(float a, float b, float v) {
    const float t = Unit((v - a) / (b - a));
    return t * t * (3.0f - 2.0f * t);
}

// Analytic damped oscillator. Presentation only: the actual control commits immediately.
// Evaluate from elapsed time instead of accumulating timer intervals on busy frames.
inline float Travel(float seconds, float omega = 15.0f, float zeta = 0.7f) {
    if (!(seconds > 0.0f)) return 0.0f;
    if (seconds >= 0.46f) return 1.0f;
    const float t = seconds * omega;
    if (zeta >= 0.9995f) return 1.0f - (1.0f + t) * std::exp(-t);
    const float wd = std::sqrt(1.0f - zeta * zeta);
    return 1.0f - std::exp(-zeta * t) * (std::cos(wd * t) + zeta / wd * std::sin(wd * t));
}

struct Transition {
    int id = -1;
    uint64_t start = 0;
    float from = 0, to = 0;
    bool Running(uint64_t now) const { return id >= 0 && now >= start && now - start < 460; }
    float At(uint64_t now) const {
        if (!Running(now)) return to;
        return from + (to - from) * Travel(static_cast<float>(now - start) * 0.001f);
    }
    void Begin(int key, float origin, float destination, uint64_t now) {
        from = id == key && Running(now) ? At(now) : origin;
        to = destination;
        id = key;
        start = now;
    }
};

struct Sample {
    float depth;  // signed distance from the edge, positive inside
    float x, y;   // outward unit normal
};

inline Sample RoundBox(float x, float y, float hx, float hy, float radius) {
    const float qx = std::fabs(x) - hx + radius, qy = std::fabs(y) - hy + radius;
    const float dx = std::max(0.0f, qx), dy = std::max(0.0f, qy);
    const float d = std::sqrt(dx * dx + dy * dy);
    const float nx = d > 0 ? dx / d : (qx >= qy ? 1.0f : 0.0f);
    const float ny = d > 0 ? dy / d : (qx >= qy ? 0.0f : 1.0f);
    return {radius - d - std::min(std::max(qx, qy), 0.0f), std::copysign(nx, x), std::copysign(ny, y)};
}

inline float Height(float t) {
    const float u = std::pow(Unit(t), 1.0f / 1.4f);
    return std::sqrt(u * (2.0f - u));
}
inline float Bend(float depthFraction) {
    const float x = Unit(depthFraction);
    return 1.0f - std::sqrt((2.0f - x) * x);
}
struct Pixel {
    float r = 0, g = 0, b = 0, a = 0;
    void Over(float red, float green, float blue, float alpha) {
        const float u = Unit(alpha);
        r += (red - r) * u;
        g += (green - g) * u;
        b += (blue - b) * u;
        a += (1.0f - a) * u;
    }
    uint32_t Pack(float coverage) const {
        auto byte = [coverage](float c) { return static_cast<uint32_t>(Unit(c * coverage) * 255.0f + 0.5f); };
        return (byte(a) << 24) | (byte(r) << 16) | (byte(g) << 8) | byte(b);
    }
};

// Compute the curved bevel once per atlas. Match the source height field, directional
// inner shadows, Fresnel exponent, narrow rim and opposing caustic. No desktop readback.
inline uint32_t RimPixel(Sample p, float bevel, float line, bool dark) {
    const float d = p.depth, t = Unit(d / bevel);
    if (d < -0.5f || d > bevel + line) return 0;
    const float grad = (Height(t + 0.015f) - Height(t)) / 0.015f;
    const float normalZ = 1.0f / std::sqrt(1.0f + 1.96f * grad * grad);
    const float fresnel = std::pow(1.0f - normalZ, 6.0f);
    const float up = std::max(-p.y, 0.0f), left = std::max(-p.x, 0.0f);
    const float down = std::max(p.y, 0.0f), right = std::max(p.x, 0.0f);
    const float face = -0.64f * p.x - 0.768f * p.y;
    const float gloss = face * face * (face > 0 ? 1.0f : 0.73f);
    // Keep darkening and specular light on one contour. A second displaced
    // highlight reads as an inset border on compact macOS-style controls.
    const float edge = 1.0f - Smooth(0.15f * line, 1.48f * line, d);
    const float diffuse = 1.0f - Smooth(0.0f, 1.0f, t);
    const float shade = diffuse * (0.38f + 0.42f * left + 0.55f * down + 0.22f * right);
    Pixel px;
    px.Over(0.02f, 0.05f, 0.11f, shade * (dark ? 0.12f : 0.10f) + edge * (dark ? 0.19f : 0.24f));
    px.Over(0.53f, 0.84f, 1.0f, 0.11f * Bend(t) * (left + down * 0.65f));
    px.Over(1.0f, 0.95f, 0.86f, 0.045f * diffuse * (right + up));
    px.Over(0.99f, 1.0f, 1.0f, edge * (0.25f + 0.79f * gloss) + fresnel * 0.43f
                                 + diffuse * (0.053f * up + 0.046f * gloss));
    return px.Pack(Unit(d + 0.5f));
}

}  // namespace LiquidGlass::optics
