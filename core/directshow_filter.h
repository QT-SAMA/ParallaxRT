#include "core/shutter_presenter.h"
#include "core/video_super_resolution.h"
#include "core/shutter_output.h"
#pragma once

#include "core/depth_estimator.h"
#include "core/async_depth_model.h"
#include "core/depth_motion.h"
#include "core/resolution_policy.h"
#include "core/dibr_renderer.h"
#include "core/filter_config.h"
#include "core/export_launch.h"
#include "core/application_launch.h"
#include "core/filter_identity.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <deque>
#include <string>
#include <vector>

#include <windows.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <initguid.h>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

namespace parallaxrt {

class ParallaxRTTransformFilter;

// Input pin
class ParallaxRTInputPin : public IPin, public IMemInputPin {
public:
    ParallaxRTInputPin(ParallaxRTTransformFilter* filter);
    virtual ~ParallaxRTInputPin();

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // IPin
    STDMETHODIMP Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override;
    STDMETHODIMP ReceiveConnection(IPin* pConnector, const AM_MEDIA_TYPE* pmt) override;
    STDMETHODIMP Disconnect() override;
    STDMETHODIMP ConnectedTo(IPin** pPin) override;
    STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* pmt) override;
    STDMETHODIMP QueryPinInfo(PIN_INFO* pInfo) override;
    STDMETHODIMP QueryDirection(PIN_DIRECTION* pPinDir) override;
    STDMETHODIMP QueryId(LPWSTR* Id) override;
    STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* pmt) override;
    STDMETHODIMP EnumMediaTypes(IEnumMediaTypes** ppEnum) override;
    STDMETHODIMP QueryInternalConnections(IPin** apPin, ULONG* nPin) override;
    STDMETHODIMP EndOfStream() override;
    STDMETHODIMP BeginFlush() override;
    STDMETHODIMP EndFlush() override;
    STDMETHODIMP NewSegment(REFERENCE_TIME tStart, REFERENCE_TIME tStop, double dRate) override;

    // IMemInputPin
    STDMETHODIMP GetAllocator(IMemAllocator** ppAllocator) override;
    STDMETHODIMP NotifyAllocator(IMemAllocator* pAllocator, BOOL bReadOnly) override;
    STDMETHODIMP GetAllocatorRequirements(ALLOCATOR_PROPERTIES* pProps) override;
    STDMETHODIMP Receive(IMediaSample* pSample) override;
    STDMETHODIMP ReceiveMultiple(IMediaSample** pSamples, long nSamples, long* nSamplesProcessed) override;
    STDMETHODIMP ReceiveCanBlock() override;

    IPin* connectedPin() const { return connectedPin_; }
    const AM_MEDIA_TYPE& currentMediaType() const { return mediaType_; }
    void updateMediaType(const AM_MEDIA_TYPE* pmt);

private:
    ParallaxRTTransformFilter* filter_;
    std::atomic_long refCount_{1};
    IPin* connectedPin_ = nullptr;
    IMemAllocator* allocator_ = nullptr;
    AM_MEDIA_TYPE mediaType_{};
};

// Output pin
class ParallaxRTOutputPin : public IPin {
public:
    ParallaxRTOutputPin(ParallaxRTTransformFilter* filter);
    virtual ~ParallaxRTOutputPin();

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // IPin
    STDMETHODIMP Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override;
    STDMETHODIMP ReceiveConnection(IPin* pConnector, const AM_MEDIA_TYPE* pmt) override;
    STDMETHODIMP Disconnect() override;
    STDMETHODIMP ConnectedTo(IPin** pPin) override;
    STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* pmt) override;
    STDMETHODIMP QueryPinInfo(PIN_INFO* pInfo) override;
    STDMETHODIMP QueryDirection(PIN_DIRECTION* pPinDir) override;
    STDMETHODIMP QueryId(LPWSTR* Id) override;
    STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* pmt) override;
    STDMETHODIMP EnumMediaTypes(IEnumMediaTypes** ppEnum) override;
    STDMETHODIMP QueryInternalConnections(IPin** apPin, ULONG* nPin) override;
    STDMETHODIMP EndOfStream() override;
    STDMETHODIMP BeginFlush() override;
    STDMETHODIMP EndFlush() override;
    STDMETHODIMP NewSegment(REFERENCE_TIME tStart, REFERENCE_TIME tStop, double dRate) override;

    HRESULT deliver(IMediaSample* pSample, bool asynchronous = false);
    HRESULT submitShutterPair(const cv::Mat& pair, REFERENCE_TIME start, REFERENCE_TIME end);
    HRESULT paceShutterSource(REFERENCE_TIME end);
    void shutterPlayback(bool playing);
    bool synchronousLayoutPending() const { return typeChanged_; }
    double shutterFps() const { return shutterFps_.load(); }
    HRESULT decideAllocator(IMemInputPin* pPin, IMemAllocator** ppAlloc, bool reserveStereo = true);
    HRESULT refreshLayout();
    void adoptSampleLayout(IMediaSample* sample);

    IPin* connectedPin() const { return connectedPin_; }
    IMemInputPin* inputPin() const { return inputPin_; }
    IMemAllocator* allocator() const { return allocator_; }
    const AM_MEDIA_TYPE& currentMediaType() const { return mediaType_; }

