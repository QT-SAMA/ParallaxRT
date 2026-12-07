#pragma once
#include <algorithm>
#include <cstdint>
#include <opencv2/core.hpp>
#include <vector>
#include <cstring>
#include "core/dibr_renderer.h"
namespace parallaxrt {
// Stream times are 100 ns units. Use a rational grid, not repeated 83333 additions.
inline int64_t shutterTickAtOrAfter(int64_t time) {
    time=std::max<int64_t>(0,time);
    return (time/10000000)*120+((time%10000000)*120+9999999)/10000000;
}
inline int64_t shutterTime(int64_t tick) {
    return (tick/120)*10000000+(tick%120)*10000000/120;
}
inline cv::Mat shutterEye(const cv::Mat& pair,int mode,int eye) {
    if(pair.empty() || eye<0 || eye>1) return {};
    const cv::Rect r=mode==4 ? cv::Rect(0,eye*(pair.rows/2),pair.cols,pair.rows/2) :
        cv::Rect(eye*(pair.cols/2),0,pair.cols/2,pair.rows);
    return r.width>0&&r.height>0 ? pair(r) : cv::Mat{};
}

// One instance per source pair: repeated eye presentations reuse converted bytes.
struct ShutterSurfaceCache {
    std::vector<unsigned char> bytes;
    int width=0,height=0,surfaceHeight=0;
    size_t stride=0;
    bool rgb24=false,topDown=false;
    unsigned conversions=0;
    bool ready=false;
    void beginSource(){ready=false;}
    void copy(const cv::Mat& eye,unsigned char* destination,int w,int h,size_t rowStride,
              int storageHeight,bool isRgb24,bool isTopDown){
        if(!ready || bytes.empty() || width!=w || height!=h || stride!=rowStride ||
           surfaceHeight!=storageHeight || rgb24!=isRgb24 || topDown!=isTopDown){
            width=w;height=h;stride=rowStride;surfaceHeight=storageHeight;rgb24=isRgb24;topDown=isTopDown;
            bytes.resize(stride*surfaceHeight);
            writeStereoOutput(eye,bytes.data(),width,height,stride,rgb24,topDown);
            ++conversions;ready=true;
        }
        std::memcpy(destination,bytes.data(),bytes.size());
    }
};
}
