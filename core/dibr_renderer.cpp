#include "diagnostics/diagnostics.h"
#include "core/filter_diagnostic.h"
#include "core/localization.h"
#include "core/dibr_renderer.h"
#include <cstring>
#include "core/resolution_policy.h"
#include "core/edge_policy.h"
#include "core/stereo_projection.h"
#include "core/cuda_runtime_manager.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace parallaxrt {

namespace {
thread_local cv::Mat previousDepth;
thread_local double smoothedMin = 0, smoothedMax = 1;
thread_local bool hasHistory = false;
}

cv::Mat normalizeDepth(const cv::Mat& rawDepth) {
    if (rawDepth.empty() || rawDepth.type() != CV_32FC1) {
        throw std::invalid_argument(parallaxrt::uiText("深度图必须是非空的 CV_32FC1 矩阵。", "Depth must be a nonempty CV_32FC1 matrix."));
    }

    cv::Mat finiteDepth = rawDepth.clone();
    for (int y = 0; y < finiteDepth.rows; ++y) {
        float* row = finiteDepth.ptr<float>(y);
        for (int x = 0; x < finiteDepth.cols; ++x) {
            if (!std::isfinite(row[x])) {
                row[x] = 0.0f;
            }
        }
    }

    double minValue = 0.0;
    double maxValue = 0.0;
    cv::minMaxLoc(finiteDepth, &minValue, &maxValue);
    if (maxValue - minValue < 1e-6) {
        return cv::Mat(finiteDepth.size(), CV_32FC1, cv::Scalar(0.5f));
    }
    finiteDepth.convertTo(finiteDepth, CV_32FC1,
                          1.0 / (maxValue - minValue),
                          -minValue / (maxValue - minValue));
    return finiteDepth;
}

cv::Mat renderDepthPreview(const cv::Mat& normalizedDepth, cv::Size size, bool antialias) {
    cv::Mat gray, resized, result;
    if (antialias && size.width >= normalizedDepth.cols && size.height >= normalizedDepth.rows &&
        size != normalizedDepth.size()) {
        // Prefilter at inference resolution: display-space sharpening preserves
        // the staircase of a 308p contour instead of antialiasing it.
        cv::Mat smooth;
        cv::GaussianBlur(normalizedDepth, smooth, cv::Size(5,5), 0.8, 0.8, cv::BORDER_REPLICATE);
        cv::resize(smooth, resized, size, 0, 0, cv::INTER_LINEAR);
        resized.convertTo(gray, CV_8U, 255.0);
    } else {
        normalizedDepth.convertTo(gray, CV_8U, 255.0);
        cv::resize(gray, gray, size, 0, 0, cv::INTER_LINEAR);
    }
    cv::cvtColor(gray, result, cv::COLOR_GRAY2BGR);
    return result;
}