private:
    std::thread deliveryThread_;
    std::mutex deliveryMutex_;
    std::condition_variable deliveryCv_;
    std::deque<IMediaSample*> deliveryQueue_;
    bool deliveryAlive_=true,deliveryFlushing_=false,deliveryActive_=false;
    HRESULT deliveryError_=S_OK;
    struct ShutterPair {
        std::vector<unsigned char> eyes[2];
        REFERENCE_TIME start=0,end=0;
        uint64_t serial=0;
    };
    std::deque<std::shared_ptr<const ShutterPair>> shutterPairs_;
    std::shared_ptr<const ShutterPair> shutterCurrent_;
    int64_t shutterTick_=0;
    uint64_t shutterGeneration_=0,shutterSerial_=0;
    bool shutterPlaying_=false,shutterEos_=false;
    std::atomic<double> shutterFps_{0},shutterMaxGap_{0};
    std::atomic<unsigned> shutterCachedFrames_{0};
    std::atomic<REFERENCE_TIME> shutterStatsPts_{0};
    std::atomic_bool shutterStatsPending_{false};
    void repeatShutterFrame();
    void deliveryLoop();
    void drainDelivery();
    ParallaxRTTransformFilter* filter_;
    std::atomic_long refCount_{1};
    IPin* connectedPin_ = nullptr;
    IMemInputPin* inputPin_ = nullptr;
    IMemAllocator* allocator_ = nullptr;
    AM_MEDIA_TYPE mediaType_{};
    bool typeChanged_ = false;
    bool downstreamAllocator_ = false;
    AM_MEDIA_TYPE previousLayout_{};
    int rejectedWidth_ = 0, rejectedHeight_ = 0;
};

// Main Filter
class ParallaxRTTransformFilter : public IBaseFilter {
public:
    ParallaxRTTransformFilter();
    virtual ~ParallaxRTTransformFilter();

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // IPersist
    STDMETHODIMP GetClassID(CLSID* pClassID) override;

    // IMediaFilter
    STDMETHODIMP Stop() override;
    STDMETHODIMP Pause() override;
    STDMETHODIMP Run(REFERENCE_TIME tStart) override;
    STDMETHODIMP GetState(DWORD dwMilliSecsTimeout, FILTER_STATE* State) override;
    STDMETHODIMP SetSyncSource(IReferenceClock* pClock) override;
    STDMETHODIMP GetSyncSource(IReferenceClock** pClock) override;

    // IBaseFilter
    STDMETHODIMP EnumPins(IEnumPins** ppEnum) override;
    STDMETHODIMP FindPin(LPCWSTR Id, IPin** ppPin) override;
    STDMETHODIMP QueryFilterInfo(FILTER_INFO* pInfo) override;
    STDMETHODIMP JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) override;
    STDMETHODIMP QueryVendorInfo(LPWSTR* pVendorInfo) override;

    // Transform processing
    HRESULT processSample(IMediaSample* pSample);
    bool playbackTime(REFERENCE_TIME& time) {
        IReferenceClock* clock=nullptr;
        if(FAILED(GetSyncSource(&clock)) || !clock) return false;
        REFERENCE_TIME now=0; const auto hr=clock->GetTime(&now); clock->Release();
        time=now-runStart_.load(); return SUCCEEDED(hr);
    }
    void stopHardwareSync() { serialWanted_.store(false); }
    void requestTemporalReset() { temporalGeneration_.fetch_add(1); }
    HRESULT checkInputType(const AM_MEDIA_TYPE* pmt);
    HRESULT checkTransform(const AM_MEDIA_TYPE* mtIn, const AM_MEDIA_TYPE* mtOut);
    HRESULT getMediaType(int iPosition, AM_MEDIA_TYPE* pmt);

    ParallaxRTInputPin* inputPin() { return inputPin_; }
    ParallaxRTOutputPin* outputPin() { return outputPin_; }

