#include "core/depth_motion.h"
#include "core/face_depth_status.h"
#include "core/depth_estimator.h"
#include "core/model_manager.h"
#include <opencv2/objdetect.hpp>
#include <fstream>
#include <sstream>
#include "diagnostics/diagnostics.h"
#include <opencv2/imgproc.hpp>
#include <chrono>
#include <algorithm>
#include <vector>
#include <cmath>
#include <stdexcept>
namespace parallaxrt {
static void fillDepthBars(cv::Mat& depth,const cv::Mat& guide){
    if(guide.empty()||depth.empty())return;
    auto dark=[&](int y){cv::Scalar m,sd;cv::meanStdDev(guide.row(y),m,sd);return m[0]<8&&sd[0]<4;};
    int top=0,bottom=guide.rows;
    while(top<guide.rows/4&&dark(top))++top;
    while(bottom>guide.rows*3/4&&dark(bottom-1))--bottom;
    if(top>=4)depth.rowRange(0,std::min(depth.rows,(top*depth.rows+guide.rows-1)/guide.rows)).setTo(0.5f);
    if(guide.rows-bottom>=4)depth.rowRange(std::max(0,bottom*depth.rows/guide.rows),depth.rows).setTo(0.5f);
}
cv::Mat refineDepthEdges(const cv::Mat& depth,const cv::Mat& bgr) {
    if(depth.empty()) return {};
    if(depth.type()!=CV_32FC1 || bgr.empty() || bgr.type()!=CV_8UC3)
        throw std::invalid_argument("Depth edge refinement requires float depth and BGR image");
    if(depth.rows<3 || depth.cols<3) return depth.clone();
    cv::Mat guide,output=depth.clone();
    cv::resize(bgr,guide,depth.size(),0,0,bgr.cols>=depth.cols && bgr.rows>=depth.rows?cv::INTER_AREA:cv::INTER_LINEAR);
    cv::parallel_for_(cv::Range(1,depth.rows-1),[&](const cv::Range& rows) {
        for(int y=rows.start;y<rows.end;++y) for(int x=1;x<depth.cols-1;++x) {
            const float center=depth.at<float>(y,x);
            const float gradient=std::max({std::abs(center-depth.at<float>(y,x-1)),std::abs(center-depth.at<float>(y,x+1)),
                std::abs(center-depth.at<float>(y-1,x)),std::abs(center-depth.at<float>(y+1,x))});
            if(gradient<0.01f) continue;
            const auto rgb=guide.at<cv::Vec3b>(y,x);
            float sum=4*center,weight=4;
            for(int dy=-1;dy<=1;++dy) for(int dx=-1;dx<=1;++dx) if(dx || dy) {
                const auto neighbor=guide.at<cv::Vec3b>(y+dy,x+dx);
                float difference=0;
                for(int c=0;c<3;++c) {const float d=float(rgb[c])-neighbor[c];difference+=d*d;}
                const float color=std::max(0.0f,1.0f-difference/(3*36.0f*36.0f));
                const float w=color*color*(dx && dy?0.5f:1.0f);
                sum+=w*depth.at<float>(y+dy,x+dx);weight+=w;
            }
            output.at<float>(y,x)=center+0.65f*(sum/weight-center);
        }
    });
    cv::Mat gray;cv::cvtColor(bgr,gray,cv::COLOR_BGR2GRAY);fillDepthBars(output,gray);
    return output;
}
cv::Mat rejectChangedDepth(const cv::Mat& depth, const cv::Mat& sourceGuide,
    const cv::Mat& currentGuide, float focus, double /*ageMs*/) {
    if (depth.empty()) return {};
    if (sourceGuide.empty() || sourceGuide.size() != currentGuide.size())
        return cv::Mat(depth.size(), CV_32F, cv::Scalar(focus));
    cv::Mat difference, changed;
    cv::absdiff(sourceGuide, currentGuide, difference);
    // Ignore small codec noise; include the old and new sides of moving contours.
    difference.convertTo(changed, CV_32F, 1.0 / 12.0, -4.0 / 12.0);
    cv::max(changed, 0, changed); cv::min(changed, 1, changed);
    cv::dilate(changed, changed, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5,5)));
    cv::GaussianBlur(changed, changed, cv::Size(9,9), 1.5);
    cv::resize(changed, changed, depth.size(), 0, 0, cv::INTER_LINEAR);
    return depth.mul(1.0f - changed) + focus * changed;
}