cv::Mat renderStereo(const cv::Mat& bgrFrame,
                    const cv::Mat& normalizedDepth,
                    const DibrParameters& parameters,
                    const OutputMode mode, int edgeSearchRadius) {
    if (bgrFrame.empty() || bgrFrame.type() != CV_8UC3) {
        throw std::invalid_argument(parallaxrt::uiText("渲染输入必须是非空的 8 位 BGR 图像。", "Render input must be a nonempty 8-bit BGR image."));
    }
    if (normalizedDepth.empty() || normalizedDepth.type() != CV_32FC1 ||
        normalizedDepth.size() != bgrFrame.size()) {
        throw std::invalid_argument(parallaxrt::uiText("归一化深度图尺寸必须与视频帧一致，且类型为 CV_32FC1。", "Normalized depth must match the video dimensions and have type CV_32FC1."));
    }
    if (!std::isfinite(parameters.maxDisparity) || parameters.maxDisparity < 0.0f ||
        !std::isfinite(parameters.focusDepth) || parameters.focusDepth < 0.0f ||
        parameters.focusDepth > 1.0f || parameters.inverseIterations < 1) {
        throw std::invalid_argument(parallaxrt::uiText("DIBR 参数无效。", "Invalid DIBR parameters."));
    }

    const int width = bgrFrame.cols;
    const int height = bgrFrame.rows;

    if (mode == OutputMode::DepthMap) {
        cv::Mat depthGray(height, width, CV_8UC1);
        cv::parallel_for_(cv::Range(0, height), [&](const cv::Range& rows) {
            for (int y = rows.start; y < rows.end; ++y) {
                const float* depthRow = normalizedDepth.ptr<float>(y);
                const cv::Vec3b* bgrRow = bgrFrame.ptr<cv::Vec3b>(y);
                unsigned char* grayRow = depthGray.ptr<unsigned char>(y);
                for (int x = 0; x < width; ++x) {
                    float d = depthRow[x];
                    
                    grayRow[x] = static_cast<unsigned char>(std::clamp(d * 255.0f, 0.0f, 255.0f));
                }
            }
        });
        cv::Mat result;
        cv::cvtColor(depthGray, result, cv::COLOR_GRAY2BGR);
        return result;
    }

    cv::Mat sharedShift(height,width,CV_32FC1);
    cv::Mat sharedDepth(height,width,CV_32F);
    cv::parallel_for_(cv::Range(0, height), [&](const cv::Range& rows) {
        for (int y = rows.start; y < rows.end; ++y) {
            const float* depth = normalizedDepth.ptr<float>(y);
            const auto* bgrRow = bgrFrame.ptr<unsigned char>(y);
            float* shiftRow = sharedShift.ptr<float>(y);
            float* depthRow = sharedDepth.ptr<float>(y);
            for (int x = 0; x < width; ++x) {
                float depthVal = std::clamp(depth[x], 0.0f, 1.0f);
                if (parameters.maxDisparity >= 8.0f && x >= 2 && x < width - 2) {
                    const auto anchor = stereoEdgeAnchor(bgrRow + x * 3);
                    if (anchor != StereoEdgeAnchor::None)
                        depthVal = alignStereoEdgeDepth(depthVal, depth[x - 2], depth[x + 2],
                                                       parameters.maxDisparity, anchor);
                    if (depthVal == depth[x] && edgeSearchRadius > 2 &&
                        x >= edgeSearchRadius && x < width - edgeSearchRadius) {
                        const auto wider = stereoEdgeAnchor(bgrRow + x * 3, edgeSearchRadius);
                        if (wider != StereoEdgeAnchor::None)
                            depthVal = alignStereoEdgeDepth(depthVal, depth[x - edgeSearchRadius],
                                depth[x + edgeSearchRadius], parameters.maxDisparity, wider);
                    }
                }
                shiftRow[x] = comfortableDepthOffset(depthVal - parameters.focusDepth, parameters.maxDisparity) * parameters.maxDisparity;
                depthRow[x] = depthVal;
            }
        }
    });
    if (parameters.maxDisparity >= 4.0f && height >= 3) {
        cv::Mat stabilizedDepth = sharedDepth.clone();
        cv::parallel_for_(cv::Range(1, height - 1), [&](const cv::Range& rows) {
            for (int y = rows.start; y < rows.end; ++y) {
                const auto* upRgb = bgrFrame.ptr<unsigned char>(y - 1);
                const auto* curRgb = bgrFrame.ptr<unsigned char>(y);
                const auto* dnRgb = bgrFrame.ptr<unsigned char>(y + 1);
                const float* upD = sharedDepth.ptr<float>(y - 1);
                const float* curD = sharedDepth.ptr<float>(y);
                const float* dnD = sharedDepth.ptr<float>(y + 1);
                float* outD = stabilizedDepth.ptr<float>(y);
                float* outS = sharedShift.ptr<float>(y);
                for (int x = 0; x < width; ++x) {
                    const size_t o = size_t(x) * 3;
                    auto distSq = [&](const unsigned char* a, const unsigned char* b) {
                        const float db = float(a[o]) - b[o], dg = float(a[o + 1]) - b[o + 1], dr = float(a[o + 2]) - b[o + 2];
                        return (db * db + dg * dg + dr * dr) * (1.0f / 3.0f);
                    };
                    const float wu = std::exp(-distSq(curRgb, upRgb) * 0.0020f);
                    const float wd = std::exp(-distSq(curRgb, dnRgb) * 0.0020f);
                    const float d = (curD[x] + wu * upD[x] + wd * dnD[x]) / (1.0f + wu + wd);
                    outD[x] = d;
                    outS[x] = comfortableDepthOffset(d - parameters.focusDepth, parameters.maxDisparity) * parameters.maxDisparity;
                }
            }
        });
        sharedDepth = std::move(stabilizedDepth);
    }

    cv::Mat leftEye(height,width,CV_8UC3),rightEye(height,width,CV_8UC3);
    cv::Mat leftZ(height,width,CV_32F),rightZ(height,width,CV_32F),leftW(height,width,CV_32F),rightW(height,width,CV_32F);
    cv::parallel_for_(cv::Range(0,height),[&](const cv::Range& rows) {
        std::vector<float> z(width),weights(width*2),colors(width*3);
        for(int y=rows.start;y<rows.end;++y) {
            projectStereoRow(bgrFrame.ptr<uchar>(y),sharedShift.ptr<float>(y),sharedDepth.ptr<float>(y),width,false,
                z.data(),weights.data(),colors.data(),leftEye.ptr<uchar>(y),parameters.occlusionFillOffsetPixels);
            std::memcpy(leftZ.ptr<float>(y),z.data(),width*sizeof(float));
            std::memcpy(leftW.ptr<float>(y),weights.data(),width*sizeof(float));
            projectStereoRow(bgrFrame.ptr<uchar>(y),sharedShift.ptr<float>(y),sharedDepth.ptr<float>(y),width,true,
                z.data(),weights.data(),colors.data(),rightEye.ptr<uchar>(y),parameters.occlusionFillOffsetPixels);
            std::memcpy(rightZ.ptr<float>(y),z.data(),width*sizeof(float));
            std::memcpy(rightW.ptr<float>(y),weights.data(),width*sizeof(float));
        }
    });
    if (parameters.maxDisparity >= 4.0f && height >= 3) {
        auto decombEye = [&](cv::Mat& eye, const cv::Mat& zMat, const cv::Mat& wMat) {
            cv::Mat out = eye.clone();
            cv::parallel_for_(cv::Range(1, height - 1), [&](const cv::Range& rows) {
                for (int y = rows.start; y < rows.end; ++y) {
                    const uchar* up = eye.ptr<uchar>(y - 1);
                    const uchar* cur = eye.ptr<uchar>(y);
                    const uchar* dn = eye.ptr<uchar>(y + 1);
                    const float* zRow = zMat.ptr<float>(y);
                    const float* wRow = wMat.ptr<float>(y);
                    uchar* dst = out.ptr<uchar>(y);
                    for (int x = 0; x < width; ++x) {
                        if(parameters.backgroundFill2d && fillBackgroundPixel2D(eye.ptr<uchar>(),zMat.ptr<float>(),wMat.ptr<float>(),width,height,width,x,y,dst+x*3))continue;
                        if(parameters.backgroundFill2d && parameters.maxDisparity>=16.0f &&
                            softenDisocclusionFringe(eye.ptr<uchar>(),zMat.ptr<float>(),
                                wMat.ptr<float>(),width,height,width,x,y,dst+x*3))continue;
                        const float w = wRow[x], zc = zRow[x];
                        const float zl = x > 0 ? zRow[x - 1] : zc;
                        const float zr = x + 1 < width ? zRow[x + 1] : zc;
                        if (w < 0.99f) {
                            const float kTap[5] = { 1.0f, 4.0f, 6.0f, 4.0f, 1.0f };
                            float sum[3] = { 0, 0, 0 }, total = 0;
                            for (int dy = -2; dy <= 2; ++dy) {
                                const int ny = std::clamp(y + dy, 0, height - 1);
                                const float* nz = zMat.ptr<float>(ny);
                                if (std::abs(nz[x] - zc) > 0.04f) continue;
                                const float* nwRow = wMat.ptr<float>(ny);
                                const uchar* nEye = eye.ptr<uchar>(ny);
                                const float kw = kTap[dy + 2] * (nwRow[x] >= 0.5f ? 1.5f : 1.0f);
                                const int no = x * 3;
                                sum[0] += kw * nEye[no]; sum[1] += kw * nEye[no + 1]; sum[2] += kw * nEye[no + 2];
                                total += kw;
                            }
                            if (total > 0.0f) {
                                const float blend = std::clamp(1.0f - w, 0.0f, 1.0f);
                                const int o = x * 3;
                                for (int c = 0; c < 3; ++c) {
                                    const float smoothed = sum[c] / total;
                                    dst[o + c] = uchar(std::clamp(std::floor(float(cur[o + c]) + blend * (smoothed - float(cur[o + c])) + 0.5f), 0.0f, 255.0f));
                                }
                                continue;
                            }
                        }
                        if (w >= 0.99f && std::abs(zc - zl) <= 0.04f && std::abs(zc - zr) <= 0.04f) continue;
                        const int o = x * 3;
                        const int udDist = stereoPixelDistance(up + o, dn + o);
                        const uchar avg[3] = { uchar((int(up[o]) + dn[o] + 1) >> 1),
                            uchar((int(up[o + 1]) + dn[o + 1] + 1) >> 1), uchar((int(up[o + 2]) + dn[o + 2] + 1) >> 1) };
                        if (udDist <= 48 && stereoPixelDistance(cur + o, avg) > 22) {
                            const float alpha = w <= 0.0f ? 0.85f : 0.65f;
                            for (int c = 0; c < 3; ++c)
                                dst[o + c] = uchar(std::clamp(std::floor(float(cur[o + c]) + alpha * (float(avg[c]) - float(cur[o + c])) + 0.5f), 0.0f, 255.0f));
                        }
                    }
                }
            });
            eye = std::move(out);
        };
        decombEye(leftEye, leftZ, leftW);
        decombEye(rightEye, rightZ, rightW);
    }
    if (!parameters.swapEyes) {
        std::swap(leftEye, rightEye);
    }

    if (mode == OutputMode::Anaglyph) {
        cv::Mat sources[] = {leftEye, rightEye};
        cv::Mat anaglyph(height, width, CV_8UC3);
        constexpr int channelMap[] = {3, 0, 4, 1, 2, 2};
        cv::mixChannels(sources, 2, &anaglyph, 1, channelMap, 3);
        return anaglyph;
    }

    if (mode == OutputMode::FullTopAndBottom) {
        cv::Mat tab; cv::vconcat(leftEye,rightEye,tab); return tab;
    }
    if (mode == OutputMode::TopAndBottom) {
        const int eyeHeight = std::max(1, height / 2);
        cv::resize(leftEye, leftEye, cv::Size(width, eyeHeight), 0.0, 0.0, cv::INTER_AREA);
        cv::resize(rightEye, rightEye, cv::Size(width, eyeHeight), 0.0, 0.0, cv::INTER_AREA);
        cv::Mat tab;
        cv::vconcat(leftEye, rightEye, tab);
        return tab;
    }

    if (mode == OutputMode::HalfSbs) {
        const int eyeWidth = std::max(1, width / 2);
        cv::resize(leftEye, leftEye, cv::Size(eyeWidth, height), 0.0, 0.0, cv::INTER_AREA);
        cv::resize(rightEye, rightEye, cv::Size(eyeWidth, height), 0.0, 0.0, cv::INTER_AREA);
    }

    cv::Mat sbs;
    cv::hconcat(leftEye, rightEye, sbs);
    return sbs;
}

