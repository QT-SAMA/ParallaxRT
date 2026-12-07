#include <cuda_runtime.h>
#include <math_constants.h>
#include "core/dibr_renderer.h"
#include "core/edge_policy.h"
#include "core/stereo_projection.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <string>

#include <opencv2/core.hpp>

namespace parallaxrt {
namespace {

constexpr int kThreadsPerBlock = 256;

void checkCuda(const cudaError_t error, const char* operation) {
    if (error != cudaSuccess) {
        throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(error));
    }
}

template <typename T>
void reserveDeviceBuffer(T*& buffer, size_t& capacity, const size_t required) {
    if (required <= capacity) {
        return;
    }
    if (buffer != nullptr) {
        checkCuda(cudaFree(buffer), "cudaFree");
        buffer = nullptr;
        capacity = 0;
    }
    checkCuda(cudaMalloc(reinterpret_cast<void**>(&buffer), required * sizeof(T)), "cudaMalloc");
    capacity = required;
}

struct DeviceScratch {
    cudaStream_t stream = nullptr;
    unsigned char* frame = nullptr;
    float* rawDepth = nullptr;
    float* partialMin = nullptr;
    float* partialMax = nullptr;
    float* minMax = nullptr;
    float* smoothedMinMax = nullptr;
    float* prevDepth = nullptr;
    float* temporalWeights = nullptr;
    float* sharedDepth = nullptr;
    float* zBuffer = nullptr;
    float* splatWeights = nullptr;
    float* splatColors = nullptr;
    unsigned char* eyes = nullptr;
    size_t sharedDepthCapacity=0,zCapacity=0,weightCapacity=0,colorCapacity=0,eyeCapacity=0;
    float* sharedShift = nullptr;
    size_t shiftCapacity = 0;
    size_t temporalWeightsCapacity = 0;
    unsigned char* output = nullptr;
    size_t frameCapacity = 0;
    size_t depthCapacity = 0;
    size_t partialMinCapacity = 0;
    size_t partialMaxCapacity = 0;
    size_t minMaxCapacity = 0;
    size_t smoothedMinMaxCapacity = 0;
    size_t prevDepthCapacity = 0;
    size_t outputCapacity = 0;
    bool hasHistory = false;
    int historyDepthWidth = 0, historyDepthHeight = 0;

    ~DeviceScratch() {
        if (stream) cudaStreamSynchronize(stream);
        if (frame != nullptr) cudaFree(frame);
        if (rawDepth != nullptr) cudaFree(rawDepth);
        if (partialMin != nullptr) cudaFree(partialMin);
        if (partialMax != nullptr) cudaFree(partialMax);
        if (minMax != nullptr) cudaFree(minMax);
        if (smoothedMinMax != nullptr) cudaFree(smoothedMinMax);
        if (prevDepth != nullptr) cudaFree(prevDepth);
        if (temporalWeights != nullptr) cudaFree(temporalWeights);
        if(sharedDepth) cudaFree(sharedDepth);
        if(zBuffer) cudaFree(zBuffer);if(splatWeights) cudaFree(splatWeights);
        if(splatColors) cudaFree(splatColors);if(eyes) cudaFree(eyes);
        if (sharedShift != nullptr) cudaFree(sharedShift);
        if (output != nullptr) cudaFree(output);
        if (stream) cudaStreamDestroy(stream);
    }

    void resetHistory() {
        hasHistory = false;
    }