cv::Mat DepthMismatchGuard::update(const cv::Mat& depth, const cv::Mat& sourceGuide,
    const cv::Mat& currentGuide, float focus, double ageMs) {
    if (depth.empty()) return {};
    if (currentGuide.empty()) return cv::Mat(depth.size(),CV_32F,cv::Scalar(focus));
    const cv::Mat unit(currentGuide.size(),CV_32F,cv::Scalar(1));
    cv::Mat target=1.0f-rejectChangedDepth(unit,sourceGuide,currentGuide,0.0f,ageMs);
    // Filter confidence, never historical RGB or moving depth silhouettes.
    // Partial protection preserves depth structure instead of painting flat islands.
    // Fresh depth needs less suppression. Age alone never affects unchanged pixels.
    target*=0.75f*float(std::clamp(ageMs/160.0,0.0,1.0));
    if (strength_.size()!=target.size()) strength_=cv::Mat::zeros(target.size(),CV_32F);
    for (int y=0;y<target.rows;++y) for(int x=0;x<target.cols;++x) {
        auto& old=strength_.at<float>(y,x);
        const float next=target.at<float>(y,x);
        old+=(next>old ? 0.25f : 0.08f)*(next-old);
    }
    cv::Mat strength; cv::resize(strength_,strength,depth.size(),0,0,cv::INTER_LINEAR);
    return depth.mul(1.0f-strength)+focus*strength;
}

