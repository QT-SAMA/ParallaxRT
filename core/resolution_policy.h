#pragma once
#include <algorithm>
namespace parallaxrt {
// Internal levels: 4K, 1440p, 1080p, 720p. Downshift only; reset on a new source/preset.
class AutoResolution {
public:
    int level=0;
    void reset(int initial=0) { level=initial; elapsed_=0; frames_=0; slow_=0; }
    bool observe(double interval,double target) {
        if(interval<=0 || interval>0.5 || target<=0) { elapsed_=0; frames_=0; slow_=0; return false; }
        elapsed_+=interval; ++frames_;
        if(elapsed_<2.5) return false;
        const double fps=frames_/elapsed_;
        elapsed_=0; frames_=0;
        slow_=fps<target*0.96 ? slow_+1 : 0;
        if(slow_<2 || level>=3) return false;
        ++level; slow_=0; return true;
    }
private:
    double elapsed_=0; int frames_=0,slow_=0;
};
inline int processingPreset(int option,int autoLevel) {
    const int levels[]={4,1,2,3};
    if(option==0) return levels[std::clamp(autoLevel,0,3)];
    const int manual[]={0,0,4,1,2,3};
    return manual[std::clamp(option,1,5)];
}
inline void processingLimits(int preset,int& w,int& h) {
    w=preset==4?3840:preset==1?2560:preset==3?1280:1920;
    h=preset==4?2160:preset==1?1440:preset==3?720:1080;
}
}
