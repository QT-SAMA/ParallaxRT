#pragma once
#include <opencv2/core.hpp>
namespace parallaxrt {
class DepthEstimator;
cv::Mat inferVideoDepth(DepthEstimator&,const cv::Mat&,bool faceEnhancement);
// Current-frame RGB guides a narrow spatial depth refinement. No historical
// color/depth is introduced, and real high-contrast silhouettes stay separated.
cv::Mat refineDepthEdges(const cv::Mat& depth,const cv::Mat& bgr);
// Both eyes use this same guarded depth; changed regions lose stale disparity.
cv::Mat rejectChangedDepth(const cv::Mat& depth, const cv::Mat& sourceGuide,
    const cv::Mat& currentGuide, float focus, double ageMs);
class DepthMismatchGuard {
public:
    cv::Mat update(const cv::Mat& depth, const cv::Mat& sourceGuide,
        const cv::Mat& currentGuide, float focus, double ageMs);
    void reset() { strength_.release(); }
private:
    cv::Mat strength_;
};
class BackgroundDepthStabilizer {
public:
    cv::Mat update(const cv::Mat& rawDepth,const cv::Mat& guide,bool enabled,double elapsedMs=200.0);
    void reset() { previous_.release(); guide_.release(); rangeValid_=false; }
private:
    cv::Mat previous_,guide_;
    double rangeLo_=0,rangeHi_=1;bool rangeValid_=false;
};
}