    void reserve(const size_t frameBytes,
                 const size_t depthValues,
                 const size_t partialValues,
                 const size_t outputBytes) {
        reserveDeviceBuffer(frame, frameCapacity, frameBytes);
        reserveDeviceBuffer(sharedDepth,sharedDepthCapacity,frameBytes/3);
        reserveDeviceBuffer(zBuffer,zCapacity,frameBytes/3*2);
        reserveDeviceBuffer(splatWeights,weightCapacity,frameBytes/3*4);
        reserveDeviceBuffer(splatColors,colorCapacity,frameBytes*2);
        reserveDeviceBuffer(eyes,eyeCapacity,frameBytes*2);
        reserveDeviceBuffer(sharedShift, shiftCapacity, frameBytes/3);

        reserveDeviceBuffer(rawDepth, depthCapacity, depthValues);
        reserveDeviceBuffer(partialMin, partialMinCapacity, partialValues);
        reserveDeviceBuffer(partialMax, partialMaxCapacity, partialValues);
        reserveDeviceBuffer(minMax, minMaxCapacity, 2);
        reserveDeviceBuffer(smoothedMinMax, smoothedMinMaxCapacity, 2);
        reserveDeviceBuffer(prevDepth, prevDepthCapacity, depthValues);
        reserveDeviceBuffer(temporalWeights, temporalWeightsCapacity, depthValues);
        reserveDeviceBuffer(output, outputCapacity, outputBytes);
    }
};

thread_local DeviceScratch g_cudaScratch;

__global__ void reduceMinMaxKernel(const float* values,
                                   const size_t count,
                                   float* partialMin,
                                   float* partialMax) {
    extern __shared__ float shared[];
    float* minima = shared;
    float* maxima = shared + blockDim.x;

    const size_t index = static_cast<size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    float value = index < count ? values[index] : 0.0f;
    if (!isfinite(value)) {
        value = 0.0f;
    }
    minima[threadIdx.x] = index < count ? value : CUDART_INF_F;
    maxima[threadIdx.x] = index < count ? value : -CUDART_INF_F;
    __syncthreads();

    for (unsigned int stride = blockDim.x / 2; stride > 0; stride >>= 1) {
        if (threadIdx.x < stride) {
            minima[threadIdx.x] = fminf(minima[threadIdx.x], minima[threadIdx.x + stride]);
            maxima[threadIdx.x] = fmaxf(maxima[threadIdx.x], maxima[threadIdx.x + stride]);
        }
        __syncthreads();
    }

    if (threadIdx.x == 0) {
        partialMin[blockIdx.x] = minima[0];
        partialMax[blockIdx.x] = maxima[0];
    }
}

__global__ void finishMinMaxKernel(const float* partialMin,
                                   const float* partialMax,
                                   const size_t partialCount,
                                   float* result) {
    extern __shared__ float shared[];
    float* minima = shared;
    float* maxima = shared + blockDim.x;
    float localMin = CUDART_INF_F;
    float localMax = -CUDART_INF_F;
    for (size_t i = threadIdx.x; i < partialCount; i += blockDim.x) {
        localMin = fminf(localMin, partialMin[i]);
        localMax = fmaxf(localMax, partialMax[i]);
    }
    minima[threadIdx.x] = localMin;
    maxima[threadIdx.x] = localMax;
    __syncthreads();

    for (unsigned int stride = blockDim.x / 2; stride > 0; stride >>= 1) {
        if (threadIdx.x < stride) {
            minima[threadIdx.x] = fminf(minima[threadIdx.x], minima[threadIdx.x + stride]);
            maxima[threadIdx.x] = fmaxf(maxima[threadIdx.x], maxima[threadIdx.x + stride]);
        }
        __syncthreads();
    }
    if (threadIdx.x == 0) {
        result[0] = isfinite(minima[0]) ? minima[0] : 0.0f;
        result[1] = isfinite(maxima[0]) ? maxima[0] : 0.0f;
    }
}

__global__ void applyTemporalMinMaxKernel(const float* currentMinMax,
                                          float* smoothedMinMax,
                                          const float alpha,
                                          const bool hasHistory) {
    if (threadIdx.x == 0) {
        const float curMin = currentMinMax[0];
        const float curMax = currentMinMax[1];
        if (!hasHistory || alpha <= 0.0f) {
            smoothedMinMax[0] = curMin;
            smoothedMinMax[1] = curMax;
            return;
        }
        const float curRange = curMax - curMin;
        const float prevRange = smoothedMinMax[1] - smoothedMinMax[0];
        if (fabsf(curRange - prevRange) > 0.55f * fmaxf(prevRange, 1e-4f)) {
            smoothedMinMax[0] = curMin;
            smoothedMinMax[1] = curMax;
        } else {
            smoothedMinMax[0] = alpha * smoothedMinMax[0] + (1.0f - alpha) * curMin;
            smoothedMinMax[1] = alpha * smoothedMinMax[1] + (1.0f - alpha) * curMax;
        }
    }
}

__global__ void blendDepthKernel(float* currentDepth,
                                 float* prevDepth,
                                 const size_t count,
                                 const float* weights,
                                 const bool hasHistory, const bool depthUpdated) {
    const size_t idx = static_cast<size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (idx >= count) return;
    float curVal = currentDepth[idx];
    if (!isfinite(curVal)) curVal = 0.0f;
    if (hasHistory && !depthUpdated) {
        currentDepth[idx] = prevDepth[idx];
        return;
    }
    const float blendFactor = weights[idx];
    if (hasHistory && blendFactor > 0.0f) {
        const float prevVal = prevDepth[idx];
        if (isfinite(prevVal)) {
            curVal = blendFactor * prevVal + (1.0f - blendFactor) * curVal;
        }
    }
    currentDepth[idx] = curVal;
    prevDepth[idx] = curVal;
}

__device__ float clampFloat(const float value, const float low, const float high) {
    return fminf(fmaxf(value, low), high);
}

__device__ float finiteDepthValue(const float value) {
    return isfinite(value) ? value : 0.0f;
}

__device__ float computeLuminanceAt(const unsigned char* frame,
                                    const int frameWidth,
                                    const int x,
                                    const int y) {
    const size_t offset = (static_cast<size_t>(y) * frameWidth + x) * 3;
    return 0.114f * static_cast<float>(frame[offset]) +
           0.587f * static_cast<float>(frame[offset + 1]) +
           0.299f * static_cast<float>(frame[offset + 2]);
}

__device__ float guidedNormalizedDepthAt(const float* rawDepth,
                                         const float* minMax,
                                         const unsigned char* frame,
                                         const int depthWidth,
                                         const int depthHeight,
                                         const int frameWidth,
                                         const int frameHeight,
                                         const float frameX,
                                         const int frameY,
                                         const bool enableRgbGuide) {
    const float depthX = clampFloat(
        (frameX + 0.5f) * static_cast<float>(depthWidth) / static_cast<float>(frameWidth) - 0.5f,
        0.0f, static_cast<float>(depthWidth - 1));
    const float depthY = clampFloat(
        (static_cast<float>(frameY) + 0.5f) * static_cast<float>(depthHeight) /
                static_cast<float>(frameHeight) - 0.5f,
        0.0f, static_cast<float>(depthHeight - 1));
    const int x0 = static_cast<int>(floorf(depthX));
    const int y0 = static_cast<int>(floorf(depthY));
    const int x1 = min(x0 + 1, depthWidth - 1);
    const int y1 = min(y0 + 1, depthHeight - 1);
    const float tx = depthX - static_cast<float>(x0);
    const float ty = depthY - static_cast<float>(y0);

    const float d00 = finiteDepthValue(rawDepth[y0 * depthWidth + x0]);
    const float d10 = finiteDepthValue(rawDepth[y0 * depthWidth + x1]);
    const float d01 = finiteDepthValue(rawDepth[y1 * depthWidth + x0]);
    const float d11 = finiteDepthValue(rawDepth[y1 * depthWidth + x1]);

    float value = 0.0f;
    if (enableRgbGuide) {
        const int guideX0 = min(max(static_cast<int>(floorf(frameX)), 0), frameWidth - 1);
        const int guideX1 = min(guideX0 + 1, frameWidth - 1);
        const float guideT = clampFloat(frameX - guideX0, 0.0f, 1.0f);
        const size_t cOff0 = (static_cast<size_t>(frameY) * frameWidth + guideX0) * 3;
        const size_t cOff1 = (static_cast<size_t>(frameY) * frameWidth + guideX1) * 3;
        const float cb = (1.0f - guideT) * frame[cOff0] + guideT * frame[cOff1];
        const float cg = (1.0f - guideT) * frame[cOff0 + 1] + guideT * frame[cOff1 + 1];
        const float cr = (1.0f - guideT) * frame[cOff0 + 2] + guideT * frame[cOff1 + 2];

        const int fx0 = min(max(static_cast<int>((static_cast<float>(x0) + 0.5f) * frameWidth / depthWidth), 0), frameWidth - 1);
        const int fx1 = min(max(static_cast<int>((static_cast<float>(x1) + 0.5f) * frameWidth / depthWidth), 0), frameWidth - 1);
        const int fy0 = min(max(static_cast<int>((static_cast<float>(y0) + 0.5f) * frameHeight / depthHeight), 0), frameHeight - 1);
        const int fy1 = min(max(static_cast<int>((static_cast<float>(y1) + 0.5f) * frameHeight / depthHeight), 0), frameHeight - 1);

        auto rgbDistSq = [&](int sx, int sy) {
            const size_t off = (static_cast<size_t>(sy) * frameWidth + sx) * 3;
            const float db = cb - static_cast<float>(frame[off]);
            const float dg = cg - static_cast<float>(frame[off + 1]);
            const float dr = cr - static_cast<float>(frame[off + 2]);
            return (db * db + dg * dg + dr * dr) * (1.0f / 3.0f);
        };

        constexpr float kInvTwoSigmaSq = 0.0010f;
        const float w00 = (1.0f - tx) * (1.0f - ty) * __expf(-rgbDistSq(fx0, fy0) * kInvTwoSigmaSq);
        const float w10 = tx * (1.0f - ty) * __expf(-rgbDistSq(fx1, fy0) * kInvTwoSigmaSq);
        const float w01 = (1.0f - tx) * ty * __expf(-rgbDistSq(fx0, fy1) * kInvTwoSigmaSq);
        const float w11 = tx * ty * __expf(-rgbDistSq(fx1, fy1) * kInvTwoSigmaSq);
        const float totalWeight = w00 + w10 + w01 + w11;
        if (totalWeight > 1e-4f) {
            value = (w00 * d00 + w10 * d10 + w01 * d01 + w11 * d11) / totalWeight;
        } else {
            const float top = d00 * (1.0f - tx) + d10 * tx;
            const float bottom = d01 * (1.0f - tx) + d11 * tx;
            value = top * (1.0f - ty) + bottom * ty;
        }
    } else {
        const float top = d00 * (1.0f - tx) + d10 * tx;
        const float bottom = d01 * (1.0f - tx) + d11 * tx;
        value = top * (1.0f - ty) + bottom * ty;
    }

    const float range = minMax[1] - minMax[0];
    if (!isfinite(range) || range < 1e-6f) {
        return 0.5f;
    }
    return clampFloat((value - minMax[0]) / range, 0.0f, 1.0f);
}



// One source-coordinate disparity field serves both eyes; no eye-dependent depth edits.
__global__ void prepareSharedDisparity(const unsigned char* frame,const float* rawDepth,
    const float* range,float* depths,float* shifts,int width,int height,int dw,int dh,
    float focus,float disparity,int edgeSearchRadius) {
    const int i=blockIdx.x*blockDim.x+threadIdx.x;
    if(i>=width*height) return;
    const int x=i%width,y=i/width;
    float d=guidedNormalizedDepthAt(rawDepth,range,frame,dw,dh,width,height,float(x),y,true);
    if (disparity >= 8.0f && x >= 2 && x < width - 2) {
        const float initialDepth = d;
        const auto* pixel = frame + size_t(i) * 3;
        const auto anchor = stereoEdgeAnchor(pixel);
        if (anchor != StereoEdgeAnchor::None) {
            const float left = guidedNormalizedDepthAt(rawDepth,range,frame,dw,dh,width,height,float(x - 2),y,true);
            const float right = guidedNormalizedDepthAt(rawDepth,range,frame,dw,dh,width,height,float(x + 2),y,true);
            d = alignStereoEdgeDepth(d, left, right, disparity, anchor);
        }
        if (d == initialDepth && x >= edgeSearchRadius && x < width - edgeSearchRadius) {
            const auto wider = stereoEdgeAnchor(pixel, edgeSearchRadius);
            if (wider != StereoEdgeAnchor::None) {
                const float left = guidedNormalizedDepthAt(rawDepth,range,frame,dw,dh,width,height,float(x - edgeSearchRadius),y,true);
                const float right = guidedNormalizedDepthAt(rawDepth,range,frame,dw,dh,width,height,float(x + edgeSearchRadius),y,true);
                d = alignStereoEdgeDepth(d, left, right, disparity, wider);
            }
        }
    }
    depths[i] = d;
    shifts[i] = comfortableDepthOffset(d - focus, disparity) * disparity;
}
__global__ void stabilizeSharedDisparityVertically(const unsigned char* frame,const float* rawSharedDepth,
    float* depths,float* shifts,int width,int height,float focus,float disparity) {
    const int i=blockIdx.x*blockDim.x+threadIdx.x;
    if(i>=width*height) return;
    const int x=i%width,y=i/width;
    float d=rawSharedDepth[i];
    if(disparity>=4.0f && y>0 && y<height-1) {
        const size_t cOff=size_t(i)*3,uOff=size_t(i-width)*3,dOff=size_t(i+width)*3;
        auto colorDistSq=[&](size_t o1,size_t o2){
            const float db=float(frame[o1])-float(frame[o2]);
            const float dg=float(frame[o1+1])-float(frame[o2+1]);
            const float dr=float(frame[o1+2])-float(frame[o2+2]);
            return (db*db+dg*dg+dr*dr)*(1.0f/3.0f);
        };
        const float wu=__expf(-colorDistSq(cOff,uOff)*0.0020f);
        const float wd=__expf(-colorDistSq(cOff,dOff)*0.0020f);
        d=(d+wu*rawSharedDepth[i-width]+wd*rawSharedDepth[i+width])/(1.0f+wu+wd);
    }
    depths[i]=d;
    shifts[i]=comfortableDepthOffset(d-focus, disparity)*disparity;
}
__global__ void decombStereoEyes(const unsigned char* eyes,const float* z,const float* weights,
    unsigned char* outEyes,int width,int height,bool backgroundFill2d,bool softenFringe) {
    const size_t idx=size_t(blockIdx.x)*blockDim.x+threadIdx.x;
    const size_t eyePixels=size_t(width)*height;
    if(idx>=eyePixels*2) return;
    const int eye=int(idx/eyePixels);
    const size_t local=idx%eyePixels;
    const int x=int(local%width),y=int(local/width);
    const unsigned char* center=eyes+idx*3;
    unsigned char* dst=outEyes+idx*3;
    if(y==0 || y==height-1) {
        dst[0]=center[0];dst[1]=center[1];dst[2]=center[2];return;
    }
    const size_t rowBase=size_t(eye*height+y)*width;
    if(backgroundFill2d && fillBackgroundPixel2D(eyes+size_t(eye)*width*height*3,z+size_t(eye)*width*height,
        weights+size_t(eye)*width*height*2,width,height,width*2,x,y,dst))return;
    if(softenFringe && softenDisocclusionFringe(eyes+size_t(eye)*eyePixels*3,
        z+size_t(eye)*eyePixels,weights+size_t(eye)*eyePixels*2,width,height,width*2,x,y,dst))return;
    const float w=weights[rowBase*2+x];
    const float zc=z[rowBase+x];
    const float zl=x>0?z[rowBase+x-1]:zc;
    const float zr=x+1<width?z[rowBase+x+1]:zc;
    if(w<0.99f) {
        const float kTap[5]={1.0f,4.0f,6.0f,4.0f,1.0f};
        float sum[3]={0,0,0},total=0;
        for(int dy=-2;dy<=2;++dy) {
            const int ny=min(max(y+dy,0),height-1);
            const size_t nRow=size_t(eye*height+ny)*width;
            if(fabsf(z[nRow+x]-zc)>0.04f) continue;
            const float kw=kTap[dy+2]*(weights[nRow*2+x]>=0.5f?1.5f:1.0f);
            const unsigned char* np=eyes+(nRow+x)*3;
            sum[0]+=kw*np[0];sum[1]+=kw*np[1];sum[2]+=kw*np[2];
            total+=kw;
        }
        if(total>0.0f) {
            const float blend=clampFloat(1.0f-w,0.0f,1.0f);
            for(int c=0;c<3;++c) {
                const float smoothed=sum[c]/total;
                dst[c]=(unsigned char)fminf(255.0f,fmaxf(0.0f,floorf(center[c]+blend*(smoothed-center[c])+0.5f)));
            }
            return;
        }
    }
    if(w>=0.99f && fabsf(zc-zl)<=0.04f && fabsf(zc-zr)<=0.04f) {
        dst[0]=center[0];dst[1]=center[1];dst[2]=center[2];return;
    }
    const unsigned char* up=eyes+(idx-width)*3;
    const unsigned char* down=eyes+(idx+width)*3;
    const int udDist=stereoPixelDistance(up,down);
    unsigned char avg[3]={(unsigned char)((int(up[0])+down[0]+1)>>1),
        (unsigned char)((int(up[1])+down[1]+1)>>1),(unsigned char)((int(up[2])+down[2]+1)>>1)};
    const int cDist=stereoPixelDistance(center,avg);
    if(udDist<=48 && cDist>22) {
        const float alpha=w<=0.0f?0.85f:0.65f;
        for(int c=0;c<3;++c) dst[c]=(unsigned char)fminf(255.0f,fmaxf(0.0f,
            floorf(float(center[c])+alpha*(float(avg[c])-float(center[c]))+0.5f)));
    } else {
        dst[0]=center[0];dst[1]=center[1];dst[2]=center[2];
    }
}
__global__ void projectRows(const unsigned char* frame,const float* shifts,const float* depth,
 float* z,float* weights,float* colors,unsigned char* eyes,int width,int height,int fillOffset) {
 const int row=blockIdx.x*blockDim.x+threadIdx.x;if(row>=height*2) return;
 const int y=row%height;const size_t offset=size_t(row)*width;
 projectStereoRow(frame+size_t(y)*width*3,shifts+size_t(y)*width,depth+size_t(y)*width,width,row>=height,
    z+offset,weights+offset*2,colors+offset*3,eyes+offset*3,fillOffset);
}
__global__ void packEyes(const unsigned char* eyes,unsigned char* output,int width,int height,
 int outWidth,int outHeight,int mode,bool swap) {
 const size_t i=size_t(blockIdx.x)*blockDim.x+threadIdx.x;if(i>=size_t(outWidth)*outHeight) return;
 const int x=i%outWidth,y=i/outWidth;
 const int first=swap?0:1,second=1-first;
 if(mode==int(OutputMode::Anaglyph)) {
  for(int c=0;c<3;++c) output[i*3+c]=eyes[(size_t((c==2?first:second)*height+y)*width+x)*3+c];
  return;
 }
 const bool tab=mode==int(OutputMode::TopAndBottom) || mode==int(OutputMode::FullTopAndBottom);
 const int ew=mode==int(OutputMode::HalfSbs)?outWidth/2:width;
 const int eh=tab?outHeight/2:height;
 const int eye=tab?(y<eh?first:second):(x<ew?first:second);
 const int lx=tab?x:x%ew,ly=tab?y%eh:y;
 if(ew==width && eh==height) {
  const size_t source=(size_t(eye*height+ly)*width+lx)*3;
  for(int c=0;c<3;++c) output[i*3+c]=eyes[source+c];
  return;
 }
 const float x0=float(lx)*width/ew,x1=float(lx+1)*width/ew;
 const float y0=float(ly)*height/eh,y1=float(ly+1)*height/eh;
 for(int c=0;c<3;++c) {
  float sum=0,weight=0;
  for(int sy=int(floorf(y0));sy<int(ceilf(y1));++sy)
   for(int sx=int(floorf(x0));sx<int(ceilf(x1));++sx) {
    const float w=fmaxf(0,fminf(x1,float(sx+1))-fmaxf(x0,float(sx))) *
        fmaxf(0,fminf(y1,float(sy+1))-fmaxf(y0,float(sy)));
    if(sx<width && sy<height) {sum+=w*eyes[(size_t(eye*height+sy)*width+sx)*3+c];weight+=w;}
   }
  output[i*3+c]=(unsigned char)floorf(sum/fmaxf(weight,1e-6f)+0.5f);
 }
}

__global__ void renderKernel(const unsigned char* frame,
                             const float* sharedShift,
                             const float* rawDepth,
                             const float* minMax,
                             unsigned char* output,
                             const int frameWidth,
                             const int frameHeight,
                             const int depthWidth,
                             const int depthHeight,
                             const int outputWidth,
                             const int outputHeight,
                             const int mode,
                             const float focusDepth,
                             const float maxDisparity,
                             const int iterations,
                             const bool swapEyes) {
    const size_t pixelIndex = static_cast<size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    const size_t pixelCount = static_cast<size_t>(outputWidth) * outputHeight;
    if (pixelIndex >= pixelCount) {
        return;
    }

    const int outX = static_cast<int>(pixelIndex % outputWidth);
    const int y = static_cast<int>(pixelIndex / outputWidth);
    // For SBS/TAB use source-eye coordinates rather than output layout coordinates.


    if (mode == static_cast<int>(OutputMode::DepthMap)) {
        float depth = guidedNormalizedDepthAt(rawDepth,minMax,frame,depthWidth,depthHeight,
            frameWidth,frameHeight,static_cast<float>(outX),y,true);
        
        const unsigned char val = static_cast<unsigned char>(__float2int_rn(depth * 255.0f));
        const size_t outputOffset = pixelIndex * 3;
        output[outputOffset] = val;
        output[outputOffset + 1] = val;
        output[outputOffset + 2] = val;
        return;
    }

}

} // namespace

