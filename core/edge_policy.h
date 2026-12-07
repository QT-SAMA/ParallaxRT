#pragma once
#include <cmath>
namespace parallaxrt {
#ifdef __CUDACC__
#define PARALLAX_EDGE_HD __host__ __device__
#else
#define PARALLAX_EDGE_HD
#endif
PARALLAX_EDGE_HD inline float edgeRamp(float v, float low, float high) {
    float t = fminf(1.0f, fmaxf(0.0f, (v - low) / (high - low)));
    return t * t * (3.0f - 2.0f * t);
}
// Preserve small disparities while smoothly compressing very near foreground.
// The mapping is monotonic and has a continuous slope at the knee.
PARALLAX_EDGE_HD inline float comfortableDepthOffset(float offset, float disparity = 0.0f) {
    // Reduce the largest background shifts continuously at high stereo strength.
    const float strength = edgeRamp(disparity, 32.0f, 96.0f);
    if (offset < -0.12f) {
        const float excess = -offset - 0.12f;
        return -0.12f - excess / (1.0f + strength * excess / 0.20f);
    }
    if (offset <= 0.15f) return offset;
    const float excess = offset - 0.15f;
    return 0.15f + 0.15f * excess / (0.15f + excess);
}
#undef PARALLAX_EDGE_HD
}
