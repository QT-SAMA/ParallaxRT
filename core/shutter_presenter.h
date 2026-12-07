#pragma once
#include <atomic>
#include <mutex>
#include <thread>
#include <opencv2/core.hpp>
namespace parallaxrt {
// Dedicated display path: image and optical marker share one swap-chain present.
class ShutterPresenter {
public:
 ~ShutterPresenter(){stop();}
 void submit(const cv::Mat& pair,int mode,int width,int height,int marker);
 bool available() const {return running_ && !dismissed_;}
 void active(bool value){active_=value;}
 void stop();
 void fixedEye(int eye){fixedEye_=eye;}
 void outputMonitor(void* monitor){if(outputMonitor_.load()!=monitor){stop();outputMonitor_=monitor;}}
 void followWindow(void* window){follow_=window;}
 void inputBounds(int x,int y,int w,int h){inputX_=x;inputY_=y;inputW_=w;inputH_=h;}
private:
 std::atomic<int> fixedEye_{-1};
 std::atomic<void*> outputMonitor_{nullptr};
 std::atomic<void*> follow_{nullptr};
 std::atomic<int> inputX_{0},inputY_{0},inputW_{0},inputH_{0};
 std::mutex mutex_;cv::Mat pending_;int mode_=2,width_=1,height_=1,marker_=48;
 std::thread thread_;std::atomic<bool> running_{false},active_{false},dismissed_{false};
 void loop();
};
}