void resetDibrTemporalState() {
    previousDepth.release(); hasHistory = false;
    CudaRuntime::resetRenderer();
}

cv::Mat renderStereoFromRawDepth(const cv::Mat& bgrFrame,
                                const cv::Mat& rawDepth,
                                const DibrParameters& parameters,
                                const OutputMode mode) {
    if (!parameters.temporalWeights.empty() &&
        (parameters.temporalWeights.type() != CV_32FC1 || parameters.temporalWeights.size() != rawDepth.size()))
        throw std::invalid_argument("Temporal weights must match raw depth dimensions and type");
    RenderActivityScope renderActivityScope;
    const int diagnosticBackend=renderDiagnosticMode();
    static thread_local int previousBackend=-1;
    if(previousBackend!=diagnosticBackend){
        diagnostics::log("render-diagnostic",diagnosticBackend==1?"CPU renderer forced; CUDA render bypassed":"Automatic renderer selection restored");
        previousBackend=diagnosticBackend;
    }
    if (parameters.resetTemporal) {
        previousDepth.release();hasHistory=false;
        if(diagnosticBackend!=1)CudaRuntime::resetRenderer();
    }
#ifdef PARALLAXRT_ENABLE_CUDA
    cv::Mat accelerated;
    if (diagnosticBackend!=1 && CudaRuntime::render(bgrFrame, rawDepth, parameters, mode, accelerated)) {setActualDiagnosticRenderer(2);return accelerated;}
#endif
    setActualDiagnosticRenderer(1);
    cv::Mat working = rawDepth.clone();
    if (working.empty() || working.type() != CV_32FC1) throw std::invalid_argument("Invalid raw depth map");
    for (int y = 0; y < working.rows; ++y) {
        auto* row = working.ptr<float>(y);
        for (int x = 0; x < working.cols; ++x) if (!std::isfinite(row[x])) row[x] = 0.0f;
    }
    double minimum = 0, maximum = 0;
    cv::minMaxLoc(working, &minimum, &maximum);
    if(parameters.depthNormalized) { minimum=0;maximum=1; }
    if (hasHistory && !parameters.depthUpdated && previousDepth.size() == working.size()) {
        working = previousDepth.clone();
    } else if (hasHistory && parameters.enableTemporalSmoothing && previousDepth.size() == working.size()) {
        const auto alpha = std::clamp(parameters.temporalAlpha, 0.0f, 1.0f);
        smoothedMin = alpha * smoothedMin + (1 - alpha) * minimum;
        smoothedMax = alpha * smoothedMax + (1 - alpha) * maximum;
        if (!parameters.temporalWeights.empty()) {
            cv::Mat delta = previousDepth - working;
            cv::multiply(delta, parameters.temporalWeights, delta);
            working += delta;
        } else {
            cv::addWeighted(working, 0.70, previousDepth, 0.30, 0, working);
        }
    } else { smoothedMin = minimum; smoothedMax = maximum; }
    previousDepth = working.clone(); hasHistory = true;
    cv::Mat depth;
    if (smoothedMax - smoothedMin < 1e-6) depth = cv::Mat(working.size(), CV_32FC1, cv::Scalar(0.5f));
    else working.convertTo(depth, CV_32FC1, 1.0 / (smoothedMax - smoothedMin), -smoothedMin / (smoothedMax - smoothedMin));
    if (depth.size() != bgrFrame.size()) {
        cv::resize(depth, depth, bgrFrame.size(), 0.0, 0.0, cv::INTER_LINEAR);
    }
    return renderStereo(bgrFrame, depth, parameters, mode, stereoEdgeSearchRadius(bgrFrame.cols, working.cols));
}