private:
    cv::Mat diagnosticRenderCache_,diagnosticFrozen_,diagnosticPatterns_[2],diagnosticSubmitted_;
    std::chrono::steady_clock::time_point diagnosticPatternEpoch_{};
    std::chrono::steady_clock::time_point diagnosticRenderTime_{};
    int diagnosticRenderEpoch_=-1,diagnosticRenderRate_=-1,diagnosticRenderBackend_=-1;
    int diagnosticMode_=-1;
    void ensureAIModelLoaded(int modelSelection, int aiResolution);
    std::filesystem::path locateDepthModel(const wchar_t* preferredFileName);
    void updateSerialSync(bool enabled, int comPort);
    void sendSerialSyncMarker(uint8_t marker);
    bool sendSerialPhase(int32_t offsetUs);

    std::atomic_long refCount_{1};
    std::atomic<FILTER_STATE> state_{State_Stopped};
    std::atomic<REFERENCE_TIME> runStart_{0};
    std::mutex serialMutex_;
    VideoSuperResolution superResolution_;
    ShutterPresenter nativeLeft_,nativeRight_;
    std::atomic<bool> serialRunning_{true},serialWanted_{false};
    std::thread serialThread_;
    void serialControlLoop();
    REFERENCE_TIME shutterFallbackTime_=0;
    ShutterSurfaceCache eyeSurfaces_[2];
    IReferenceClock* clock_ = nullptr;
    IFilterGraph* graph_ = nullptr;
    std::wstring filterName_ = L"ParallaxRT Real-time AI 3D Filter";

    ParallaxRTInputPin* inputPin_ = nullptr;
    ParallaxRTOutputPin* outputPin_ = nullptr;

    std::mutex processMutex_;
    // Retain in-flight sessions while downloaded models/providers replace them.
    std::shared_ptr<DepthEstimator> estimator_;
    std::unique_ptr<AsyncDepthModel> modelLoad_;
    int pendingInferenceResolution_=-1;
    int pendingModelSelection_=-1,pendingAcceleration_=-1;
    int loadedModelSelection_ = -1;
    int loadedAcceleration_ = -1;
    int loadedAiResolution_ = -1;
    int loadedInferenceResolution_ = -1;
    int lastLoadedConfigEpoch_ = -1;
    std::chrono::steady_clock::time_point lastModelLoadTime_{};
    cv::Mat cachedRawDepth_;
    cv::Mat previewDepthHistory_;
    std::chrono::steady_clock::time_point previewDepthTime_{};
    cv::Mat cachedDepthGuide_, previousMotionGuide_;

    DepthMismatchGuard mismatchGuard_;
    cv::Mat stabilizedCachedDepth_;
    size_t stabilizedDepthFrame_ = static_cast<size_t>(-1);
    bool lastBackgroundEnabled_ = true;
    std::chrono::steady_clock::time_point cachedDepthTime_{};
    double cachedInferenceMs_ = 0.0;
    size_t cachedDepthFrame_ = 0;
    std::atomic_uint64_t temporalGeneration_{0};
    uint64_t appliedTemporalGeneration_ = 0;
    bool lastShutterActive_ = false;
    bool resetTemporalOnRender_ = true;
    std::chrono::steady_clock::time_point disparityRampStart_{};
    size_t frameCount_ = 0;

    struct DepthJob {
        cv::Mat rgb, guide, depth;
        std::shared_ptr<DepthEstimator> session;
        size_t frame = 0;
        uint64_t generation = 0;
        std::chrono::steady_clock::time_point arrival{};
        double inferenceMs = 0;
        int performance = 0;
        double frameMs = 41.667, motion = 0;
        bool stabilize = true, faceEnhancement = false, rawComparison = false;
    };
    std::thread aiThread_;
    std::mutex aiMutex_;
    std::condition_variable aiCv_;
    bool aiRunning_ = true, aiPending_ = false, aiResultReady_ = false;
    DepthJob pendingDepth_, completedDepth_;
    std::atomic<double> videoWorkMs_{0}, playbackRatio_{1}, depthUpdateHz_{0};
    std::chrono::steady_clock::time_point previousDelivery_{};
    void aiInferenceLoop();

    std::chrono::steady_clock::time_point lastFpsTime_{};
    size_t fpsFrameCount_ = 0;
    double currentFps_ = 0.0;
    AutoResolution autoResolution_;
    int processingOption_=-1,processingWidth_=0,processingHeight_=0;
    std::chrono::steady_clock::time_point lastProcessingOutput_{};

    CRITICAL_SECTION filterLock_;

    HANDLE syncSerialPort_ = INVALID_HANDLE_VALUE;
    int currentComPort_ = -1;
    std::atomic<int> lastSentPhaseUs_{INT_MIN};
    ULONGLONG serialRetryAt_=0;
};

} // namespace parallaxrt
