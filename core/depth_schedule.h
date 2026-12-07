#pragma once
#include <algorithm>
#include <cmath>
namespace parallaxrt {
// Interval between inference starts, not an extra delay after inference.
// Slow models get a bounded rendering break instead of multiplying latency by 2–3.
inline double depthStartIntervalMs(double inferenceMs,double frameMs,int preset,
    double motion,double videoWorkMs,double playbackRatio) {
    frameMs=std::isfinite(frameMs)?std::clamp(frameMs,4.0,200.0):41.667;
    inferenceMs=std::isfinite(inferenceMs)?std::max(0.0,inferenceMs):frameMs;
    preset=std::clamp(preset,0,2);
    const double moving=std::clamp(motion/0.03,0.0,1.0);
    const double base[]={0.84,0.72,0.60};
    const double work=std::clamp(videoWorkMs/frameMs,0.0,1.5);
    const double late=std::clamp((playbackRatio-1.04)/0.30,0.0,1.0);
    const double utilization=std::clamp(base[preset]+0.10*moving-0.20*work-0.30*late,0.30,0.96);
    // Bound normal idle time, but allow a longer break when video is actually
    // falling behind, including models whose single inference exceeds a frame.
    const double maxPause=frameMs*(2+preset)+inferenceMs*late*1.5;
    const double pause=std::clamp(inferenceMs*(1.0/utilization-1.0),2.0,maxPause);
    return std::max(frameMs,inferenceMs+pause);
}
}