void writeStereoOutput(const cv::Mat& frame,unsigned char* destination,int width,int height,
    size_t stride,bool rgb24,bool topDown) {
    cv::Mat source=frame;
    if(!rgb24) cv::cvtColor(frame,source,cv::COLOR_BGR2BGRA);
    cv::Mat output(height,width,rgb24?CV_8UC3:CV_8UC4,destination,stride);
    if(source.size()==output.size()) source.copyTo(output);
    else cv::resize(source,output,output.size(),0,0,cv::INTER_LINEAR);
    if(!topDown) cv::flip(output,output,0);
    const size_t used=static_cast<size_t>(width)*(rgb24?3:4);
    if(stride>used) for(int y=0;y<height;++y)
        std::memset(destination+static_cast<size_t>(y)*stride+used,0,stride-used);
}

cv::Mat renderStereoBounded(const cv::Mat& frame,const cv::Mat& depth,
    const DibrParameters& parameters,OutputMode mode,int preset) {
    if(preset==0 || mode==OutputMode::DepthMap) return renderStereoFromRawDepth(frame,depth,parameters,mode);
    int limitW,limitH; processingLimits(preset,limitW,limitH);
    const double scale=std::min(1.0,std::min(double(limitW)/frame.cols,double(limitH)/frame.rows));
    if(scale>=1.0) return renderStereoFromRawDepth(frame,depth,parameters,mode);
    cv::Mat working;
    const int width=std::max(2,int(frame.cols*scale)/2*2),height=std::max(2,int(frame.rows*scale)/2*2);
    cv::resize(frame,working,cv::Size(width,height),0,0,cv::INTER_AREA);
    auto adjusted=parameters;
    adjusted.maxDisparity*=float(width)/frame.cols;
    adjusted.occlusionFillOffsetPixels=std::clamp(int(std::lround(parameters.occlusionFillOffsetPixels*float(width)/frame.cols)),0,12);
    return renderStereoFromRawDepth(working,depth,adjusted,mode);
}
} // namespace parallaxrt
