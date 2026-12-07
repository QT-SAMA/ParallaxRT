#pragma once

#include <utility>
#include <opencv2/core.hpp>

namespace parallaxrt {

enum class OutputMode {
    FullSbs,
    HalfSbs,
    Anaglyph,
    DepthMap,
    TopAndBottom,
    FullTopAndBottom
};

struct DibrParameters {
    float maxDisparity = 24.0f;
    float focusDepth = 0.5f;
    int inverseIterations = 1;
    bool enableTemporalSmoothing = true;
    float temporalAlpha = 0.85f;
    int occlusionFillOffsetPixels = 0; // Sample farther into the visible background, 0..12 px.
    bool backgroundFill2d = true; // Diagnostic A/B; enabled for normal rendering.
    bool swapEyes = false;
    // Per-depth-pixel history weight after motion/disocclusion rejection.
    cv::Mat temporalWeights;
    bool resetTemporal = false;
    bool depthUpdated = true;
    bool depthNormalized = false;
};

// Resets temporal smoothing state across video playback sessions.
void resetDibrTemporalState();

// Robustly maps a model's relative depth range to [0,1].
cv::Mat normalizeDepth(const cv::Mat& rawDepth);
cv::Mat renderDepthPreview(const cv::Mat& normalizedDepth, cv::Size size, bool antialias);

// Synthesizes the selected stereo format from a BGR frame and normalized depth.
cv::Mat renderStereo(const cv::Mat& bgrFrame,
                    const cv::Mat& normalizedDepth,
                    const DibrParameters& parameters,
                    OutputMode mode, int edgeSearchRadius = 2);

// Accepts the model's raw depth output and normalizes/upsamples it as part of rendering.
// CUDA builds execute normalization, temporal filtering and stereo reprojection on the GPU.
cv::Mat renderStereoFromRawDepth(const cv::Mat& bgrFrame,
                                const cv::Mat& rawDepth,
                                const DibrParameters& parameters,
                                OutputMode mode);

// Convert at working resolution, then resize directly into the pitched output surface.
void writeStereoOutput(const cv::Mat& frame,unsigned char* destination,int width,int height,
    size_t stride,bool rgb24,bool topDown);
// Render at a bounded working size; disparity stays expressed in source-frame pixels.
cv::Mat renderStereoBounded(const cv::Mat& frame,const cv::Mat& depth,
    const DibrParameters& parameters,OutputMode mode,int preset);
} // namespace parallaxrt
