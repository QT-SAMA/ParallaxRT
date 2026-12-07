#pragma once
#include <algorithm>
#include <cmath>
#include <opencv2/core.hpp>
namespace parallaxrt {
// A bounded, patch-aligned canvas. Preserve the original image with padding;
// choosing a tier limits the long edge, never the final video resolution.
inline cv::Size depthInputGeometry(cv::Size source,int longEdge){
    if(source.width<=0||source.height<=0)return {longEdge,longEdge};
    longEdge=longEdge==308?308:longEdge==392?392:518;
    const auto aligned=[&](double v){return std::clamp(int(std::lround(v/14.))*14,84,longEdge);};
    if(source.width>=source.height)return {longEdge,aligned(double(longEdge)*source.height/source.width)};
    return {aligned(double(longEdge)*source.width/source.height),longEdge};
}
}