cv::Mat renderStereoCuda(const cv::Mat& bgrFrame,
                        const cv::Mat& rawDepth,
                        const DibrParameters& parameters,
                        const OutputMode mode) {
    if (bgrFrame.empty() || bgrFrame.type() != CV_8UC3) {
        throw std::invalid_argument("CUDA rendering input must be non-empty 8-bit BGR image.");
    }
    if (rawDepth.empty() || rawDepth.type() != CV_32FC1) {
        throw std::invalid_argument("CUDA rendering depth must be non-empty CV_32FC1 matrix.");
    }
    if (!std::isfinite(parameters.maxDisparity) || parameters.maxDisparity < 0.0f ||
        !std::isfinite(parameters.focusDepth) || parameters.focusDepth < 0.0f ||
        parameters.focusDepth > 1.0f || parameters.inverseIterations < 1) {
        throw std::invalid_argument("Invalid DIBR parameters.");
    }

    if (!parameters.temporalWeights.empty() &&
        (parameters.temporalWeights.type() != CV_32FC1 || parameters.temporalWeights.size() != rawDepth.size()))
        throw std::invalid_argument("Temporal weights must match raw depth dimensions and type");
    const cv::Mat frame = bgrFrame.isContinuous() ? bgrFrame : bgrFrame.clone();
    const cv::Mat depth = rawDepth.isContinuous() ? rawDepth : rawDepth.clone();
    const int width = frame.cols;
    const int height = frame.rows;
    const int depthWidth = depth.cols;
    const int depthHeight = depth.rows;
    const size_t frameBytes = frame.total() * frame.elemSize();
    const size_t depthValues = depth.total();
    const size_t partialValues = std::max<size_t>(
        1, (depthValues + kThreadsPerBlock - 1) / kThreadsPerBlock);
    const int eyeWidth = std::max(1, width / 2);
    const int outputWidth = (mode == OutputMode::Anaglyph || mode == OutputMode::DepthMap ||
                             mode == OutputMode::TopAndBottom || mode == OutputMode::FullTopAndBottom)
        ? width
        : 2 * (mode == OutputMode::HalfSbs ? eyeWidth : width);
    const int outputHeight = mode==OutputMode::FullTopAndBottom ? height*2 : mode==OutputMode::TopAndBottom ? 2*std::max(1,height/2) : height;
    const size_t outputBytes = static_cast<size_t>(outputWidth) * outputHeight * 3;

    DeviceScratch& scratch = g_cudaScratch;
    if (parameters.resetTemporal || scratch.historyDepthWidth != depthWidth ||
        scratch.historyDepthHeight != depthHeight) scratch.resetHistory();
    scratch.historyDepthWidth = depthWidth;
    scratch.historyDepthHeight = depthHeight;
    scratch.reserve(frameBytes, depthValues, partialValues, outputBytes);
    if (!scratch.stream) checkCuda(cudaStreamCreateWithFlags(&scratch.stream, cudaStreamNonBlocking),
        "Create independent CUDA render stream");
    const auto stream = scratch.stream;
    const float fixedRange[2] = {0,1};
    cv::Mat weights;
    cv::Mat rendered(outputHeight, outputWidth, CV_8UC3);
    // Keep host upload storage alive even if a later CUDA operation throws.
    struct CompletionGuard { cudaStream_t stream; ~CompletionGuard() { cudaStreamSynchronize(stream); } } completion{stream};
    checkCuda(cudaMemcpyAsync(scratch.frame, frame.data, frameBytes, cudaMemcpyHostToDevice, stream),
              "Copy video frame to CUDA device");
    checkCuda(cudaMemcpyAsync(scratch.rawDepth, depth.ptr<float>(), depthValues * sizeof(float),
                         cudaMemcpyHostToDevice, stream),
              "Copy depth map to CUDA device");

    const int reductionBlocks = static_cast<int>(partialValues);
    reduceMinMaxKernel<<<reductionBlocks, kThreadsPerBlock,
                         2 * kThreadsPerBlock * sizeof(float), stream>>>(
        scratch.rawDepth, depthValues, scratch.partialMin, scratch.partialMax);
    checkCuda(cudaGetLastError(), "Launch CUDA depth reduction");
    finishMinMaxKernel<<<1, kThreadsPerBlock, 2 * kThreadsPerBlock * sizeof(float), stream>>>(
        scratch.partialMin, scratch.partialMax, partialValues, scratch.minMax);
    checkCuda(cudaGetLastError(), "Launch CUDA depth summary");

    if(parameters.depthNormalized) {
        checkCuda(cudaMemcpyAsync(scratch.minMax,fixedRange,sizeof(fixedRange),cudaMemcpyHostToDevice, stream),"Set anchored depth range");
    }
    // 1. Anti-flicker temporal range smoothing
    const float alpha = parameters.enableTemporalSmoothing ? parameters.temporalAlpha : 0.0f;
    if (parameters.depthUpdated || !scratch.hasHistory) {
        applyTemporalMinMaxKernel<<<1, 1, 0, stream>>>(
            scratch.minMax, scratch.smoothedMinMax, alpha, scratch.hasHistory);
    }
    checkCuda(cudaGetLastError(), "Launch temporal minMax smoothing");

    // 2. Anti-jitter temporal depth map blending
    const int depthBlocks = static_cast<int>((depthValues + kThreadsPerBlock - 1) / kThreadsPerBlock);
    if (parameters.enableTemporalSmoothing) {
        weights = parameters.temporalWeights.empty()
            ? cv::Mat(depth.size(), CV_32FC1, cv::Scalar(0.30f))
            : (parameters.temporalWeights.isContinuous()
                ? parameters.temporalWeights : parameters.temporalWeights.clone());
        checkCuda(cudaMemcpyAsync(scratch.temporalWeights, weights.ptr<float>(),
            depthValues * sizeof(float), cudaMemcpyHostToDevice, stream), "Copy motion weights");
    } else {
        checkCuda(cudaMemsetAsync(scratch.temporalWeights, 0, depthValues * sizeof(float), stream),
                  "Clear motion weights");
    }
    blendDepthKernel<<<depthBlocks, kThreadsPerBlock, 0, stream>>>(
        scratch.rawDepth, scratch.prevDepth, depthValues, scratch.temporalWeights, scratch.hasHistory, parameters.depthUpdated);
    checkCuda(cudaGetLastError(), "Launch temporal depth blending");
    scratch.hasHistory = true;

    const size_t outputPixels = static_cast<size_t>(outputWidth) * outputHeight;
    const int renderBlocks = static_cast<int>(
        (outputPixels + kThreadsPerBlock - 1) / kThreadsPerBlock);
    const int frameBlocks = static_cast<int>((frame.total()+kThreadsPerBlock-1)/kThreadsPerBlock);
    prepareSharedDisparity<<<frameBlocks,kThreadsPerBlock,0,stream>>>(
        scratch.frame,scratch.rawDepth,scratch.smoothedMinMax,scratch.zBuffer,scratch.sharedShift,
        width,height,depthWidth,depthHeight,parameters.focusDepth,parameters.maxDisparity,
        stereoEdgeSearchRadius(width, depthWidth));
    checkCuda(cudaGetLastError(),"Prepare shared binocular disparity");
    stabilizeSharedDisparityVertically<<<frameBlocks,kThreadsPerBlock,0,stream>>>(
        scratch.frame,scratch.zBuffer,scratch.sharedDepth,scratch.sharedShift,
        width,height,parameters.focusDepth,parameters.maxDisparity);
    checkCuda(cudaGetLastError(),"Stabilize shared disparity vertically");
    if(mode==OutputMode::DepthMap) {
    renderKernel<<<renderBlocks, kThreadsPerBlock, 0, stream>>>(
        scratch.frame,
        scratch.sharedShift,
        scratch.rawDepth, scratch.smoothedMinMax, scratch.output,
        width, height, depthWidth, depthHeight, outputWidth, outputHeight,
        static_cast<int>(mode), parameters.focusDepth, parameters.maxDisparity,
        std::clamp(parameters.inverseIterations, 1, 8),
        
        parameters.swapEyes);
    checkCuda(cudaGetLastError(), "Launch CUDA DIBR render");

    } else {
        projectRows<<<(height*2+127)/128,128,0,stream>>>(scratch.frame,scratch.sharedShift,scratch.sharedDepth,
            scratch.zBuffer,scratch.splatWeights,scratch.splatColors,scratch.eyes,width,height,parameters.occlusionFillOffsetPixels);
        checkCuda(cudaGetLastError(),"Project visible stereo layers");
        const unsigned char* packSource=scratch.eyes;
        if(parameters.maxDisparity>=4.0f) {
            unsigned char* decombedEyes=reinterpret_cast<unsigned char*>(scratch.splatColors);
            const int eyeBlocks=static_cast<int>((frame.total()*2+kThreadsPerBlock-1)/kThreadsPerBlock);
            decombStereoEyes<<<eyeBlocks,kThreadsPerBlock,0,stream>>>(
                scratch.eyes,scratch.zBuffer,scratch.splatWeights,decombedEyes,width,height,
                parameters.backgroundFill2d,parameters.backgroundFill2d && parameters.maxDisparity>=16.0f);
            checkCuda(cudaGetLastError(),"Decomb stereo eye edges");
            packSource=decombedEyes;
        }
        packEyes<<<renderBlocks,kThreadsPerBlock,0,stream>>>(packSource,scratch.output,width,height,outputWidth,
            outputHeight,int(mode),parameters.swapEyes);
        checkCuda(cudaGetLastError(),"Pack stereo with area antialiasing");
    }
    // Historical RGB cannot fill disocclusions safely without motion alignment.
    scratch.hasHistory = true;

    checkCuda(cudaMemcpyAsync(rendered.data, scratch.output, outputBytes, cudaMemcpyDeviceToHost, stream),
              "Copy CUDA render result to host");
    checkCuda(cudaStreamSynchronize(stream), "Complete independent CUDA render stream");
    return rendered;
}

void resetCudaTemporalState() {
    g_cudaScratch.resetHistory();
}

extern "C" __declspec(dllexport) int ParallaxRenderCudaOnDevice(const cv::Mat* frame, const cv::Mat* depth,
    const DibrParameters* parameters, int mode, cv::Mat* output, int device) {
    try { checkCuda(cudaSetDevice(device), "Select rendering GPU"); *output = renderStereoCuda(*frame, *depth, *parameters, static_cast<OutputMode>(mode)); return 1; }
    catch (...) { return 0; }
}
// Preserve the original ABI for existing diagnostics and renderer checks.
extern "C" __declspec(dllexport) int ParallaxRenderCuda(const cv::Mat* frame,const cv::Mat* depth,
    const DibrParameters* parameters,int mode,cv::Mat* output){
    return ParallaxRenderCudaOnDevice(frame,depth,parameters,mode,output,0);
}
extern "C" __declspec(dllexport) void ParallaxResetCuda() { resetCudaTemporalState(); }

} // namespace parallaxrt