cv::Mat BackgroundDepthStabilizer::update(const cv::Mat& raw,const cv::Mat& guide,bool enabled,double elapsedMs) {
    const float timeScale=float(std::clamp(elapsedMs,10.0,500.0)/200.0);
    const float historyBlend=1.0f-std::pow(0.80f,timeScale);
    cv::Mat current=raw.clone(); cv::patchNaNs(current,0);
    if(!enabled){
        reset();double lo=0,hi=0;cv::minMaxLoc(current,&lo,&hi);
        if(hi-lo>1e-6)current.convertTo(current,CV_32F,1/(hi-lo),-lo/(hi-lo));else current.setTo(0.5f);
        fillDepthBars(current,guide);return current;
    }
    // Only uniform rows connected to the image boundary are letterbox bars.
    // Interior dark clothes/shadows retain their predicted depth.
    cv::Mat validMask(current.size(),CV_8U,cv::Scalar(255));
    if(!guide.empty()){
        auto dark=[&](int y){cv::Scalar m,sd;cv::meanStdDev(guide.row(y),m,sd);return m[0]<8&&sd[0]<4;};
        int top=0,bottom=guide.rows;
        while(top<guide.rows/4&&dark(top))++top;
        while(bottom>guide.rows*3/4&&dark(bottom-1))--bottom;
        if(top>=2)validMask.rowRange(0,std::max(1,top*current.rows/guide.rows)).setTo(0);
        if(guide.rows-bottom>=2)validMask.rowRange(std::min(current.rows-1,(bottom*current.rows+guide.rows-1)/guide.rows),current.rows).setTo(0);
    }
    std::vector<float> values;values.reserve(current.total()/4);
    for(int y=0;y<current.rows;y+=2)for(int x=0;x<current.cols;x+=2){
        float v=current.at<float>(y,x);if(std::isfinite(v)&&validMask.at<unsigned char>(y,x)!=0)values.push_back(v);
    }
    double lo=0,hi=1;
    if(values.size()>32){auto a=values.begin()+values.size()/100,b=values.begin()+values.size()*99/100;std::nth_element(values.begin(),a,values.end());lo=*a;std::nth_element(values.begin(),b,values.end());hi=*b;}
    else cv::minMaxLoc(current,&lo,&hi);
    bool cut=false;if(!guide_.empty()&&guide_.size()==guide.size()){cv::Mat delta;cv::absdiff(guide,guide_,delta);cut=cv::mean(delta)[0]>35;}
    if(enabled&&rangeValid_&&!cut){
        const double prevSpan=std::max(1e-4,rangeHi_-rangeLo_);
        const double baseT=1-std::exp(-std::clamp(elapsedMs,10.,500.)/500.);
        const double loT=std::abs(lo-rangeLo_)<0.015*prevSpan?baseT*0.25:baseT;
        const double hiT=std::abs(hi-rangeHi_)<0.015*prevSpan?baseT*0.25:baseT;
        // Limit how far a single inference can move the grayscale scale.
        // A changing percentile can otherwise flash even unchanged pixels.
        const double maxStep=0.005*prevSpan*std::clamp(elapsedMs/200.,0.05,2.5);
        lo=rangeLo_+std::clamp((lo-rangeLo_)*loT,-maxStep,maxStep);
        hi=rangeHi_+std::clamp((hi-rangeHi_)*hiT,-maxStep,maxStep);
    }
    rangeLo_=lo;rangeHi_=hi;rangeValid_=true;
    if(cut)previous_.release();
    if(hi-lo>1e-6) current.convertTo(current,CV_32F,1/(hi-lo),-lo/(hi-lo));
    else current.setTo(0.5f);
    cv::max(current,0,current);cv::min(current,1,current);
    // Spatial denoising only: no old moving foreground is blended into this frame.
    // A narrow depth tolerance preserves distinct foreground/background layers.
    cv::Mat refined;
    cv::bilateralFilter(current,refined,5,0.035,1.5);
    current=std::move(refined);
    if(!cut && !previous_.empty() && previous_.size()==current.size() && !guide.empty() && !guide_.empty() && guide.size()==guide_.size()){
        cv::Mat guideDelta,motionMap;
        cv::absdiff(guide,guide_,guideDelta);
        cv::dilate(guideDelta,guideDelta,cv::getStructuringElement(cv::MORPH_RECT,cv::Size(13,13)));
        cv::GaussianBlur(guideDelta,guideDelta,cv::Size(5,5),1.0);
        cv::resize(guideDelta,motionMap,current.size(),0,0,cv::INTER_LINEAR);
        const float historyBase=std::min(0.80f,1.0f-historyBlend);
        cv::parallel_for_(cv::Range(0,current.rows),[&](const cv::Range& rows){
            for(int y=rows.start;y<rows.end;++y){
                float* curRow=current.ptr<float>(y);
                const float* prevRow=previous_.ptr<float>(y);
                const unsigned char* mRow=motionMap.ptr<unsigned char>(y);
                const unsigned char* maskRow=validMask.ptr<unsigned char>(y);
                for(int x=0;x<current.cols;++x){
                    if(maskRow[x]==0)continue;
                    const float cur=curRow[x],prev=prevRow[x];
                    const float dDiff=std::abs(cur-prev);
                    const float gDiff=static_cast<float>(mRow[x]);
                    const float mGate=std::clamp(1.0f-(gDiff-1.5f)/2.5f,0.0f,1.0f);
                    const float dGate=std::clamp(1.0f-(dDiff-0.010f)/0.012f,0.0f,1.0f);
                    // Stable image patches in the far layer can have large
                    // single-frame depth errors even when nothing moved.
                    const float farConfidence=std::clamp(
                        (0.45f-std::max(cur,prev))/0.20f,0.0f,1.0f);
                    const float stillConfidence=std::clamp(
                        (2.5f-gDiff)/2.5f,0.0f,1.0f);
                    const float keep=historyBase*std::max(
                        mGate*dGate,0.85f*farConfidence*stillConfidence);
                    const float step=(1.0f-keep)*(cur-prev);
                    // Limit isolated depth jumps only when the image supports
                    // a stationary background, including mid-depth surfaces.
                    const float backgroundConfidence=std::clamp(
                        (0.70f-std::max(cur,prev))/0.20f,0.0f,1.0f);
                    const float limit=0.025f*float(std::clamp(elapsedMs,10.0,200.0)/1000.0);
                    const float confidence=backgroundConfidence*stillConfidence;
                    curRow[x]=prev+step+confidence*(std::clamp(step,-limit,limit)-step);
                }
            }
        });
    }
    // Reuse pixel history only in regions supported by the motion guide.
    fillDepthBars(current,guide);
    previous_=current.clone();guide_=guide.clone();return current;
}
cv::Mat inferVideoDepth(DepthEstimator& model,const cv::Mat& rgb,bool faceEnhancement){
    // Strip only near-uniform dark borders; never crop more than a quarter.
    auto darkRow=[&](int y){cv::Scalar m,s;cv::meanStdDev(rgb.row(y),m,s);return std::max({m[0],m[1],m[2]})<8&&std::max({s[0],s[1],s[2]})<4;};
    int top=0,bottom=rgb.rows;
    while(top<rgb.rows/4&&darkRow(top))++top;
    while(bottom>rgb.rows*3/4&&darkRow(bottom-1))--bottom;
    if(top<4)top=0;if(rgb.rows-bottom<4)bottom=rgb.rows;
    const cv::Rect content(0,top,rgb.cols,bottom-top);
    cv::Mat depth=model.infer(rgb(content)),full;
    cv::resize(depth,full,content.size(),0,0,cv::INTER_LINEAR);
    if(faceEnhancement)try{
        thread_local cv::CascadeClassifier detector;
        thread_local bool loaded=false;
        thread_local unsigned diagnosticFrames=0;
        if(!loaded){auto p=ModelManager::cacheDirectory()/L"haarcascade_frontalface_default.xml";std::ifstream file(p,std::ios::binary);std::ostringstream text;text<<file.rdbuf();
            if(!text.str().empty()){cv::FileStorage storage(text.str(),cv::FileStorage::READ|cv::FileStorage::MEMORY);detector.read(storage.getFirstTopLevelNode());}
            if(detector.empty())throw std::runtime_error("Face detector data unavailable: haarcascade_frontalface_default.xml");
            loaded=true;}
        if(!detector.empty()){
            cv::Mat gray;cv::cvtColor(rgb(content),gray,cv::COLOR_BGR2GRAY);
            const double scale=std::min(1.,640./gray.cols);cv::resize(gray,gray,{},scale,scale);
            cv::equalizeHist(gray,gray);
            std::vector<cv::Rect> faces;detector.detectMultiScale(gray,faces,1.1,4,0,{32,32});
            if((diagnosticFrames++%60)==0)diagnostics::log("face-depth","Face detector candidates="+std::to_string(faces.size())+"; enhancement requested; guide="+std::to_string(gray.cols)+"x"+std::to_string(gray.rows));
            if(faces.empty())publishFaceDepthStatus(1);
            if(!faces.empty()){
                auto face=*std::max_element(faces.begin(),faces.end(),[](auto a,auto b){return a.area()<b.area();});
                cv::Rect r(int(face.x/scale),int(face.y/scale),int(face.width/scale),int(face.height/scale));
                const int pad=r.width/4;r=cv::Rect(r.x-pad,r.y-pad,r.width+2*pad,r.height+2*pad)&cv::Rect(0,0,content.width,content.height);
                if((diagnosticFrames%60)==1)diagnostics::log("face-depth","Running additional face depth inference; ROI="+std::to_string(r.width)+"x"+std::to_string(r.height));
                auto local=model.inferDetail(rgb(cv::Rect(r.x,r.y+top,r.width,r.height)));cv::resize(local,local,r.size());
                cv::Scalar lm,ls,bm,bs;cv::meanStdDev(local,lm,ls);cv::meanStdDev(full(r),bm,bs);
                // A crop has arbitrary scale: conservatively match full-frame statistics.
                const double gain=std::clamp(bs[0]/std::max(1e-6,ls[0]),0.25,4.);
                local=local*gain+(bm[0]-gain*lm[0]);
                for(int y=0;y<r.height;++y)for(int x=0;x<r.width;++x){
                    const float edge=std::min({x/float(std::max(1,pad)),y/float(std::max(1,pad)),(r.width-1-x)/float(std::max(1,pad)),(r.height-1-y)/float(std::max(1,pad)),1.f});
                    auto& d=full.at<float>(r.y+y,r.x+x);d+=0.5f*edge*edge*(3-2*edge)*(local.at<float>(y,x)-d);
                }
                publishFaceDepthStatus(2);
            }
        }
    }
    catch(const std::exception& ex){publishFaceDepthStatus(3);diagnostics::log("face-depth",std::string("Face refinement bypassed: ")+ex.what());}
    cv::Mat result(rgb.size(),CV_32F,cv::Scalar(cv::mean(full)[0]));full.copyTo(result(content));
    cv::resize(result,result,cv::Size(depth.cols,std::max(1,int(std::round(double(rgb.rows)*depth.rows/content.height)))),0,0,cv::INTER_AREA);
    return result;
}
}
