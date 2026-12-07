#pragma once
#include <memory>
#include <opencv2/core.hpp>
namespace parallaxrt {
cv::Size videoSuperResolutionTarget(cv::Size source);
class VideoSuperResolution {
 struct Impl;std::unique_ptr<Impl> impl_;bool enabled_=false;
public:
 VideoSuperResolution();~VideoSuperResolution();
 cv::Mat enhance(const cv::Mat& bgr,int tier,cv::Size target);
 bool ready()const;
};
}
