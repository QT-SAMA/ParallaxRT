#include "core/filter_diagnostic.h"
#include "diagnostics/diagnostics.h"
#include "core/depth_motion.h"
#include "core/directshow_filter.h"
#include "core/model_manager.h"
#include "core/stereo_connection.h"
#include "core/rgb_surface_layout.h"
#include "core/shutter_output.h"
#include "core/optical_present_state.h"
#include "core/depth_schedule.h"
#include <new>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace parallaxrt {

static void FilterLog(const char* fmt, ...) {
    // Keep startup, negotiation, and failure events in the support log.
    constexpr const char* verbose[] = {"Shutter repeat output", "Output worker cadence", "Output worker downstream stall", "Worker depth refinement:", "Depth schedule:", "ESP32 status:", "processSample frame", "Diagnostic mode=", "Async guarded depth:", "Render budget:", "Output allocator stall:", "Output budget:", "Downstream delivery:", "Playback cadence", "Joining ", "Serial worker joined", "Inference worker joined", "ParallaxRTTransformFilter::JoinFilterGraph:"};
    for (const char* prefix : verbose) if (strncmp(fmt, prefix, strlen(prefix)) == 0) return;
    char summary[8192]{};va_list values;va_start(values,fmt);_vsnprintf_s(summary,sizeof(summary),_TRUNCATE,fmt,values);va_end(values);
    diagnostics::log("filter",summary);
}

// Enumerator for pins
class EnumPinsImpl : public IEnumPins {
public:
    EnumPinsImpl(IPin* pin1, IPin* pin2) : pin1_(pin1), pin2_(pin2) {
        if (pin1_) pin1_->AddRef();
        if (pin2_) pin2_->AddRef();
    }
    virtual ~EnumPinsImpl() {
        if (pin1_) pin1_->Release();
        if (pin2_) pin2_->Release();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumPins) {
            *ppv = static_cast<IEnumPins*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refCount_; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG u = --refCount_;
        if (u == 0) delete this;
        return u;
    }

    STDMETHODIMP Next(ULONG cPins, IPin** ppPins, ULONG* pcFetched) override {

        if (!ppPins) return E_POINTER;
        ULONG fetched = 0;
        while (fetched < cPins && index_ < 2) {
            IPin* p = (index_ == 0) ? pin1_ : pin2_;
            if (p) {
                ppPins[fetched] = p;
                p->AddRef();
                fetched++;
            }
            index_++;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cPins) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG cPins) override {
        index_ += cPins;
        return (index_ <= 2) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Reset() override {
        index_ = 0;
        return S_OK;
    }
    STDMETHODIMP Clone(IEnumPins** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        auto* e = new EnumPinsImpl(pin1_, pin2_);
        e->index_ = index_;
        *ppEnum = e;
        return S_OK;
    }

private:
    std::atomic_long refCount_{1};
    IPin* pin1_ = nullptr;
    IPin* pin2_ = nullptr;
    ULONG index_ = 0;
};

// Helper struct and functions to safely parse and copy video formats (VideoInfo & VideoInfo2)
struct VideoFormatInfo {
    int width = 0;
    int height = 0;
    int surfaceWidth = 0;
    int surfaceHeight = 0;
    int bpp = 0;
    REFERENCE_TIME avgTimePerFrame = 166666; // default 60fps
    DWORD compression = 0;
    bool isTopDown = false;
};

static bool extractVideoFormatInfo(const AM_MEDIA_TYPE& mt, VideoFormatInfo& info) {
    if (mt.majortype != MEDIATYPE_Video || !mt.pbFormat) {
        return false;
    }
    
    auto parseFormat = [&](auto* vih) {
        info.surfaceWidth = vih->bmiHeader.biWidth;
        info.surfaceHeight = abs(vih->bmiHeader.biHeight);
        
        info.width = info.surfaceWidth;
        info.height = info.surfaceHeight;
        
        if (vih->rcSource.right > vih->rcSource.left) {
            info.width = vih->rcSource.right - vih->rcSource.left;
        } else if (vih->rcTarget.right > vih->rcTarget.left && vih->rcTarget.right-vih->rcTarget.left<=info.surfaceWidth) {
            info.width = vih->rcTarget.right - vih->rcTarget.left;
        }
        
        if (vih->rcSource.bottom > vih->rcSource.top) {
            info.height = vih->rcSource.bottom - vih->rcSource.top;
        } else if (vih->rcTarget.bottom > vih->rcTarget.top && vih->rcTarget.bottom-vih->rcTarget.top<=info.surfaceHeight) {
            info.height = vih->rcTarget.bottom - vih->rcTarget.top;
        }
        
        info.bpp = vih->bmiHeader.biBitCount;
        info.avgTimePerFrame = (vih->AvgTimePerFrame > 0) ? vih->AvgTimePerFrame : 166666;
        info.compression = vih->bmiHeader.biCompression;
        info.isTopDown = (vih->bmiHeader.biHeight < 0);
        return (info.width > 0 && info.height > 0 && info.width<=info.surfaceWidth && info.height<=info.surfaceHeight);
    };

    if (mt.formattype == FORMAT_VideoInfo && mt.cbFormat >= sizeof(VIDEOINFOHEADER)) {
        return parseFormat(reinterpret_cast<const VIDEOINFOHEADER*>(mt.pbFormat));
    }
    if (mt.formattype == FORMAT_VideoInfo2 && mt.cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        return parseFormat(reinterpret_cast<const VIDEOINFOHEADER2*>(mt.pbFormat));
    }
    return false;
}

static void freeMediaType(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat > 0 && mt.pbFormat) {
        CoTaskMemFree(mt.pbFormat);
        mt.pbFormat = nullptr;
    }
    if (mt.pUnk) {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
    memset(&mt, 0, sizeof(AM_MEDIA_TYPE));
}

static void freeAllocatedMediaType(AM_MEDIA_TYPE* mt) {
    if (!mt) return;
    freeMediaType(*mt);
    CoTaskMemFree(mt);
}

static bool calculateInputLayout(const AM_MEDIA_TYPE& mt,
                                 const VideoFormatInfo& info,
                                 size_t& rowStride,
                                 size_t& requiredBytes) {
    if (info.width <= 0 || info.height <= 0) return false;
    const size_t surfaceWidth = static_cast<size_t>(info.surfaceWidth > 0 ? info.surfaceWidth : info.width);
    const size_t surfaceHeight = static_cast<size_t>(info.surfaceHeight > 0 ? info.surfaceHeight : info.height);
    const DWORD fourcc = info.compression;

    if (mt.subtype == MEDIASUBTYPE_NV12_CUSTOM || fourcc == MAKEFOURCC('N','V','1','2') ||
        mt.subtype == MEDIASUBTYPE_YV12_CUSTOM || fourcc == MAKEFOURCC('Y','V','1','2')) {
        if ((info.width & 1) || (info.height & 1)) return false;
        rowStride = surfaceWidth;
        requiredBytes = surfaceWidth * surfaceHeight + (surfaceWidth * surfaceHeight) / 2;
        return true;
    }
    if (mt.subtype == MEDIASUBTYPE_YUY2_CUSTOM || fourcc == MAKEFOURCC('Y','U','Y','2')) {
        if (info.width & 1) return false;
        rowStride = surfaceWidth * 2;
        requiredBytes = rowStride * surfaceHeight;
        return true;
    }
    if (mt.subtype == MEDIASUBTYPE_RGB24 || info.bpp == 24) {
        rowStride = (surfaceWidth * 3 + 3) & ~static_cast<size_t>(3);
        requiredBytes = rowStride * surfaceHeight;
        return true;
    }
    if (mt.subtype == MEDIASUBTYPE_RGB32 || info.bpp == 32) {
        rowStride = surfaceWidth * 4;
        requiredBytes = rowStride * surfaceHeight;
        return true;
    }
    return false;
}

static bool inferUniform2xSizeMismatch(const AM_MEDIA_TYPE& mt,
                                       VideoFormatInfo& info,
                                       size_t availableBytes,
                                       size_t& rowStride,
                                       size_t& requiredBytes) {
    size_t currentStride = 0;
    size_t currentRequired = 0;
    if (!calculateInputLayout(mt, info, currentStride, currentRequired) || currentRequired == 0) {
        return false;
    }

    const double ratio = static_cast<double>(availableBytes) /
                         static_cast<double>(currentRequired);
    const int scale = (ratio >= 0.22 && ratio <= 0.30) ? 2
                    : (ratio >= 3.5 && ratio <= 4.5) ? -2 : 0;
    if (scale == 0) return false;

    VideoFormatInfo adjusted = info;
    if (scale == 2) {
        adjusted.width /= 2;
        adjusted.height /= 2;
    } else {
        if (adjusted.width > std::numeric_limits<int>::max() / 2 ||
            adjusted.height > std::numeric_limits<int>::max() / 2) return false;
        adjusted.width *= 2;
        adjusted.height *= 2;
    }

    size_t adjustedStride = 0;
    size_t adjustedRequired = 0;
    if (!calculateInputLayout(mt, adjusted, adjustedStride, adjustedRequired) ||
        availableBytes < adjustedRequired ||
        availableBytes > adjustedRequired + adjustedRequired / 5) {
        return false;
    }

    FilterLog("Correcting input media dimensions from %dx%d to %dx%d using sample length %zu (media type expected %zu)",
              info.width, info.height, adjusted.width, adjusted.height,
              availableBytes, currentRequired);
    info = adjusted;
    rowStride = adjustedStride;
    requiredBytes = adjustedRequired;
    return true;
}



static HRESULT copyMediaType(AM_MEDIA_TYPE& dst, const AM_MEDIA_TYPE& src) {
    dst = src;
    if (src.cbFormat > 0 && src.pbFormat) {
        dst.pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(src.cbFormat));
        if (!dst.pbFormat) return E_OUTOFMEMORY;
        memcpy(dst.pbFormat, src.pbFormat, src.cbFormat);
    }
    if (dst.pUnk) {
        dst.pUnk->AddRef();
    }
    return S_OK;
}

// Enumerator for Media Types
class EnumMediaTypesImpl : public IEnumMediaTypes {
public:
    EnumMediaTypesImpl(const std::vector<AM_MEDIA_TYPE>& types) {
        types_.resize(types.size());
        for (size_t i = 0; i < types.size(); ++i) {
            types_[i] = types[i];
            if (types[i].cbFormat > 0 && types[i].pbFormat) {
                types_[i].pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(types[i].cbFormat));
                if (types_[i].pbFormat) {
                    memcpy(types_[i].pbFormat, types[i].pbFormat, types[i].cbFormat);
                }
            }
        }
    }
    virtual ~EnumMediaTypesImpl() {
        for (auto& mt : types_) {
            if (mt.pbFormat) CoTaskMemFree(mt.pbFormat);
            mt.pbFormat = nullptr;
        }
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumMediaTypes) {
            *ppv = static_cast<IEnumMediaTypes*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refCount_; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG u = --refCount_;
        if (u == 0) delete this;
        return u;
    }

    STDMETHODIMP Next(ULONG cMediaTypes, AM_MEDIA_TYPE** ppMediaTypes, ULONG* pcFetched) override {

        if (!ppMediaTypes) return E_POINTER;
        ULONG fetched = 0;
        while (fetched < cMediaTypes && index_ < types_.size()) {
            ppMediaTypes[fetched] = static_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
            if (!ppMediaTypes[fetched]) break;
            *ppMediaTypes[fetched] = types_[index_];
            if (types_[index_].cbFormat > 0 && types_[index_].pbFormat) {
                ppMediaTypes[fetched]->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(types_[index_].cbFormat));
                if (ppMediaTypes[fetched]->pbFormat) {
                    memcpy(ppMediaTypes[fetched]->pbFormat, types_[index_].pbFormat, types_[index_].cbFormat);
                }
            }
            fetched++;
            index_++;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cMediaTypes) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG cMediaTypes) override {
        index_ += cMediaTypes;
        return (index_ <= types_.size()) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Reset() override {
        index_ = 0;
        return S_OK;
    }
    STDMETHODIMP Clone(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        auto* e = new EnumMediaTypesImpl(types_);
        e->index_ = index_;
        *ppEnum = e;
        return S_OK;
    }

private:
    std::atomic_long refCount_{1};
    std::vector<AM_MEDIA_TYPE> types_;
    ULONG index_ = 0;
};

// -------------------------------------------------------------
// ParallaxRTInputPin implementation
// -------------------------------------------------------------

ParallaxRTInputPin::ParallaxRTInputPin(ParallaxRTTransformFilter* filter) : filter_(filter) {
    memset(&mediaType_, 0, sizeof(mediaType_));
}

ParallaxRTInputPin::~ParallaxRTInputPin() {
    Disconnect();
}

STDMETHODIMP ParallaxRTInputPin::QueryInterface(REFIID riid, void** ppv) {

    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IPin) {
        *ppv = static_cast<IPin*>(this);
        AddRef();
        return S_OK;
    }
    if (riid == IID_IMemInputPin) {
        *ppv = static_cast<IMemInputPin*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) ParallaxRTInputPin::AddRef() { return ++refCount_; }
STDMETHODIMP_(ULONG) ParallaxRTInputPin::Release() {
    ULONG u = --refCount_;
    if (u == 0) delete this;
    return u;
}

STDMETHODIMP ParallaxRTInputPin::Connect(IPin*, const AM_MEDIA_TYPE*) {
    return E_UNEXPECTED; // input pins don't initiate Connect
}

STDMETHODIMP ParallaxRTInputPin::ReceiveConnection(IPin* pConnector, const AM_MEDIA_TYPE* pmt) {

    if (!pConnector || !pmt) return E_POINTER;
    if (connectedPin_ && connectedPin_ != pConnector) return VFW_E_ALREADY_CONNECTED;
    if (QueryAccept(pmt) != S_OK) return VFW_E_TYPE_NOT_ACCEPTED;

    if (!connectedPin_) {
        connectedPin_ = pConnector;
        connectedPin_->AddRef();
    }

    if (mediaType_.pbFormat) {
        CoTaskMemFree(mediaType_.pbFormat);
        mediaType_.pbFormat = nullptr;
    }
    copyMediaType(mediaType_, *pmt);

    VideoFormatInfo vfi;
    extractVideoFormatInfo(*pmt, vfi);
    FilterLog("InputPin::ReceiveConnection: subtype=%08X, res=%dx%d, bpp=%d, fourcc=0x%08X",
              pmt->subtype.Data1, vfi.width, vfi.height, vfi.bpp, vfi.compression);

    return S_OK;
}

void ParallaxRTInputPin::updateMediaType(const AM_MEDIA_TYPE* pmt) {
    if (!pmt) return;
    if (mediaType_.pbFormat) {
        CoTaskMemFree(mediaType_.pbFormat);
        mediaType_.pbFormat = nullptr;
    }
    copyMediaType(mediaType_, *pmt);
    VideoFormatInfo vfi;
    extractVideoFormatInfo(*pmt, vfi);
    FilterLog("InputPin::updateMediaType: updated res=%dx%d", vfi.width, vfi.height);
}

STDMETHODIMP ParallaxRTInputPin::Disconnect() {

    if (allocator_) {
        allocator_->Decommit();
        allocator_->Release();
        allocator_ = nullptr;
    }
    if (connectedPin_) {
        connectedPin_->Release();
        connectedPin_ = nullptr;
    }
    if (mediaType_.pbFormat) {
        CoTaskMemFree(mediaType_.pbFormat);
        mediaType_.pbFormat = nullptr;
    }
    memset(&mediaType_, 0, sizeof(mediaType_));
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::ConnectedTo(IPin** pPin) {

    if (!pPin) return E_POINTER;
    // Graph traversal can inspect the out pointer even when the pin is disconnected.
    *pPin = nullptr;
    if (!connectedPin_) return VFW_E_NOT_CONNECTED;
    *pPin = connectedPin_;
    connectedPin_->AddRef();
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::ConnectionMediaType(AM_MEDIA_TYPE* pmt) {

    if (!pmt) return E_POINTER;
    if (!connectedPin_) return VFW_E_NOT_CONNECTED;
    *pmt = mediaType_;
    if (mediaType_.cbFormat > 0 && mediaType_.pbFormat) {
        pmt->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(mediaType_.cbFormat));
        memcpy(pmt->pbFormat, mediaType_.pbFormat, mediaType_.cbFormat);
    }
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::QueryPinInfo(PIN_INFO* pInfo) {

    if (!pInfo) return E_POINTER;
    pInfo->pFilter = filter_;
    if (filter_) filter_->AddRef();
    pInfo->dir = PINDIR_INPUT;
    wcscpy_s(pInfo->achName, L"Input");
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::QueryDirection(PIN_DIRECTION* pPinDir) {

    if (!pPinDir) return E_POINTER;
    *pPinDir = PINDIR_INPUT;
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::QueryId(LPWSTR* Id) {
    if (!Id) return E_POINTER;
    *Id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(L"In")));
    wcscpy_s(*Id, 3, L"In");
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::QueryAccept(const AM_MEDIA_TYPE* pmt) {

    if (!pmt) return E_POINTER;
    if (pmt->majortype == MEDIATYPE_Video) {
        if (pmt->subtype == MEDIASUBTYPE_RGB24 || pmt->subtype == MEDIASUBTYPE_RGB32 ||
            pmt->subtype == MEDIASUBTYPE_NV12_CUSTOM || pmt->subtype == MEDIASUBTYPE_YV12_CUSTOM ||
            pmt->subtype == MEDIASUBTYPE_YUY2_CUSTOM) {
            return S_OK;
        }
        VideoFormatInfo info;
        if (extractVideoFormatInfo(*pmt, info)) {
            if (info.compression == MAKEFOURCC('N','V','1','2') ||
                info.compression == MAKEFOURCC('Y','V','1','2') ||
                info.compression == MAKEFOURCC('Y','U','Y','2') ||
                info.compression == BI_RGB) {
                return S_OK;
            }
        }
    }
    return S_FALSE;
}

STDMETHODIMP ParallaxRTInputPin::EnumMediaTypes(IEnumMediaTypes** ppEnum) {

    if (!ppEnum) return E_POINTER;
    std::vector<AM_MEDIA_TYPE> types;
    if (connectedPin_ && mediaType_.majortype == MEDIATYPE_Video) {
        types.push_back(mediaType_);
    }
    *ppEnum = new EnumMediaTypesImpl(types);
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::QueryInternalConnections(IPin**, ULONG* nPin) {
    if (!nPin) return E_POINTER;
    return E_NOTIMPL; // 1:1 transform filter standard
}

STDMETHODIMP ParallaxRTInputPin::EndOfStream() {
    filter_->stopHardwareSync();
    if (filter_->outputPin()->connectedPin()) {
        return filter_->outputPin()->EndOfStream();
    }
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::BeginFlush() {
    filter_->stopHardwareSync();
    filter_->requestTemporalReset();
    if (filter_->outputPin()->connectedPin()) {
        return filter_->outputPin()->BeginFlush();
    }
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::EndFlush() {
    if (filter_->outputPin()->connectedPin()) {
        return filter_->outputPin()->EndFlush();
    }
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::NewSegment(REFERENCE_TIME tStart, REFERENCE_TIME tStop, double dRate) {
    filter_->requestTemporalReset();
    if (filter_->outputPin()->connectedPin()) {
        return filter_->outputPin()->NewSegment(tStart, tStop, dRate);
    }
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::GetAllocator(IMemAllocator** ppAllocator) {

    if (!ppAllocator) return E_POINTER;
    if (!allocator_) {
        HRESULT hr = CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_IMemAllocator, reinterpret_cast<void**>(&allocator_));
        if (FAILED(hr)) return hr;
    }
    *ppAllocator = allocator_;
    allocator_->AddRef();
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::NotifyAllocator(IMemAllocator* pAllocator, BOOL) {

    if (allocator_) {
        allocator_->Release();
    }
    allocator_ = pAllocator;
    if (allocator_) {
        allocator_->AddRef();
    }
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::GetAllocatorRequirements(ALLOCATOR_PROPERTIES*) {
    return E_NOTIMPL;
}

STDMETHODIMP ParallaxRTInputPin::Receive(IMediaSample* pSample) {
    if (!pSample) return E_POINTER;
    return filter_->processSample(pSample);
}

STDMETHODIMP ParallaxRTInputPin::ReceiveMultiple(IMediaSample** pSamples, long nSamples, long* nSamplesProcessed) {
    if (!pSamples || !nSamplesProcessed) return E_POINTER;
    long processed = 0;
    for (long i = 0; i < nSamples; ++i) {
        if (FAILED(Receive(pSamples[i]))) break;
        processed++;
    }
    *nSamplesProcessed = processed;
    return S_OK;
}

STDMETHODIMP ParallaxRTInputPin::ReceiveCanBlock() {
    return S_OK;
}

// -------------------------------------------------------------
// ParallaxRTOutputPin implementation
// -------------------------------------------------------------

ParallaxRTOutputPin::ParallaxRTOutputPin(ParallaxRTTransformFilter* filter) : filter_(filter) {
    memset(&mediaType_, 0, sizeof(mediaType_));
    deliveryThread_=std::thread(&ParallaxRTOutputPin::deliveryLoop,this);
}

ParallaxRTOutputPin::~ParallaxRTOutputPin() {
    Disconnect();
    {std::lock_guard<std::mutex> lock(deliveryMutex_);deliveryAlive_=false;}
    deliveryCv_.notify_all();if(deliveryThread_.joinable())deliveryThread_.join();
}

STDMETHODIMP ParallaxRTOutputPin::QueryInterface(REFIID riid, void** ppv) {

    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IPin) {
        *ppv = static_cast<IPin*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) ParallaxRTOutputPin::AddRef() { return ++refCount_; }
STDMETHODIMP_(ULONG) ParallaxRTOutputPin::Release() {
    ULONG u = --refCount_;
    if (u == 0) delete this;
    return u;
}

STDMETHODIMP ParallaxRTOutputPin::Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) {

    if (!pReceivePin) return E_POINTER;
    if (connectedPin_) return VFW_E_ALREADY_CONNECTED;
    downstreamAllocator_ = false;

    VideoFormatInfo inputInfo;
    if (!extractVideoFormatInfo(filter_->inputPin()->currentMediaType(), inputInfo)) {
        FilterLog("OutputPin::Connect: refusing connection before a valid input media type is known");
        return VFW_E_NOT_CONNECTED;
    }

    if (pmt && QueryAccept(pmt) != S_OK) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }

    bool connected = false;

    // A media type enumerated before the input pin connected may contain the
    // 1920x1080 fallback dimensions. Negotiate a fresh type using the connected
    // input dimensions instead of forwarding a potentially stale downstream type.
    const int preferredIndex = (pmt && pmt->subtype == MEDIASUBTYPE_RGB24) ? 1 : 0;
    for (int attempt = 0; attempt < 4 && !connected; ++attempt) {
        const int mediaTypeIndex = (preferredIndex + attempt%2) % 2 + (attempt>=2?2:0);
        AM_MEDIA_TYPE candidateMt{};
        HRESULT hr = filter_->getMediaType(mediaTypeIndex, &candidateMt);
        if (FAILED(hr)) continue;

        VideoFormatInfo candidateInfo;
        if (!extractVideoFormatInfo(candidateMt, candidateInfo) ||
            candidateInfo.width <= 0 || candidateInfo.height <= 0) {
            freeMediaType(candidateMt);
            continue;
        }

        if(pmt){
            VideoFormatInfo offered;
            if(extractVideoFormatInfo(*pmt,offered))FilterLog("Renderer proposal: visible=%dx%d storage=%dx%d RGB%d",offered.width,offered.height,offered.surfaceWidth,offered.surfaceHeight,offered.bpp);
            if(adoptRgbSurface(candidateMt,*pmt))FilterLog("Preserving renderer-proposed padded RGB surface");
        }
        FilterLog("Output candidate: RGB%d header=%s visible=%dx%d",candidateInfo.bpp,candidateMt.formattype==FORMAT_VideoInfo2?"VideoInfo2":"VideoInfo",candidateInfo.width,candidateInfo.height);
        hr = pReceivePin->ReceiveConnection(this, &candidateMt);
        if (SUCCEEDED(hr)) {
            AM_MEDIA_TYPE actual{};
            if(SUCCEEDED(pReceivePin->ConnectionMediaType(&actual))){
                if(adoptRgbSurface(candidateMt,actual))FilterLog("Using renderer-negotiated padded RGB surface");
                freeMediaType(actual);
            }
            connectedPin_=pReceivePin;connectedPin_->AddRef();mediaType_=candidateMt;
            hr=connectedPin_->QueryInterface(IID_IMemInputPin,reinterpret_cast<void**>(&inputPin_));
            FilterLog("Output negotiation: IMemInputPin hr=0x%08X",hr);
            if(SUCCEEDED(hr)&&inputPin_){
                hr=decideAllocator(inputPin_,&allocator_);
                if(FAILED(hr)){
                    if(allocator_){allocator_->Release();allocator_=nullptr;}
                    FilterLog("Retrying allocator with current-layout capacity (RGB%d)",candidateInfo.bpp);
                    hr=decideAllocator(inputPin_,&allocator_,false);
                }
            }
            if(SUCCEEDED(hr)){
                // Renderer-owned allocators can finalize their aligned surface
                // only during GetAllocator/NotifyAllocator, after ReceiveConnection.
                AM_MEDIA_TYPE allocated{};
                if(SUCCEEDED(pReceivePin->ConnectionMediaType(&allocated))){
                    if(adoptRgbSurface(mediaType_,allocated)){
                        VideoFormatInfo surface;extractVideoFormatInfo(mediaType_,surface);
                        FilterLog("Allocator-finalized surface: visible=%dx%d storage=%dx%d RGB%d",surface.width,surface.height,surface.surfaceWidth,surface.surfaceHeight,surface.bpp);
                    }
                    freeMediaType(allocated);
                }
                connected=true;
            }
            else{
                FilterLog("Output negotiation failed at memory/allocator stage: RGB%d hr=0x%08X; trying next format",candidateInfo.bpp,hr);
                pReceivePin->Disconnect();
                if(allocator_){allocator_->Release();allocator_=nullptr;}
                if(inputPin_){inputPin_->Release();inputPin_=nullptr;}
                connectedPin_->Release();connectedPin_=nullptr;freeMediaType(mediaType_);
            }
        } else {
            FilterLog("OutputPin::Connect: downstream rejected canonical RGB%d %dx%d, hr=0x%08X",
                      candidateInfo.bpp, candidateInfo.width, candidateInfo.height, hr);
            freeMediaType(candidateMt);
        }
    }

    if (!connected) {
        FilterLog("OutputPin::Connect: failed to negotiate acceptable media type with downstream pin");
        return VFW_E_NO_ACCEPTABLE_TYPES;
    }

    FilterLog("Output connection complete: sample=%lu",mediaType_.lSampleSize);

    {std::lock_guard<std::mutex> lock(deliveryMutex_);deliveryFlushing_=false;deliveryError_=S_OK;}
    return S_OK;
}

STDMETHODIMP ParallaxRTOutputPin::decideAllocator(IMemInputPin* pPin, IMemAllocator** ppAlloc, bool reserveStereo) {
    if (!pPin || !ppAlloc) return E_POINTER;

    ALLOCATOR_PROPERTIES prop{};
    prop.cBuffers = 6;
    // Reserve both full stereo layouts so live Full/Half changes need no allocator stall.
    VideoFormatInfo source;
    const bool known=extractVideoFormatInfo(filter_->inputPin()->currentMediaType(),source);
    // Reserve the largest VSR + full-stereo surface before playback; never decommit a live allocator to grow it.
    const auto upscale=known?videoSuperResolutionTarget({source.width,source.height}):cv::Size(1920,1080);
    const size_t reserve=size_t(upscale.width)*upscale.height*8+size_t(upscale.height)*8;
    if(reserve>size_t(LONG_MAX)) return VFW_E_BUFFER_OVERFLOW;
    prop.cbBuffer = reserveStereo?std::max<LONG>(mediaType_.lSampleSize,LONG(reserve)):mediaType_.lSampleSize;
    prop.cbAlign = 1;
    prop.cbPrefix = 0;

    ALLOCATOR_PROPERTIES req{};
    if (SUCCEEDED(pPin->GetAllocatorRequirements(&req))) {
        if (req.cbBuffer > prop.cbBuffer) prop.cbBuffer = req.cbBuffer;
        if (req.cBuffers > prop.cBuffers) prop.cBuffers = req.cBuffers;
        if (req.cbAlign > prop.cbAlign) prop.cbAlign = req.cbAlign;
        if (req.cbPrefix > prop.cbPrefix) prop.cbPrefix = req.cbPrefix;
    }

    HRESULT hr;
    {
        // Standard system-memory buffers have the pitch declared in the media type.
        hr = CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IMemAllocator, reinterpret_cast<void**>(ppAlloc));
        if (FAILED(hr)) return hr;
    }

    ALLOCATOR_PROPERTIES actual{};
    hr = (*ppAlloc)->SetProperties(&prop, &actual);
    if (FAILED(hr)) {
        (*ppAlloc)->Release();
        *ppAlloc = nullptr;
        return hr;
    }

    if (actual.cbBuffer < prop.cbBuffer) {
        FilterLog("OutputPin::decideAllocator: allocator returned %ld bytes; %ld required",
                  actual.cbBuffer, prop.cbBuffer);
        (*ppAlloc)->Release();
        *ppAlloc = nullptr;
        return VFW_E_BUFFER_OVERFLOW;
    }
    FilterLog("OutputPin::decideAllocator: requested=%ld actual=%ld buffers=%ld align=%ld",
              prop.cbBuffer, actual.cbBuffer, actual.cBuffers, actual.cbAlign);

    const auto notified=pPin->NotifyAllocator(*ppAlloc,FALSE);
    FilterLog("NotifyAllocator: RGB sample=%lu buffer=%ld reserveStereo=%d hr=0x%08X",mediaType_.lSampleSize,actual.cbBuffer,reserveStereo,notified);
    if(FAILED(notified)){
        IMemAllocator* downstream=nullptr;
        auto got=pPin->GetAllocator(&downstream);
        if(SUCCEEDED(got)&&downstream&&downstream!=*ppAlloc){
            ALLOCATOR_PROPERTIES supplied{};
            auto configured=downstream->SetProperties(&prop,&supplied);
            if(FAILED(configured))configured=downstream->GetProperties(&supplied);
            if(SUCCEEDED(configured)&&supplied.cbBuffer>=LONG(mediaType_.lSampleSize)){
                auto accepted=pPin->NotifyAllocator(downstream,FALSE);
                FilterLog("Downstream allocator: buffer=%ld required=%lu NotifyAllocator hr=0x%08X",supplied.cbBuffer,mediaType_.lSampleSize,accepted);
                if(SUCCEEDED(accepted)){(*ppAlloc)->Release();*ppAlloc=downstream;downstreamAllocator_=true;return S_OK;}
            }
        }
        if(downstream)downstream->Release();
    }
    return notified;
}

STDMETHODIMP ParallaxRTOutputPin::ReceiveConnection(IPin*, const AM_MEDIA_TYPE*) {
    return E_UNEXPECTED;
}

STDMETHODIMP ParallaxRTOutputPin::Disconnect() {

    BeginFlush();
    freeMediaType(previousLayout_);
    typeChanged_=false;
    rejectedWidth_=rejectedHeight_=0;
    if (allocator_) {
        allocator_->Decommit();
        allocator_->Release();
        allocator_ = nullptr;
    }
    if (inputPin_) {
        inputPin_->Release();
        inputPin_ = nullptr;
    }
    if (connectedPin_) {
        connectedPin_->Release();
        connectedPin_ = nullptr;
    }
    if (mediaType_.pbFormat) {
        CoTaskMemFree(mediaType_.pbFormat);
        mediaType_.pbFormat = nullptr;
    }
    memset(&mediaType_, 0, sizeof(mediaType_));
    return S_OK;
}

STDMETHODIMP ParallaxRTOutputPin::ConnectedTo(IPin** pPin) {

    if (!pPin) return E_POINTER;
    // Graph traversal can inspect the out pointer even when the pin is disconnected.
    *pPin = nullptr;
    if (!connectedPin_) return VFW_E_NOT_CONNECTED;
    *pPin = connectedPin_;
    connectedPin_->AddRef();
    return S_OK;
}

STDMETHODIMP ParallaxRTOutputPin::ConnectionMediaType(AM_MEDIA_TYPE* pmt) {

    if (!pmt) return E_POINTER;
    if (!connectedPin_) return VFW_E_NOT_CONNECTED;
    *pmt = mediaType_;
    if (mediaType_.cbFormat > 0 && mediaType_.pbFormat) {
        pmt->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(mediaType_.cbFormat));
        memcpy(pmt->pbFormat, mediaType_.pbFormat, mediaType_.cbFormat);
    }
    return S_OK;
}

STDMETHODIMP ParallaxRTOutputPin::QueryPinInfo(PIN_INFO* pInfo) {

    if (!pInfo) return E_POINTER;
    pInfo->pFilter = filter_;
    if (filter_) filter_->AddRef();
    pInfo->dir = PINDIR_OUTPUT;
    wcscpy_s(pInfo->achName, L"Output");
    return S_OK;
}

STDMETHODIMP ParallaxRTOutputPin::QueryDirection(PIN_DIRECTION* pPinDir) {

    if (!pPinDir) return E_POINTER;
    *pPinDir = PINDIR_OUTPUT;
    return S_OK;
}

STDMETHODIMP ParallaxRTOutputPin::QueryId(LPWSTR* Id) {
    if (!Id) return E_POINTER;
    *Id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(L"Out")));
    wcscpy_s(*Id, 4, L"Out");
    return S_OK;
}

STDMETHODIMP ParallaxRTOutputPin::QueryAccept(const AM_MEDIA_TYPE* pmt) {

    if (!pmt) return E_POINTER;
    if (pmt->majortype == MEDIATYPE_Video) {
        if (pmt->subtype == MEDIASUBTYPE_RGB24 || pmt->subtype == MEDIASUBTYPE_RGB32) {
            return S_OK;
        }
    }
    return S_FALSE;
}

STDMETHODIMP ParallaxRTOutputPin::EnumMediaTypes(IEnumMediaTypes** ppEnum) {

    if (!ppEnum) return E_POINTER;
    std::vector<AM_MEDIA_TYPE> types(4);
    for(int i=0;i<4;++i)filter_->getMediaType(i,&types[i]);
    *ppEnum = new EnumMediaTypesImpl(types);
    for (auto& mt : types) {
        freeMediaType(mt);
    }
    return S_OK;
}

STDMETHODIMP ParallaxRTOutputPin::QueryInternalConnections(IPin**, ULONG* nPin) {
    if (!nPin) return E_POINTER;
    return E_NOTIMPL; // 1:1 transform filter standard
}

void ParallaxRTOutputPin::drainDelivery(){
    std::unique_lock<std::mutex> lock(deliveryMutex_);
    shutterPairs_.clear();shutterCurrent_.reset();shutterEos_=false;++shutterGeneration_;
    deliveryCv_.notify_all();
    deliveryCv_.wait(lock,[this]{return (deliveryQueue_.empty()&&!deliveryActive_)||deliveryFlushing_;});
}
HRESULT ParallaxRTOutputPin::paceShutterSource(REFERENCE_TIME end) {
    // A held image still needs source backpressure; otherwise the decoder can
    // consume the entire file while the repeat worker displays its first frame.
    for(;;) {
        REFERENCE_TIME now=0;if(!filter_->playbackTime(now)||end<=now+500000)return S_OK;
        std::unique_lock<std::mutex> guard(deliveryMutex_);
        if(deliveryFlushing_||!shutterPlaying_||!deliveryAlive_)return S_FALSE;
        if(deliveryError_!=S_OK)return deliveryError_;
        deliveryCv_.wait_for(guard,std::chrono::milliseconds(2));
    }
}
void ParallaxRTOutputPin::shutterPlayback(bool playing) {
    {std::lock_guard<std::mutex> lock(deliveryMutex_);
     shutterPlaying_=playing;
     if(!playing)shutterFps_=0;
     if(!playing) {shutterPairs_.clear();shutterCurrent_.reset();shutterEos_=false;++shutterGeneration_;}}
    deliveryCv_.notify_all();
}
HRESULT ParallaxRTOutputPin::submitShutterPair(const cv::Mat& pair, REFERENCE_TIME start, REFERENCE_TIME end) {
    if(typeChanged_) return S_FALSE; // Complete dynamic negotiation synchronously first.
    // Disk/budget locks belong on the producer, never the 8.33 ms delivery thread.
    if(shutterStatsPending_.exchange(false))
        FilterLog("Shutter repeat output: delivered_fps=%.1f cached_eye_frames=%u max_gap_ms=%.2f pts=%lld",
            shutterFps_.load(),shutterCachedFrames_.load(),shutterMaxGap_.load(),shutterStatsPts_.load());
    uint64_t generation=0;
    {std::lock_guard<std::mutex> lock(deliveryMutex_);generation=shutterGeneration_;}
    VideoFormatInfo info;
    if(!extractVideoFormatInfo(mediaType_,info)) return VFW_E_INVALIDMEDIATYPE;
    auto ready=std::make_shared<ShutterPair>();
    ready->start=start;ready->end=end;
    const bool rgb24=mediaType_.subtype==MEDIASUBTYPE_RGB24;
    const int surfaceWidth=info.surfaceWidth>0?info.surfaceWidth:info.width;
    const int surfaceHeight=info.surfaceHeight>0?info.surfaceHeight:info.height;
    const size_t stride=(size_t(surfaceWidth)*(rgb24?3:4)+3)&~size_t(3);
    for(int eye=0;eye<2;++eye) {
        const auto image=shutterEye(pair,5,eye);
        if(image.empty()) return VFW_E_INVALIDMEDIATYPE;
        ready->eyes[eye].resize(stride*surfaceHeight,0);
        writeStereoOutput(image,ready->eyes[eye].data(),info.width,info.height,stride,rgb24,info.isTopDown);
    }
    std::unique_lock<std::mutex> lock(deliveryMutex_);
    deliveryCv_.wait(lock,[this,generation]{return !deliveryAlive_||deliveryFlushing_||!shutterPlaying_||
        deliveryError_!=S_OK||shutterGeneration_!=generation||shutterPairs_.size()<2;});
    if(!deliveryAlive_||deliveryFlushing_||!shutterPlaying_||shutterGeneration_!=generation) return S_FALSE;
    if(deliveryError_!=S_OK) return deliveryError_;
    ready->serial=++shutterSerial_;
    shutterPairs_.push_back(std::move(ready));
    lock.unlock();deliveryCv_.notify_all();return S_OK;
}
void ParallaxRTOutputPin::repeatShutterFrame() {
    // An 8.33 ms clock must not be rounded to the default Windows 15.6 ms timer quantum.
    // Load the system timer API only on the worker that actually uses shutter output.
    struct TimerResolution {
        using Function=UINT(WINAPI*)(UINT);
        HMODULE module=LoadLibraryExW(L"winmm.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        Function end=nullptr;bool active=false;
        TimerResolution() {
            if(module) {
                auto begin=reinterpret_cast<Function>(GetProcAddress(module,"timeBeginPeriod"));
                end=reinterpret_cast<Function>(GetProcAddress(module,"timeEndPeriod"));
                active=begin&&end&&begin(1)==0;
            }
        }
        ~TimerResolution(){if(active)end(1);if(module)FreeLibrary(module);}
    };
    static thread_local TimerResolution timerResolution;
    struct WorkerPriority {
        int old=GetThreadPriority(GetCurrentThread());
        WorkerPriority(){SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_ABOVE_NORMAL);}
        ~WorkerPriority(){if(old!=THREAD_PRIORITY_ERROR_RETURN)SetThreadPriority(GetCurrentThread(),old);}
    };
    static thread_local WorkerPriority workerPriority;
    REFERENCE_TIME now=0;
    const bool clockAvailable=filter_->playbackTime(now);
    std::shared_ptr<const ShutterPair> pair;
    int64_t tick=0;uint64_t generation=0;
    // The fallback is only for graphs without a reference clock.
    static thread_local uint64_t anchorGeneration=~uint64_t(0);
    static thread_local REFERENCE_TIME anchorPts=0;
    static thread_local std::chrono::steady_clock::time_point anchor;
    {
        std::unique_lock<std::mutex> lock(deliveryMutex_);
        if(deliveryFlushing_||!shutterPlaying_||deliveryError_!=S_OK) return;
        if(!shutterCurrent_) {
            if(shutterPairs_.empty()) return;
            shutterCurrent_=shutterPairs_.front();shutterPairs_.pop_front();
            shutterTick_=shutterTickAtOrAfter(shutterCurrent_->start);
            deliveryCv_.notify_all();
        }
        if(anchorGeneration!=shutterGeneration_) {
            anchorGeneration=shutterGeneration_;anchorPts=shutterTime(shutterTick_);
            anchor=std::chrono::steady_clock::now();
        }
        if(!clockAvailable) now=anchorPts+std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-anchor).count()/100;
        const auto due=shutterTime(shutterTick_);
        // Allow two refresh intervals for copying/renderer queueing. The renderer
        // still presents at the original timestamp; this does not advance the video.
        const REFERENCE_TIME submitAhead=clockAvailable?shutterTime(2):0;
        if(due>now+submitAhead) {
            // New input, pause and flush can all interrupt this wait.
            deliveryCv_.wait_for(lock,std::chrono::nanoseconds(std::min<REFERENCE_TIME>(due-now-submitAhead,20000)*100));
            return;
        }
        // Replace both eyes together, exclusively on a left-eye boundary.
        if((shutterTick_&1)==0) {
            while(!shutterPairs_.empty()&&shutterPairs_.front()->start<=due) {
                shutterCurrent_=shutterPairs_.front();shutterPairs_.pop_front();
            }
            deliveryCv_.notify_all();
        }
        if(shutterEos_&&shutterPairs_.empty()&&due>=shutterCurrent_->end) {
            shutterCurrent_.reset();shutterEos_=false;++shutterGeneration_;deliveryCv_.notify_all();return;
        }
        pair=shutterCurrent_;tick=shutterTick_;generation=shutterGeneration_;deliveryActive_=true;
    }
    IMediaSample* sample=nullptr;
    HRESULT hr=allocator_?allocator_->GetBuffer(&sample,nullptr,nullptr,AM_GBF_NOWAIT):VFW_E_NOT_CONNECTED;
    const bool unavailable=hr==VFW_E_TIMEOUT;
    if(SUCCEEDED(hr)&&!sample)hr=E_UNEXPECTED;
    if(SUCCEEDED(hr)&&sample) {
        BYTE* bytes=nullptr;hr=sample->GetPointer(&bytes);
        const auto& image=pair->eyes[tick&1];
        if(SUCCEEDED(hr)&&bytes&&sample->GetSize()>=0&&size_t(sample->GetSize())>=image.size()) {
            std::memcpy(bytes,image.data(),image.size());
            sample->SetActualDataLength(static_cast<LONG>(image.size()));
            REFERENCE_TIME start=shutterTime(tick),end=shutterTime(tick+1);
            sample->SetTime(&start,&end);sample->SetMediaType(nullptr);
            sample->SetSyncPoint(TRUE);sample->SetPreroll(FALSE);sample->SetDiscontinuity(FALSE);
            {std::lock_guard<std::mutex> lock(deliveryMutex_);
             if(deliveryFlushing_||!shutterPlaying_||generation!=shutterGeneration_) hr=S_FALSE;}
            if(hr==S_OK) hr=inputPin_?inputPin_->Receive(sample):VFW_E_NOT_CONNECTED;
            if(hr==S_OK) publishOpticalEye(int(tick&1));
        } else if(SUCCEEDED(hr)) hr=VFW_E_BUFFER_OVERFLOW;
    }
    if(sample) sample->Release();
    static thread_local auto stats=std::chrono::steady_clock::now(),previous=stats;
    static thread_local unsigned frames=0,repeated=0;
    static thread_local uint64_t lastPair=0,statsGeneration=~uint64_t(0);
    static thread_local double gap=0;
    const auto finished=std::chrono::steady_clock::now();
    if(statsGeneration!=generation) {
        statsGeneration=generation;stats=previous=finished;frames=repeated=0;lastPair=0;gap=0;
    }
    if(hr==S_OK) {
        ++frames;if(lastPair==pair->serial)++repeated;lastPair=pair->serial;
        gap=std::max(gap,std::chrono::duration<double,std::milli>(finished-previous).count());previous=finished;
    }
    const double seconds=std::chrono::duration<double>(finished-stats).count();
    if(seconds>=1) {
        shutterFps_=frames/seconds;
        shutterCachedFrames_=repeated;shutterMaxGap_=gap;shutterStatsPts_=shutterTime(tick);
        shutterStatsPending_.store(true);
        stats=finished;frames=repeated=0;gap=0;
    }
    {std::lock_guard<std::mutex> lock(deliveryMutex_);
     if(generation==shutterGeneration_&&!deliveryFlushing_) {
         if(hr==S_OK)++shutterTick_;
         else if(!unavailable) {deliveryError_=hr;shutterPairs_.clear();shutterCurrent_.reset();}
     }
     deliveryActive_=false;}
    deliveryCv_.notify_all();
    if(unavailable) {std::unique_lock<std::mutex> lock(deliveryMutex_);deliveryCv_.wait_for(lock,std::chrono::milliseconds(1));}
}
void ParallaxRTOutputPin::deliveryLoop(){
    CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    for(;;){
        IMediaSample* sample=nullptr;
        {std::unique_lock<std::mutex> lock(deliveryMutex_);
         deliveryCv_.wait(lock,[this]{return !deliveryAlive_||!deliveryQueue_.empty()||
             (!deliveryFlushing_&&shutterPlaying_&&deliveryError_==S_OK&&(shutterCurrent_||!shutterPairs_.empty()));});
         if(!deliveryAlive_)break;
         if(!deliveryQueue_.empty()) {sample=deliveryQueue_.front();deliveryQueue_.pop_front();deliveryActive_=true;deliveryCv_.notify_all();}}
        if(!sample) {repeatShutterFrame();continue;}
        const auto start=std::chrono::steady_clock::now();
        const HRESULT hr=inputPin_?inputPin_->Receive(sample):VFW_E_NOT_CONNECTED;
        if(hr==S_OK){REFERENCE_TIME begin=0,end=0;if(SUCCEEDED(sample->GetTime(&begin,&end)))
            publishOpticalEye(int(((begin*120+5000000)/10000000)&1));}
        static thread_local auto statsStart=std::chrono::steady_clock::now(),lastDelivered=statsStart;
        static thread_local unsigned delivered=0;
        static thread_local double worstGap=0;
        const auto finished=std::chrono::steady_clock::now();
        if(hr==S_OK)++delivered;
        worstGap=std::max(worstGap,std::chrono::duration<double,std::milli>(finished-lastDelivered).count());
        lastDelivered=finished;
        const double seconds=std::chrono::duration<double>(finished-statsStart).count();
        if(seconds>=1){FilterLog("Output worker cadence: delivered_fps=%.1f max_gap_ms=%.2f hr=%08X",delivered/seconds,worstGap,hr);
            statsStart=finished;delivered=0;worstGap=0;}
        sample->Release();
        {std::lock_guard<std::mutex> lock(deliveryMutex_);if(hr!=S_OK&&!deliveryFlushing_)deliveryError_=hr;deliveryActive_=false;}
        deliveryCv_.notify_all();
        const double elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
        if(elapsed>50)FilterLog("Output worker downstream stall: %.2fms hr=%08X",elapsed,hr);
    }
    CoUninitialize();
}
STDMETHODIMP ParallaxRTOutputPin::EndOfStream() {
    {
        std::unique_lock<std::mutex> lock(deliveryMutex_);shutterEos_=true;deliveryCv_.notify_all();
        deliveryCv_.wait(lock,[this]{return deliveryFlushing_||!shutterPlaying_||deliveryError_!=S_OK||
            (shutterPairs_.empty()&&!shutterCurrent_&&!deliveryActive_);});
    }
    drainDelivery();return connectedPin_?connectedPin_->EndOfStream():S_OK;
}

STDMETHODIMP ParallaxRTOutputPin::BeginFlush() {
    {std::lock_guard<std::mutex> lock(deliveryMutex_);deliveryFlushing_=true;
     shutterPairs_.clear();shutterCurrent_.reset();shutterEos_=false;++shutterGeneration_;
     for(auto* sample:deliveryQueue_)sample->Release();deliveryQueue_.clear();}
    deliveryCv_.notify_all();
    const auto hr=connectedPin_?connectedPin_->BeginFlush():S_OK;
    {std::unique_lock<std::mutex> lock(deliveryMutex_);deliveryCv_.wait(lock,[this]{return !deliveryActive_;});}
    return hr;
}

STDMETHODIMP ParallaxRTOutputPin::EndFlush() {
    const auto hr=connectedPin_?connectedPin_->EndFlush():S_OK;
    {std::lock_guard<std::mutex> lock(deliveryMutex_);deliveryFlushing_=false;deliveryError_=S_OK;}
    deliveryCv_.notify_all();return hr;
}

STDMETHODIMP ParallaxRTOutputPin::NewSegment(REFERENCE_TIME start, REFERENCE_TIME stop, double rate) {
    // Complete the old segment before forwarding a new clock/timestamp range.
    drainDelivery();
    return connectedPin_?connectedPin_->NewSegment(start,stop,rate):S_OK;
}

HRESULT ParallaxRTOutputPin::refreshLayout() {
    AM_MEDIA_TYPE desired{};
    HRESULT hr=filter_->getMediaType((mediaType_.subtype==MEDIASUBTYPE_RGB24?1:0)+(mediaType_.formattype==FORMAT_VideoInfo2?2:0),&desired);
    if(FAILED(hr)) return hr;
    VideoFormatInfo oldInfo,newInfo;
    const bool same=extractVideoFormatInfo(mediaType_,oldInfo) && extractVideoFormatInfo(desired,newInfo) &&
        oldInfo.width==newInfo.width && oldInfo.height==newInfo.height &&
        oldInfo.avgTimePerFrame==newInfo.avgTimePerFrame;
    if(same) { rejectedWidth_=rejectedHeight_=0; freeMediaType(desired); return S_OK; }
    if(newInfo.width==rejectedWidth_ && newInfo.height==rejectedHeight_) {
        freeMediaType(desired); return S_FALSE;
    }
    ALLOCATOR_PROPERTIES actual{};
    if(downstreamAllocator_ || !allocator_ || FAILED(allocator_->GetProperties(&actual)) || actual.cbBuffer<LONG(desired.lSampleSize)) {
        rejectedWidth_=newInfo.width; rejectedHeight_=newInfo.height;
        FilterLog("Stereo layout exceeds reserved capacity or uses fixed downstream surface; retaining compatible output %dx%d",oldInfo.width,oldInfo.height);
        freeMediaType(desired); return S_FALSE;
    }
    drainDelivery();
    const HRESULT accepted=acceptStereoLayout(connectedPin_,desired);
    if(FAILED(accepted)) {
        FilterLog("Stereo dynamic layout declined: %dx%d -> %dx%d hr=0x%08X; retaining compatible output",
            oldInfo.width,oldInfo.height,newInfo.width,newInfo.height,accepted);
        rejectedWidth_=newInfo.width; rejectedHeight_=newInfo.height;
        freeMediaType(desired); return S_FALSE;
    }
    rejectedWidth_=rejectedHeight_=0;
    FilterLog("Stereo dynamic layout accepted: %dx%d -> %dx%d",oldInfo.width,oldInfo.height,newInfo.width,newInfo.height);
    freeMediaType(previousLayout_);
    previousLayout_=mediaType_; mediaType_=desired; typeChanged_=true;
    return S_OK;
}
void ParallaxRTOutputPin::adoptSampleLayout(IMediaSample* sample){
    AM_MEDIA_TYPE* attached=nullptr;
    if(sample->GetMediaType(&attached)==S_OK&&attached){
        if(adoptRgbSurface(mediaType_,*attached)){
            typeChanged_=true;
            VideoFormatInfo info;extractVideoFormatInfo(mediaType_,info);
            FilterLog("Renderer sample surface: visible=%dx%d storage=%dx%d RGB%d",info.width,info.height,info.surfaceWidth,info.surfaceHeight,info.bpp);
        }
    }
    if(attached){freeMediaType(*attached);CoTaskMemFree(attached);}
}
HRESULT ParallaxRTOutputPin::deliver(IMediaSample* pSample, bool asynchronous) {
    if (!inputPin_) return VFW_E_NOT_CONNECTED;
    const HRESULT typeHr=pSample->SetMediaType(typeChanged_?&mediaType_:nullptr);
    if(FAILED(typeHr)) return typeHr;
    const auto config=FilterConfigManager::instance().getConfig();
    // Only stable running shutter samples use the bounded FIFO. Format
    // changes and paused preroll keep the synchronous acceptance handshake.
    // Preserve every eye and timestamp; never drop one side of a stereo pair.
    if(asynchronous && !typeChanged_) {
        std::unique_lock<std::mutex> lock(deliveryMutex_);
        deliveryCv_.wait(lock,[this]{return !deliveryAlive_ || deliveryFlushing_ ||
            deliveryError_!=S_OK || deliveryQueue_.size()<4;});
        if(!deliveryAlive_ || deliveryFlushing_) return S_FALSE;
        if(deliveryError_!=S_OK) return deliveryError_;
        pSample->AddRef();
        deliveryQueue_.push_back(pSample);
        lock.unlock(); deliveryCv_.notify_one();
        return S_OK;
    }
    drainDelivery();
    const HRESULT hr=inputPin_->Receive(pSample);
    if(FAILED(hr) && typeChanged_ && previousLayout_.pbFormat) {
        VideoFormatInfo rejected;
        extractVideoFormatInfo(mediaType_,rejected);
        rejectedWidth_=rejected.width; rejectedHeight_=rejected.height;
        FilterLog("Stereo dynamic sample rejected: hr=0x%08X; resuming previous compatible layout",hr);
        freeMediaType(mediaType_); mediaType_=previousLayout_; previousLayout_={};
        typeChanged_=false;
        const auto rejectedConfig=FilterConfigManager::instance().getConfig();
        if(rejectedConfig.serialSyncEnabled && rejectedConfig.filterEnabled && (rejectedConfig.mode==1||rejectedConfig.mode==2||rejectedConfig.mode==4))
            return VFW_E_TYPE_NOT_ACCEPTED;
        // Drop only this rejected transition sample. The next frame is resized
        // with both eyes into the previous layout instead of stopping the graph.
        return S_OK;
    }
    if(SUCCEEDED(hr) && typeChanged_) {
        // PotPlayer can keep the original one-eye source rectangle after accepting
        // a larger sample. Reset only the source crop; preserve the user's window.
        PIN_INFO pin{};
        if(connectedPin_ && SUCCEEDED(connectedPin_->QueryPinInfo(&pin)) && pin.pFilter) {
            IBasicVideo* video=nullptr;
            if(SUCCEEDED(pin.pFilter->QueryInterface(IID_IBasicVideo,reinterpret_cast<void**>(&video)))) {
                const HRESULT reset=video->SetDefaultSourcePosition();
                FilterLog("Stereo source rectangle reset: hr=0x%08X",reset);
                video->Release();
            }
            pin.pFilter->Release();
        }
        typeChanged_=false;
        freeMediaType(previousLayout_);
    }
    return hr;
}

// -------------------------------------------------------------
// ParallaxRTTransformFilter implementation
// -------------------------------------------------------------

ParallaxRTTransformFilter::ParallaxRTTransformFilter() {
    FilterLog("ParallaxRTTransformFilter instance created");
    InitializeCriticalSection(&filterLock_);
    inputPin_ = new ParallaxRTInputPin(this);
    outputPin_ = new ParallaxRTOutputPin(this);
    // PotPlayer may create/destroy probe instances while holding graph/loader locks.
    // Workers start only when actual samples arrive.
    streamFilterCreated();
}

ParallaxRTTransformFilter::~ParallaxRTTransformFilter() {

    nativeLeft_.stop();nativeRight_.stop();
    modelLoad_.reset();
    serialRunning_=false;
    if(serialThread_.joinable()){FilterLog("Joining serial worker");serialThread_.join();FilterLog("Serial worker joined");}
    { std::lock_guard<std::mutex> lock(aiMutex_); aiRunning_ = false; }
    aiCv_.notify_all();
    if (aiThread_.joinable()){FilterLog("Joining inference worker");aiThread_.join();FilterLog("Inference worker joined");}
    if (inputPin_) {
        inputPin_->Release();
        inputPin_ = nullptr;
    }
    if (outputPin_) {
        outputPin_->Release();
        outputPin_ = nullptr;
    }
    if (syncSerialPort_ != INVALID_HANDLE_VALUE) {
        CloseHandle(syncSerialPort_);
        syncSerialPort_ = INVALID_HANDLE_VALUE;
        currentComPort_ = -1;
    }
    DeleteCriticalSection(&filterLock_);
    streamFilterDestroyed();
}

void ParallaxRTTransformFilter::aiInferenceLoop() {
    BackgroundDepthStabilizer background;
    uint64_t backgroundGeneration = static_cast<uint64_t>(-1);
    std::shared_ptr<DepthEstimator> backgroundSession;
    bool backgroundEnabled = true;
    std::chrono::steady_clock::time_point previousDepth{};
    uint64_t rateGeneration=static_cast<uint64_t>(-1);
    for (;;) {
        DepthJob job;
        std::chrono::steady_clock::time_point inferenceStart;
        {
            std::unique_lock<std::mutex> lock(aiMutex_);
            aiCv_.wait(lock, [this] { return !aiRunning_ || aiPending_; });
            if (!aiRunning_) return;
            job = std::move(pendingDepth_);
            aiPending_ = false;
        }
        if (job.generation != temporalGeneration_.load()) continue;
        try {
            const auto start = std::chrono::steady_clock::now();
            inferenceStart = start;
            job.depth = job.rawComparison?job.session->infer(job.rgb):inferVideoDepth(*job.session,job.rgb,job.faceEnhancement);
            job.inferenceMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
        } catch (const std::exception& ex) {
            FilterLog("Async depth inference exception: %s", ex.what());
            if (std::string(job.session->providerName()) == "TensorRT") TensorRTRuntime::disable(ex.what());
            if (std::string(job.session->providerName()) == "CUDA") CudaRuntime::disable(ex.what());
        }
        if (!job.depth.empty() && job.generation == temporalGeneration_.load()) {
            if (backgroundGeneration != job.generation || backgroundSession != job.session ||
                backgroundEnabled != job.stabilize) background.reset();
            backgroundGeneration = job.generation;
            backgroundSession = job.session;
            backgroundEnabled = job.stabilize;
            const auto refineStart = std::chrono::steady_clock::now();
            const double elapsedMs=rateGeneration==job.generation && previousDepth.time_since_epoch().count()!=0 ?
                std::chrono::duration<double,std::milli>(refineStart-previousDepth).count():200.0;
            try {
                job.depth = background.update(job.depth,job.guide,job.stabilize,elapsedMs);
                if(job.stabilize)job.depth = refineDepthEdges(job.depth,job.rgb);
            }
            catch (const std::exception& ex) {
                FilterLog("Worker depth refinement failed: %s",ex.what());
                job.depth.release(); background.reset();
            }
            if (job.frame % 120 < 6) FilterLog("Worker depth refinement: %.1fms",
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-refineStart).count());
        }
        // RGB is not retained or replayed: output always uses the current sample.
        job.rgb.release();
        {
            std::unique_lock<std::mutex> lock(aiMutex_);
            if (!aiRunning_) return;
            if (job.generation != temporalGeneration_.load()) continue;
            const auto completedAt=std::chrono::steady_clock::now();
            if(rateGeneration!=job.generation) {
                previousDepth={};depthUpdateHz_.store(0);rateGeneration=job.generation;
            }
            if(!job.depth.empty()) {
                if(previousDepth.time_since_epoch().count()!=0) {
                    const double elapsed=std::chrono::duration<double>(completedAt-previousDepth).count();
                    if(elapsed>0 && elapsed<2) {
                        const double old=depthUpdateHz_.load(),fresh=1.0/elapsed;
                        depthUpdateHz_.store(old>0?old*0.8+fresh*0.2:fresh);
                    }
                }
                previousDepth=completedAt;
            }
            const double totalMs=std::chrono::duration<double,std::milli>(completedAt-inferenceStart).count();
            const double interval=depthStartIntervalMs(totalMs,job.frameMs,job.performance,
                job.motion,videoWorkMs_.load(),playbackRatio_.load());
            const auto nextStart=inferenceStart+std::chrono::microseconds(static_cast<long long>(interval*1000));
            const auto completedGeneration = job.generation;
            const bool wasStatic=job.motion<0.02;
            completedDepth_ = std::move(job);
            aiResultReady_ = true;
            aiCv_.wait_until(lock, nextStart, [this, completedGeneration, wasStatic] { return !aiRunning_ ||
                completedGeneration != temporalGeneration_.load() ||
                (wasStatic && aiPending_ && pendingDepth_.motion>=0.02); });
        }
    }
}

STDMETHODIMP ParallaxRTTransformFilter::QueryInterface(REFIID riid, void** ppv) {

    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IPersist || riid == IID_IMediaFilter || riid == IID_IBaseFilter) {
        *ppv = static_cast<IBaseFilter*>(this);
        AddRef();
        return S_OK;
    }
    if (riid == IID_IParallaxRTTransformFilter) {
        *ppv = static_cast<IBaseFilter*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) ParallaxRTTransformFilter::AddRef() { return ++refCount_; }
STDMETHODIMP_(ULONG) ParallaxRTTransformFilter::Release() {
    ULONG u = --refCount_;
    if (u == 0) delete this;
    return u;
}

STDMETHODIMP ParallaxRTTransformFilter::GetClassID(CLSID* pClassID) {
    if (!pClassID) return E_POINTER;
    *pClassID = CLSID_ParallaxRTTransformFilter;
    return S_OK;
}

STDMETHODIMP ParallaxRTTransformFilter::Stop() {

    EnterCriticalSection(&filterLock_);
    state_ = State_Stopped;
    LeaveCriticalSection(&filterLock_);
    outputPin_->BeginFlush();
    {std::lock_guard<std::mutex> lock(processMutex_);nativeLeft_.stop();nativeRight_.stop();modelLoad_.reset();lastModelLoadTime_={};}
    if (outputPin_->allocator()) {
        outputPin_->allocator()->Decommit();
    }
    stopHardwareSync();
    outputPin_->EndFlush();
    requestTemporalReset();
    lastSentPhaseUs_ = INT_MIN; 
    return S_OK;
}

STDMETHODIMP ParallaxRTTransformFilter::Pause() {

    EnterCriticalSection(&filterLock_);
    state_ = State_Paused;
    outputPin_->shutterPlayback(false);
    requestTemporalReset();
    stopHardwareSync();
    if (outputPin_->allocator()) {
        outputPin_->allocator()->Commit();
    }
    // Launch tray icon & controller as soon as media graph loads/prerolls
    ensureApplication();
    LeaveCriticalSection(&filterLock_);
    return S_OK;
}

STDMETHODIMP ParallaxRTTransformFilter::Run(REFERENCE_TIME tStart) {

    EnterCriticalSection(&filterLock_);
    runStart_.store(tStart);
    state_ = State_Running;
    outputPin_->shutterPlayback(true);
    if (outputPin_->allocator()) {
        outputPin_->allocator()->Commit();
    }
    // Launch tray icon & controller on video playback start
    ensureApplication();
    LeaveCriticalSection(&filterLock_);
    return S_OK;
}

STDMETHODIMP ParallaxRTTransformFilter::GetState(DWORD, FILTER_STATE* State) {

    if (!State) return E_POINTER;
    *State = state_;
    return S_OK;
}

STDMETHODIMP ParallaxRTTransformFilter::SetSyncSource(IReferenceClock* pClock) {
    EnterCriticalSection(&filterLock_);
    if (clock_) clock_->Release();
    clock_ = pClock;
    if (clock_) clock_->AddRef();
    LeaveCriticalSection(&filterLock_);
    return S_OK;
}

STDMETHODIMP ParallaxRTTransformFilter::GetSyncSource(IReferenceClock** pClock) {
    if (!pClock) return E_POINTER;
    EnterCriticalSection(&filterLock_);
    *pClock = clock_;
    if (clock_) clock_->AddRef();
    LeaveCriticalSection(&filterLock_);
    return S_OK;
}

STDMETHODIMP ParallaxRTTransformFilter::EnumPins(IEnumPins** ppEnum) {

    if (!ppEnum) return E_POINTER;
    *ppEnum = new EnumPinsImpl(inputPin_, outputPin_);
    return S_OK;
}

STDMETHODIMP ParallaxRTTransformFilter::FindPin(LPCWSTR Id, IPin** ppPin) {

    if (!Id || !ppPin) return E_POINTER;
    if (wcscmp(Id, L"In") == 0) {
        *ppPin = inputPin_;
        inputPin_->AddRef();
        return S_OK;
    }
    if (wcscmp(Id, L"Out") == 0) {
        *ppPin = outputPin_;
        outputPin_->AddRef();
        return S_OK;
    }
    *ppPin = nullptr;
    return VFW_E_NOT_FOUND;
}

STDMETHODIMP ParallaxRTTransformFilter::QueryFilterInfo(FILTER_INFO* pInfo) {

    if (!pInfo) return E_POINTER;
    wcscpy_s(pInfo->achName, filterName_.c_str());
    pInfo->pGraph = graph_;
    if (graph_) graph_->AddRef();
    return S_OK;
}

STDMETHODIMP ParallaxRTTransformFilter::JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) {

    FilterLog("ParallaxRTTransformFilter::JoinFilterGraph: pGraph=%p, name=%ls", pGraph, pName ? pName : L"null");
    EnterCriticalSection(&filterLock_);
    graph_ = pGraph;
    if (pName) filterName_ = pName;
    LeaveCriticalSection(&filterLock_);
    return S_OK;
}

STDMETHODIMP ParallaxRTTransformFilter::QueryVendorInfo(LPWSTR* pVendorInfo) {
    if (!pVendorInfo) return E_POINTER;
    *pVendorInfo = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(L"ParallaxRT AI Team")));
    wcscpy_s(*pVendorInfo, 13, L"ParallaxRT AI Team");
    return S_OK;
}

std::filesystem::path ParallaxRTTransformFilter::locateDepthModel(const wchar_t* preferredFileName) {
    for (int id : {14,15,16,17}) {
        if (wcscmp(preferredFileName, ModelManager::spec(id).filename) == 0)
            return ModelManager::instance().find(id);
    }
    const std::filesystem::path modelName = preferredFileName;
    wchar_t szModule[MAX_PATH];
    HMODULE hModule = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&CLSID_ParallaxRTTransformFilter), &hModule);
    if (GetModuleFileNameW(hModule, szModule, MAX_PATH) > 0) {
        const auto dllDir = std::filesystem::path(szModule).parent_path();
        if (std::filesystem::is_regular_file(dllDir / modelName)) {
            FilterLog("Located model in dllDir: %ls", (dllDir / modelName).c_str());
            return dllDir / modelName;
        }
    }

    const std::filesystem::path standardPaths[] = {
        L"C:\\Program Files\\ParallaxRT",
        std::filesystem::current_path()
    };
    for (const auto& sp : standardPaths) {
        if (std::filesystem::is_regular_file(sp / modelName)) {
            FilterLog("Located model in standardPath: %ls", (sp / modelName).c_str());
            return sp / modelName;
        }
    }

    auto directory = std::filesystem::current_path();
    for (int level = 0; level < 6; ++level) {
        if (std::filesystem::is_regular_file(directory / modelName)) {
            FilterLog("Located model in current_path: %ls", (directory / modelName).c_str());
            return directory / modelName;
        }
        if (directory == directory.parent_path()) break;
        directory = directory.parent_path();
    }
    FilterLog("WARNING: Model not found on disk: %ls", modelName.c_str());
    return modelName;
}

void ParallaxRTTransformFilter::ensureAIModelLoaded(int modelSelection, int aiResolution) {
    const auto current=FilterConfigManager::instance().getConfig();
    if(modelLoad_){
        if(pendingModelSelection_!=modelSelection||pendingAcceleration_!=current.acceleration||pendingInferenceResolution_!=current.inferenceResolution){modelLoad_.reset();}
        else if(modelLoad_->done()){
            std::string error;
            if(modelLoad_->take(estimator_,error)){
                loadedModelSelection_=pendingModelSelection_;
                loadedAcceleration_=pendingAcceleration_;
                loadedInferenceResolution_=current.inferenceResolution;
                estimator_->setInputLongEdge(current.inferenceResolution==0?308:current.inferenceResolution==1?392:518);
                loadedAiResolution_=aiResolution;requestTemporalReset();
                cachedRawDepth_.release();cachedDepthGuide_.release();previousMotionGuide_.release();
                mismatchGuard_.reset();resetTemporalOnRender_=true;resetDibrTemporalState();
                ModelManager::instance().setActiveModel(loadedModelSelection_);
                FilterLog("Background model ready; switched without stopping video delivery (model=%d)",loadedModelSelection_);
            }else FilterLog("Background model load failed; keeping previous session: %s",error.c_str());
            modelLoad_.reset();
        }
    }
    const auto desiredProvider = defaultExecutionProvider();
    const bool sameProvider = estimator_ &&
        std::string(estimator_->providerName()) == (desiredProvider == ExecutionProvider::TensorRT ? "TensorRT" : desiredProvider == ExecutionProvider::Cuda ? "CUDA" :
            (desiredProvider == ExecutionProvider::DirectML ? "DirectML" : "CPU"));
    if (estimator_ != nullptr && loadedModelSelection_ == modelSelection && sameProvider && loadedAcceleration_==current.acceleration) {
        const int preset=FilterConfigManager::instance().getConfig().inferenceResolution;
        if(preset!=loadedInferenceResolution_){
            estimator_->setInputLongEdge(preset==0?308:preset==1?392:518);
            loadedInferenceResolution_=preset;requestTemporalReset();
            FilterLog("Reused dynamic depth session for inference tier %d",preset);
        }
        loadedAiResolution_ = aiResolution; // Cadence changes do not rebuild a fixed-size model.
        return;
    }

    if(modelLoad_)return;
    const auto now = std::chrono::steady_clock::now();
    if (lastModelLoadTime_.time_since_epoch().count() != 0) {
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastModelLoadTime_).count();
        if (elapsedMs < 2000) {
            // Prevent reloading within 2 seconds to absorb UI jitter and rapid slider/combo changes
            return;
        }
    }
    lastModelLoadTime_ = now;

    int actualSelection = modelSelection;
    if (!ModelManager::instance().available(actualSelection)) {
        // Keep the working estimator during download, otherwise start with bundled Small.
        if (estimator_ && sameProvider) return;
        actualSelection = estimator_ ? loadedModelSelection_ : kDefaultDepthModel;
    }

    const wchar_t* preferredFile=ModelManager::spec(actualSelection).filename;
    auto modelPath = locateDepthModel(preferredFile);
    if (!std::filesystem::is_regular_file(modelPath)) {
        FilterLog("Preferred model '%ls' not found, searching fallbacks...", preferredFile);
        const wchar_t* fallbacks[] = { ModelManager::spec(kDefaultDepthModel).filename };
        for (const auto* fb : fallbacks) {
            auto candidate = locateDepthModel(fb);
            if (std::filesystem::is_regular_file(candidate)) {
                modelPath = candidate;
                actualSelection = kDefaultDepthModel;
                FilterLog("Falling back to available model: %ls", candidate.c_str());
                break;
            }
        }
    }
    if (!std::filesystem::is_regular_file(modelPath)) {
        FilterLog("ERROR: Neither preferred nor fallback model file exists on disk!");
        return;
    }

    if(modelLoad_)return;
    try {
        const int preset=current.inferenceResolution;
        pendingModelSelection_=actualSelection;pendingAcceleration_=current.acceleration;
        pendingInferenceResolution_=current.inferenceResolution;
        modelLoad_=std::make_unique<AsyncDepthModel>(modelPath,desiredProvider,preset==0?308:preset==1?392:518);
        FilterLog("Loading model %d in background; video continues using %s",actualSelection,estimator_?"previous model":"2D passthrough");
    }catch(const std::exception& error){FilterLog("Cannot schedule model switch: %s",error.what());}

}

void ParallaxRTTransformFilter::serialControlLoop(){
    bool enabled=false;int port=-1;ULONGLONG diagnosticPoll=0;std::vector<unsigned char> statusBytes;
    while(serialRunning_){
        const auto cfg=FilterConfigManager::instance().getConfig();
        // USB controls device power only. Graph pause/flush/preroll must not
        // disable optical reception while the independent target is still running.
        const bool wanted=cfg.serialSyncEnabled && cfg.filterEnabled;
        if(!wanted || port!=cfg.syncComPort){
            if(syncSerialPort_!=INVALID_HANDLE_VALUE)sendSerialSyncMarker(0x04);
            updateSerialSync(false,0);enabled=false;port=cfg.syncComPort;
        }
        if(wanted){
            if(syncSerialPort_==INVALID_HANDLE_VALUE)enabled=false;
            updateSerialSync(true,port);
            if(syncSerialPort_!=INVALID_HANDLE_VALUE && lastSentPhaseUs_.load()!=cfg.phaseOffsetUs){
                if(sendSerialPhase(cfg.phaseOffsetUs)){
                    lastSentPhaseUs_=cfg.phaseOffsetUs;
                    FilterLog("SerialSync: phase written COM%d offset_us=%d (no device acknowledgment)",port,cfg.phaseOffsetUs);
                }else enabled=false;
            }
            if(!enabled && syncSerialPort_!=INVALID_HANDLE_VALUE){
                sendSerialSyncMarker(0x05);enabled=syncSerialPort_!=INVALID_HANDLE_VALUE;
            }
        }
        if(wanted && GetTickCount64()-diagnosticPoll>=1000) {
            diagnosticPoll=GetTickCount64();
            std::lock_guard<std::mutex> serialGuard(serialMutex_);
            if(syncSerialPort_!=INVALID_HANDLE_VALUE){
                const BYTE query[]={0xAA,0x06};DWORD written=0,read=0;
                WriteFile(syncSerialPort_,query,sizeof(query),&written,nullptr);
                BYTE bytes[128]{};
                if(ReadFile(syncSerialPort_,bytes,sizeof(bytes),&read,nullptr)&&read)statusBytes.insert(statusBytes.end(),bytes,bytes+read);
                while(statusBytes.size()>=32){
                    if(statusBytes[0]!=0x50||statusBytes[1]!=0x53||statusBytes[2]!=1||statusBytes[3]!=32){statusBytes.erase(statusBytes.begin());continue;}
                    auto word=[&](int offset){uint32_t v=0;for(int b=0;b<4;++b)v|=uint32_t(statusBytes[offset+b])<<(8*b);return v;};
                    FilterLog("ESP32 status: stop=%u (0 none/1 USB disable/2 optical timeout/3 button) flags=%u timeouts=%u edges=%u edge_gap_us=%u optical_age_ms=%u pulses=%u enables=%u",
                        statusBytes[4],statusBytes[5],word(8),word(12),word(16),word(20),word(24),word(28));
                    statusBytes.erase(statusBytes.begin(),statusBytes.begin()+32);
                }
                if(statusBytes.size()>128)statusBytes.clear();
            }
        }
        Sleep(50);
    }
    sendSerialSyncMarker(0x04);updateSerialSync(false,0);
}

void ParallaxRTTransformFilter::updateSerialSync(bool enabled, int comPort) {
    std::lock_guard<std::mutex> serialLock(serialMutex_);
    if (!enabled) {
        if (syncSerialPort_ != INVALID_HANDLE_VALUE) {
            CloseHandle(syncSerialPort_);
            syncSerialPort_ = INVALID_HANDLE_VALUE;
            currentComPort_ = -1;
            FilterLog("SerialSync: Closed COM port");
        }
        return;
    }

    if(syncSerialPort_==INVALID_HANDLE_VALUE && currentComPort_==comPort && GetTickCount64()<serialRetryAt_) return;
    if (syncSerialPort_ != INVALID_HANDLE_VALUE && currentComPort_ == comPort) {
        return; // Already open on the desired port
    }

    if (syncSerialPort_ != INVALID_HANDLE_VALUE) {
        CloseHandle(syncSerialPort_);
        syncSerialPort_ = INVALID_HANDLE_VALUE;
        currentComPort_ = -1;
    }

    wchar_t portDeviceName[32];
    swprintf_s(portDeviceName, L"\\\\.\\COM%d", comPort);
    HANDLE hSerial = CreateFileW(
        portDeviceName,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    if (hSerial == INVALID_HANDLE_VALUE) {
        static int s_lastFailedPort = -1;
        if (s_lastFailedPort != comPort) {
            FilterLog("SerialSync: Failed to open %ls (Error: %lu)", portDeviceName, GetLastError());
            s_lastFailedPort = comPort;
        }
        serialRetryAt_=GetTickCount64()+1000;
        currentComPort_ = comPort; // Retry at most once per second.
        return;
    }

    DCB dcbSerialParams{};
    dcbSerialParams.DCBlength = sizeof(dcbSerialParams);
    bool configured=GetCommState(hSerial,&dcbSerialParams)!=FALSE;
    dcbSerialParams.BaudRate=CBR_115200;dcbSerialParams.ByteSize=8;
    dcbSerialParams.StopBits=ONESTOPBIT;dcbSerialParams.Parity=NOPARITY;
    dcbSerialParams.fBinary=TRUE;dcbSerialParams.fParity=FALSE;
    dcbSerialParams.fOutxCtsFlow=FALSE;dcbSerialParams.fOutxDsrFlow=FALSE;
    dcbSerialParams.fOutX=FALSE;dcbSerialParams.fInX=FALSE;
    dcbSerialParams.fDsrSensitivity=FALSE;dcbSerialParams.fAbortOnError=FALSE;
    dcbSerialParams.fDtrControl=DTR_CONTROL_ENABLE;dcbSerialParams.fRtsControl=RTS_CONTROL_DISABLE;
    configured=configured && SetCommState(hSerial,&dcbSerialParams)!=FALSE;
    if(!configured) {
        FilterLog("SerialSync: COM%d configuration failed: %lu",comPort,GetLastError());
        CloseHandle(hSerial);currentComPort_=comPort;serialRetryAt_=GetTickCount64()+1000;return;
    }

    COMMTIMEOUTS timeouts{};
    timeouts.ReadIntervalTimeout=MAXDWORD; // Nonblocking diagnostic reads.
    timeouts.WriteTotalTimeoutConstant = 20; // Non-blocking: 2ms max write timeout
    timeouts.WriteTotalTimeoutMultiplier = 0;
    SetCommTimeouts(hSerial, &timeouts);

    lastSentPhaseUs_ = INT_MIN;
    syncSerialPort_ = hSerial;
    currentComPort_ = comPort;
    FilterLog("SerialSync: Successfully opened %ls at 115200 baud", portDeviceName);
}

void ParallaxRTTransformFilter::sendSerialSyncMarker(uint8_t marker) {
    std::lock_guard<std::mutex> serialLock(serialMutex_);
    if (syncSerialPort_ == INVALID_HANDLE_VALUE) return;
    const uint8_t packet[2] = { 0xAA, marker };
    DWORD bytesWritten = 0;
    if(!WriteFile(syncSerialPort_,packet,sizeof(packet),&bytesWritten,nullptr) || bytesWritten!=sizeof(packet)) {
        FilterLog("SerialSync: write failed/partial on COM%d error=%lu bytes=%lu/%zu; retrying",currentComPort_,GetLastError(),bytesWritten,sizeof(packet));
        CloseHandle(syncSerialPort_);syncSerialPort_=INVALID_HANDLE_VALUE;
        serialRetryAt_=GetTickCount64()+1000;
    }
}

bool ParallaxRTTransformFilter::sendSerialPhase(int32_t offsetUs) {
    std::lock_guard<std::mutex> serialLock(serialMutex_);
    if (syncSerialPort_ == INVALID_HANDLE_VALUE) return false;
    // 协议: 0xAA 0x03 <int16 big-endian>
    const uint16_t raw = static_cast<uint16_t>(static_cast<int16_t>(offsetUs));
    const uint8_t packet[4] = {
        0xAA, 0x03,
        static_cast<uint8_t>((raw >> 8) & 0xFF),
        static_cast<uint8_t>(raw & 0xFF)
    };
    DWORD bytesWritten = 0;
    if(!WriteFile(syncSerialPort_,packet,sizeof(packet),&bytesWritten,nullptr) || bytesWritten!=sizeof(packet)) {
        FilterLog("SerialSync: write failed/partial on COM%d error=%lu bytes=%lu/%zu; retrying",currentComPort_,GetLastError(),bytesWritten,sizeof(packet));
        CloseHandle(syncSerialPort_);syncSerialPort_=INVALID_HANDLE_VALUE;
        serialRetryAt_=GetTickCount64()+1000;
        return false;
    }
    return true;
}

HRESULT ParallaxRTTransformFilter::getMediaType(int iPosition, AM_MEDIA_TYPE* pmt) {
    if (!pmt) return E_POINTER;
    if (iPosition < 0 || iPosition > 3) return VFW_S_NO_MORE_ITEMS;

    memset(pmt, 0, sizeof(AM_MEDIA_TYPE));
    pmt->majortype = MEDIATYPE_Video;
    pmt->subtype = (iPosition % 2 == 0) ? MEDIASUBTYPE_RGB32 : MEDIASUBTYPE_RGB24;
    pmt->formattype = FORMAT_VideoInfo;
    pmt->bFixedSizeSamples = TRUE;
    pmt->bTemporalCompression = FALSE;
    pmt->cbFormat = sizeof(VIDEOINFOHEADER);
    pmt->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(sizeof(VIDEOINFOHEADER)));
    if (!pmt->pbFormat) return E_OUTOFMEMORY;
    memset(pmt->pbFormat, 0, sizeof(VIDEOINFOHEADER));

    auto* vih = reinterpret_cast<VIDEOINFOHEADER*>(pmt->pbFormat);
    const int bpp = (iPosition % 2 == 0) ? 32 : 24;

    VideoFormatInfo info;
    if (extractVideoFormatInfo(inputPin_->currentMediaType(), info)) {
        vih->bmiHeader.biWidth = info.width;
        vih->bmiHeader.biHeight = -info.height; // OpenCV output buffers are top-down.
        vih->AvgTimePerFrame = info.avgTimePerFrame;
    } else {
        // Fallback default 1920x1080 for initial pin connection negotiation
        vih->bmiHeader.biWidth = 1920;
        vih->bmiHeader.biHeight = -1080;
        vih->AvgTimePerFrame = 166666; // ~60fps
    }

    const auto layout=FilterConfigManager::instance().getConfig();
    {const auto size=videoSuperResolutionTarget({vih->bmiHeader.biWidth,std::abs(vih->bmiHeader.biHeight)});vih->bmiHeader.biWidth=size.width;vih->bmiHeader.biHeight=-size.height;}
    if(layout.filterEnabled&&layout.mode==5)vih->AvgTimePerFrame=83333;
    // PotPlayer owns shutter conversion. Preserve the source frame cadence.
    if(layout.filterEnabled && !layout.halfStereo) {
        if(layout.mode==1 || layout.mode==2) vih->bmiHeader.biWidth*=2;
        else if(layout.mode==4) vih->bmiHeader.biHeight*=2;
    }
    vih->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    vih->bmiHeader.biPlanes = 1;
    vih->bmiHeader.biBitCount = static_cast<WORD>(bpp);
    vih->bmiHeader.biCompression = BI_RGB;
    const size_t rowStride =
        ((static_cast<size_t>(vih->bmiHeader.biWidth) * bpp + 31) / 32) * 4;
    const size_t imageSize = rowStride * static_cast<size_t>(abs(vih->bmiHeader.biHeight));
    if (imageSize > static_cast<size_t>(std::numeric_limits<LONG>::max())) {
        freeMediaType(*pmt);
        return VFW_E_BUFFER_OVERFLOW;
    }
    // Empty rectangles mean the entire image. Explicit rectangles are relative
    // to the original connection and may crop a later Full stereo sample.
    SetRectEmpty(&vih->rcSource);
    SetRectEmpty(&vih->rcTarget);
    vih->bmiHeader.biSizeImage = static_cast<DWORD>(imageSize);
    pmt->lSampleSize = vih->bmiHeader.biSizeImage;
    if(iPosition>=2){
        auto* extended=static_cast<VIDEOINFOHEADER2*>(CoTaskMemAlloc(sizeof(VIDEOINFOHEADER2)));
        if(!extended){freeMediaType(*pmt);return E_OUTOFMEMORY;}*extended={};
        extended->rcSource=vih->rcSource;extended->rcTarget=vih->rcTarget;
        extended->dwBitRate=vih->dwBitRate;extended->AvgTimePerFrame=vih->AvgTimePerFrame;extended->bmiHeader=vih->bmiHeader;
        DWORD x=info.width>0?info.width:1920,y=info.height>0?info.height:1080;
        const auto& source=inputPin_->currentMediaType();
        if(source.formattype==FORMAT_VideoInfo2&&source.cbFormat>=sizeof(VIDEOINFOHEADER2)){
            const auto* original=reinterpret_cast<const VIDEOINFOHEADER2*>(source.pbFormat);
            if(original->dwPictAspectRatioX&&original->dwPictAspectRatioY){x=original->dwPictAspectRatioX;y=original->dwPictAspectRatioY;}
        }
        if(layout.filterEnabled&&!layout.halfStereo){if(layout.mode==1||layout.mode==2)x*=2;else if(layout.mode==4)y*=2;}
        extended->dwPictAspectRatioX=x;extended->dwPictAspectRatioY=y;
        CoTaskMemFree(pmt->pbFormat);pmt->pbFormat=reinterpret_cast<BYTE*>(extended);pmt->cbFormat=sizeof(*extended);pmt->formattype=FORMAT_VideoInfo2;
    }


    return S_OK;
}

HRESULT ParallaxRTTransformFilter::processSample(IMediaSample* pSample) {
    if (!pSample) return E_POINTER;
    std::lock_guard<std::mutex> lock(processMutex_); 
    if(!aiThread_.joinable()){
        aiThread_=std::thread(&ParallaxRTTransformFilter::aiInferenceLoop,this);
        FilterLog("Inference worker started on first sample");
    }
    if(!serialThread_.joinable()){
        serialThread_=std::thread(&ParallaxRTTransformFilter::serialControlLoop,this);
        FilterLog("Serial worker started on first sample");
    }


    BYTE* pSrc = nullptr;
    if (FAILED(pSample->GetPointer(&pSrc)) || !pSrc) {
        return S_OK;
    }

    AM_MEDIA_TYPE* attachedType = nullptr;
    const HRESULT attachedTypeHr = pSample->GetMediaType(&attachedType);
    std::unique_ptr<AM_MEDIA_TYPE, decltype(&freeAllocatedMediaType)> dynamicType(
        attachedType, &freeAllocatedMediaType);
    const AM_MEDIA_TYPE& inMt = (attachedTypeHr == S_OK && dynamicType)
        ? *dynamicType
        : inputPin_->currentMediaType();

    VideoFormatInfo info;
    if (!extractVideoFormatInfo(inMt, info) || info.width <= 0 || info.height <= 0) {
        FilterLog("processSample: invalid input media type (dynamic hr=0x%08X)", attachedTypeHr);
        return S_OK;
    }

    const long actualLength = pSample->GetActualDataLength();
    const long sampleCapacity = pSample->GetSize();
    const bool hasActualLength = actualLength > 0;
    const size_t availableBytes = static_cast<size_t>(
        hasActualLength ? actualLength : std::max(0L, sampleCapacity));
    size_t inputStride = 0;
    size_t requiredInputBytes = 0;
    if (!calculateInputLayout(inMt, info, inputStride, requiredInputBytes)) {
        FilterLog("processSample: unsupported or invalid input layout, res=%dx%d subtype=%08X bpp=%d fourcc=0x%08X",
                  info.width, info.height, inMt.subtype.Data1, info.bpp, info.compression);
        return S_OK;
    }

    const GUID& subtype = inMt.subtype;
    const DWORD fourcc = info.compression;

    if (hasActualLength) {
        inferUniform2xSizeMismatch(inMt, info, availableBytes, inputStride, requiredInputBytes);
        // Sample lengths can include allocator tail padding. They are a
        // capacity bound, not a declaration of per-row pitch. Honor the media
        // type's storage width (including explicit padded surfaces) instead.
    }

    if (availableBytes < requiredInputBytes || sampleCapacity < 0 ||
        static_cast<size_t>(sampleCapacity) < requiredInputBytes) {
        FilterLog("processSample: input sample too small, media=%dx%d subtype=%08X actual=%ld capacity=%ld required=%zu",
                  info.width, info.height, inMt.subtype.Data1, actualLength,
                  sampleCapacity, requiredInputBytes);
        return S_OK;
    }

    // Use the final dimensions after sample-layout correction, not the original media type.
    const int width = info.width;
    const int height = info.height;
    if(frameCount_==0)FilterLog("Input layout: visible=%dx%d storage=%dx%d stride=%zu required=%zu",width,height,info.surfaceWidth,info.surfaceHeight,inputStride,requiredInputBytes);
    if (frameCount_ == 0 || frameCount_ % 100 == 0) {
        VideoFormatInfo outInfo;
        const bool haveOutputInfo = extractVideoFormatInfo(outputPin_->currentMediaType(), outInfo);
        FilterLog("processSample frame %zu: input=%dx%d subtype=%08X actual=%ld capacity=%ld required=%zu output=%dx%d subtype=%08X sample=%lu dynamicType=%d",
                  frameCount_, width, height, subtype.Data1, actualLength, sampleCapacity,
                  requiredInputBytes,
                  haveOutputInfo ? outInfo.width : 0,
                  haveOutputInfo ? outInfo.height : 0,
                  outputPin_->currentMediaType().subtype.Data1,
                  static_cast<unsigned long>(outputPin_->currentMediaType().lSampleSize),
                  dynamicType ? 1 : 0);
    }

    auto cfg = FilterConfigManager::instance().getConfig();
    // Start/consume async preparation before deciding the temporary output mode.
    if(cfg.filterEnabled && cfg.mode!=6) ensureAIModelLoaded(cfg.modelSelection,cfg.aiResolution);
    const bool preparingModel = modelLoad_ != nullptr;
    if(preparingModel) cfg.mode=6; // Local override only; preserve the user's selected format.

    const int diagnostic=filterDiagnosticMode();
    if(diagnosticMode_!=diagnostic){
        diagnosticMode_=diagnostic;diagnosticRenderCache_.release();diagnosticFrozen_.release();diagnosticSubmitted_.release();for(auto& p:diagnosticPatterns_)p.release();requestTemporalReset();
        {std::lock_guard<std::mutex> diagnosticLock(aiMutex_);aiPending_=false;pendingDepth_=DepthJob{};}
        FilterLog("Diagnostic mode=%d (0 normal, 1 passthrough, 2 inference only, 3 render only)",diagnostic);
    }
    if(processingOption_!=cfg.renderResolution || processingWidth_!=width || processingHeight_!=height) {
        processingOption_=cfg.renderResolution;processingWidth_=width;processingHeight_=height;
        const int initial=width>2560 || height>1440 ? 0 : width>1920 || height>1080 ? 1 :
            width>1280 || height>720 ? 2 : 3;
        autoResolution_.reset(initial); lastProcessingOutput_={}; requestTemporalReset();
    }
    const int workingPreset=cfg.filterEnabled ? processingPreset(cfg.renderResolution,autoResolution_.level) : 0;
    int limitW,limitH;processingLimits(workingPreset,limitW,limitH);
    const double workingScale=workingPreset==0 ? 1.0 :
        std::min(1.0,std::min(double(limitW)/width,double(limitH)/height));
    const cv::Size workingSize(workingScale>=1 ? width : std::max(2,int(width*workingScale)/2*2),
        workingScale>=1 ? height : std::max(2,int(height*workingScale)/2*2));
    cv::Mat inputFrame;
    try {
        if (subtype == MEDIASUBTYPE_NV12_CUSTOM || fourcc == MAKEFOURCC('N','V','1','2')) {
            cv::Mat nv12(height + height / 2, width, CV_8UC1, pSrc, inputStride);
            cv::cvtColor(nv12, inputFrame, cv::COLOR_YUV2BGR_NV12);
        } else if (subtype == MEDIASUBTYPE_YV12_CUSTOM || fourcc == MAKEFOURCC('Y','V','1','2')) {
            cv::Mat yv12(height + height / 2, width, CV_8UC1, pSrc, inputStride);
            cv::cvtColor(yv12, inputFrame, cv::COLOR_YUV2BGR_YV12);
        } else if (subtype == MEDIASUBTYPE_YUY2_CUSTOM || fourcc == MAKEFOURCC('Y','U','Y','2')) {
            cv::Mat yuy2(height, width, CV_8UC2, pSrc, inputStride);
            cv::cvtColor(yuy2, inputFrame, cv::COLOR_YUV2BGR_YUY2);
        } else if (subtype == MEDIASUBTYPE_RGB24 || info.bpp == 24) {
            inputFrame = cv::Mat(height, width, CV_8UC3, pSrc, inputStride).clone();
            if (!info.isTopDown) {
                cv::flip(inputFrame, inputFrame, 0);
            }
        } else if (subtype == MEDIASUBTYPE_RGB32 || info.bpp == 32) {
            cv::Mat bgra(height, width, CV_8UC4, pSrc, inputStride);
            if(workingSize!=bgra.size()) {
                cv::Mat reduced;cv::resize(bgra,reduced,workingSize,0,0,cv::INTER_AREA);
                cv::cvtColor(reduced,inputFrame,cv::COLOR_BGRA2BGR);
            } else cv::cvtColor(bgra, inputFrame, cv::COLOR_BGRA2BGR);
            if (!info.isTopDown) {
                cv::flip(inputFrame, inputFrame, 0);
            }
        }
    } catch (const cv::Exception& ex) {
        FilterLog("processSample: input pixel conversion failed for %dx%d subtype=%08X: %s",
                  width, height, subtype.Data1, ex.what());
        return S_OK;
    }

    if(!inputFrame.empty() && inputFrame.size()!=workingSize)
        cv::resize(inputFrame,inputFrame,workingSize,0,0,cv::INTER_AREA);
    if (inputFrame.empty() || inputFrame.size()!=workingSize) {
        FilterLog("processSample: conversion produced invalid frame %dx%d for input %dx%d",
                  inputFrame.cols, inputFrame.rows, width, height);
        return S_OK;
    }

    cv::Size vsrTarget=inputFrame.size();
    const int activeVsr=cfg.filterEnabled?cfg.videoSuperResolution:0;
    if(activeVsr){MONITORINFO m{sizeof(m)};POINT origin{};if(GetMonitorInfoW(MonitorFromPoint(origin,MONITOR_DEFAULTTOPRIMARY),&m)){const double factor=std::max(1.,std::min({2.,double(m.rcMonitor.right-m.rcMonitor.left)/inputFrame.cols,double(m.rcMonitor.bottom-m.rcMonitor.top)/inputFrame.rows}));vsrTarget={int(inputFrame.cols*factor)/2*2,int(inputFrame.rows*factor)/2*2};}}
    const cv::Mat enhancedFrame=superResolution_.enhance(inputFrame,activeVsr,vsrTarget);
    const auto frameArrival = std::chrono::steady_clock::now();
    cv::Mat motionGuide, smallFrame;
    cv::resize(inputFrame, smallFrame, cv::Size(160, 90), 0, 0, cv::INTER_AREA);
    cv::cvtColor(smallFrame, motionGuide, cv::COLOR_BGR2GRAY);
    cv::Mat motionDifference(motionGuide.size(), CV_8UC1, cv::Scalar(255));
    float motionScore = 0.0f;
    const uint64_t generation = temporalGeneration_.load();
    bool reset = generation != appliedTemporalGeneration_ ||
                 pSample->IsDiscontinuity() == S_OK;
    if (!previousMotionGuide_.empty() && !reset) {
        cv::absdiff(motionGuide, previousMotionGuide_, motionDifference);
        motionScore = static_cast<float>(cv::mean(motionDifference)[0] / 255.0);
        // Small fast objects should bypass cadence even when the whole-frame mean is low.
        const double movingArea = static_cast<double>(cv::countNonZero(motionDifference > 16)) /
                                  static_cast<double>(motionDifference.total());
        const float meanMotion = motionScore;
        if (movingArea > 0.008) motionScore = std::max(motionScore, 0.03f);
        reset = meanMotion > 0.25f &&
            cv::countNonZero(motionDifference > 40) > motionDifference.total() * 0.65;
    }
    if (reset) {
        if(generation!=appliedTemporalGeneration_) shutterFallbackTime_=0;
        videoWorkMs_.store(0);playbackRatio_.store(1);depthUpdateHz_.store(0);previousDelivery_={};
        appliedTemporalGeneration_ = temporalGeneration_.fetch_add(1) + 1;
        cachedRawDepth_.release(); cachedDepthGuide_.release();
        resetTemporalOnRender_ = true;
        mismatchGuard_.reset(); stabilizedCachedDepth_.release();
        stabilizedDepthFrame_ = static_cast<size_t>(-1);
    }
    if (reset || cfg.mode != 3 || !cfg.filterEnabled || !cfg.antiFlicker ||
        cfg.rawDepthComparison) {
        previewDepthHistory_.release();
    }
    previousMotionGuide_ = motionGuide.clone();
    cv::Mat rendered;

    if(diagnostic==5 && cfg.filterEnabled) {
        if(diagnosticPatterns_[0].empty() || reset) {
            cv::hconcat(inputFrame,inputFrame,diagnosticPatterns_[0]);
            diagnosticPatterns_[0].convertTo(diagnosticPatterns_[1],-1,0.8,20);
            diagnosticPatternEpoch_=std::chrono::steady_clock::now();
            diagnosticSubmitted_.release();
        }
        const int hz=renderDiagnosticRate()>0?renderDiagnosticRate():5;
        const auto ticks=static_cast<long long>(std::chrono::duration<double>(std::chrono::steady_clock::now()-diagnosticPatternEpoch_).count()*hz);
        rendered=diagnosticPatterns_[ticks&1];
    } else if (!cfg.filterEnabled || diagnostic==1 || cfg.mode==6) {
        // Filter disabled: smooth 2D passthrough
        rendered = inputFrame;
    } else {
        const int curEpoch = FilterConfigManager::instance().getConfigEpoch();
        // Downloads can become ready without a settings change. The loader's
        // fast path avoids rebuilding an unchanged session on each frame.
        if(diagnostic<3)ensureAIModelLoaded(cfg.modelSelection, cfg.aiResolution);
        if(temporalGeneration_.load()!=appliedTemporalGeneration_) {
            appliedTemporalGeneration_=temporalGeneration_.load();
            resetTemporalOnRender_=true;
        }
        lastLoadedConfigEpoch_ = curEpoch;
        if (!estimator_ && diagnostic<3) {
            // Model loading or unavailable: smooth 2D passthrough
            rendered = enhancedFrame;
        } else {
            if(diagnostic<3) {
                std::lock_guard<std::mutex> aiLock(aiMutex_);
                if (aiResultReady_) {
                    if (completedDepth_.generation == temporalGeneration_.load() &&
                        completedDepth_.session == estimator_ && completedDepth_.stabilize == (cfg.antiFlicker&&!cfg.rawDepthComparison) && completedDepth_.rawComparison==cfg.rawDepthComparison) {
                        cachedRawDepth_ = completedDepth_.depth;
                        cachedDepthGuide_ = completedDepth_.guide;
                        cachedDepthFrame_ = completedDepth_.frame;
                        cachedDepthTime_ = completedDepth_.arrival;
                        cachedInferenceMs_ = completedDepth_.inferenceMs;
                    }
                    completedDepth_ = DepthJob{};
                    aiResultReady_ = false;
                }
                // A single replaceable pending slot prevents a growing backlog.
                pendingDepth_ = DepthJob{};
                pendingDepth_.rgb = inputFrame;
                pendingDepth_.guide = motionGuide;
                pendingDepth_.session = estimator_;
                pendingDepth_.frame = frameCount_;
                pendingDepth_.generation = temporalGeneration_.load();
                pendingDepth_.arrival = frameArrival;
                pendingDepth_.performance = cfg.aiResolution;
                pendingDepth_.frameMs = info.avgTimePerFrame/10000.0;
                pendingDepth_.motion = motionScore;
                pendingDepth_.stabilize = cfg.antiFlicker&&!cfg.rawDepthComparison;
                pendingDepth_.rawComparison=cfg.rawDepthComparison;
                pendingDepth_.faceEnhancement=cfg.faceDepthEnhancement;
                aiPending_ = true;
            }
            aiCv_.notify_one();
            cv::Mat rawDepth = diagnostic>=3 ? cv::Mat(518,518,CV_32F,cv::Scalar(0.65f)) : cachedRawDepth_;

            if (rawDepth.empty() || diagnostic==2) {
                // If depth isn't ready, pass through until it is
                rendered = enhancedFrame;
            } else {
                // DIBR Rendering parameters
                DibrParameters dibr;
                dibr.maxDisparity = static_cast<float>(cfg.maxDisparity)*enhancedFrame.cols/width;
                dibr.focusDepth = static_cast<float>(cfg.focusPercent) / 100.0f;
                // Background stabilization already ran once on the inference worker.
                // The old per-video-frame path uploaded a full zero-weight map;
                // disabling this second blend is equivalent and avoids that copy.
                dibr.enableTemporalSmoothing = false;
                dibr.temporalAlpha = 0.85f; // Range stability is independent of pixel history.
                dibr.resetTemporal = resetTemporalOnRender_;
                if (resetTemporalOnRender_) disparityRampStart_ = frameArrival;
                resetTemporalOnRender_ = false;
                const float ramp = std::clamp(static_cast<float>(
                    std::chrono::duration<double>(frameArrival-disparityRampStart_).count()/0.25),0.0f,1.0f);
                dibr.maxDisparity *= 0.35f+0.65f*ramp*ramp*(3.0f-2.0f*ramp);
                if(diagnostic>=3 || stabilizedDepthFrame_!=cachedDepthFrame_ || stabilizedCachedDepth_.empty() || lastBackgroundEnabled_!=cfg.antiFlicker) {
                    stabilizedCachedDepth_=rawDepth; // Already normalized/stabilized on the worker.
                    stabilizedDepthFrame_=cachedDepthFrame_;lastBackgroundEnabled_=cfg.antiFlicker;
                }
                // Reject stale moving silhouettes locally instead of delaying RGB playback.
                const double depthAgeMs = std::chrono::duration<double, std::milli>(
                    frameArrival - cachedDepthTime_).count();
                rawDepth = diagnostic>=3 || cfg.mode == 3 || !cfg.depthMismatchProtection ? stabilizedCachedDepth_ :
                    mismatchGuard_.update(stabilizedCachedDepth_, cachedDepthGuide_,
                        motionGuide, dibr.focusDepth, depthAgeMs);
                if (!cfg.depthMismatchProtection) mismatchGuard_.reset();
                dibr.depthNormalized=true;
                dibr.depthUpdated=true;
                if (frameCount_ % 120 == 0) {
                    FilterLog("Async guarded depth: video=%zu depth=%zu age=%.1fms inference=%.1fms motion=%.3f",
                        frameCount_, cachedDepthFrame_, depthAgeMs, cachedInferenceMs_, motionScore);
                }
                
                dibr.occlusionFillOffsetPixels = cfg.occlusionFillOffsetPixels;
                static thread_local int lastFillOffset=-1;
                if(lastFillOffset!=cfg.occlusionFillOffsetPixels){lastFillOffset=cfg.occlusionFillOffsetPixels;FilterLog("Live occlusion fill offset=%d px, mode=%d",lastFillOffset,cfg.mode);}
                dibr.swapEyes = cfg.swapEyes;

                OutputMode outMode = OutputMode::Anaglyph;
                if (cfg.mode == 1 || cfg.mode == 2) outMode = cfg.dualDisplayOutput?OutputMode::FullSbs:(cfg.halfStereo ? OutputMode::HalfSbs : OutputMode::FullSbs);
                else if (cfg.mode == 5) outMode = OutputMode::FullSbs;
                else if (cfg.mode == 3) outMode = OutputMode::DepthMap;
                else if (cfg.mode == 4) outMode = cfg.halfStereo ? OutputMode::TopAndBottom : OutputMode::FullTopAndBottom;

                try {
                    const auto renderStart = std::chrono::steady_clock::now();
                    if (outMode == OutputMode::DepthMap) {
                        // Model-depth preview must not contain protection masks or current-RGB relief.
                        cv::Mat previewDepth = rawDepth;
                        if (cfg.antiFlicker && !cfg.rawDepthComparison && diagnostic == 0) {
                            const double elapsed = std::chrono::duration<double, std::milli>(
                                frameArrival - previewDepthTime_).count();
                            if (previewDepthHistory_.size() == rawDepth.size() &&
                                elapsed > 0.0 && elapsed < 250.0 && motionScore < 0.10f) {
                                const double motion = std::clamp((motionScore - 0.03) / 0.07, 0.0, 1.0);
                                const double history = (1.0 - motion) * std::exp(-elapsed / 85.0);
                                cv::addWeighted(previewDepthHistory_, history,
                                    rawDepth, 1.0 - history, 0.0, previewDepthHistory_);
                            } else {
                                rawDepth.copyTo(previewDepthHistory_);
                            }
                            previewDepthTime_ = frameArrival;
                            previewDepth = previewDepthHistory_;
                        }
                        rendered = renderDepthPreview(previewDepth, inputFrame.size(), cfg.depthPreviewAntialias);
                    } else {
                        const int rate=renderDiagnosticRate(),backend=renderDiagnosticMode();
                        const auto now=std::chrono::steady_clock::now();
                        const bool reuse=rate>0&&!diagnosticRenderCache_.empty()&&!dibr.resetTemporal&&
                            diagnosticRenderEpoch_==curEpoch&&diagnosticRenderRate_==rate&&diagnosticRenderBackend_==backend&&
                            diagnosticRenderCache_.rows>0&&
                            std::chrono::duration<double>(now-diagnosticRenderTime_).count()<1.0/rate;
                        if(reuse)rendered=diagnosticRenderCache_;
                        else {
                            rendered = renderStereoBounded(enhancedFrame, rawDepth, dibr, outMode, 0);
                            diagnosticRenderCache_=rendered;diagnosticRenderTime_=std::chrono::steady_clock::now();
                            diagnosticRenderEpoch_=curEpoch;diagnosticRenderRate_=rate;diagnosticRenderBackend_=backend;
                        }
                    }
                    if (frameCount_ % 120 == 0) {
                        FilterLog("Render budget: render=%.1fms prepare=%.1fms cadence=%d",
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-renderStart).count(),
                            std::chrono::duration<double, std::milli>(renderStart-frameArrival).count(), cfg.aiResolution);
                    }
                } catch (const std::exception& ex) {
                    static bool s_loggedRenderError = false;
                    if (!s_loggedRenderError) {
                        FilterLog("renderStereoFromRawDepth exception: %s", ex.what());
                        s_loggedRenderError = true;
                    }
                    rendered = enhancedFrame;
                }
            }
        }
    }

    // Stage A computes stereo but publishes only the initial unchanged RGB pair.
    if(diagnostic==4) {
        if(diagnosticFrozen_.empty() || reset) {cv::hconcat(inputFrame,inputFrame,diagnosticFrozen_);diagnosticSubmitted_.release();}
        rendered=diagnosticFrozen_;
    }
    // Stage comparisons update the repeat worker only when a new cached image exists.
    // Skip conversion/allocation/queueing for held images; the worker continues 120 Hz.
    if(cfg.mode==5 && diagnostic>=3 && state_.load()==State_Running && !reset &&
       !diagnosticSubmitted_.empty() && rendered.data==diagnosticSubmitted_.data) {
        REFERENCE_TIME start=0,end=0;HRESULT pace=S_OK;
        if(SUCCEEDED(pSample->GetTime(&start,&end)))pace=outputPin_->paceShutterSource(end);
        FilterConfigManager::instance().updateTelemetry(outputPin_->shutterFps(),width,height,width,height,true,false);
        ++frameCount_;return pace;
    }
    // Temporary weak stereo uses this frame only, never another shot's geometry.
    if (cfg.filterEnabled && diagnostic!=1 && diagnostic!=2 && (rendered.data == inputFrame.data || rendered.data == enhancedFrame.data) && cfg.mode != 3 && cfg.mode!=6) {
        DibrParameters provisional;
        provisional.focusDepth=cfg.focusPercent/100.0f;
        provisional.maxDisparity=std::min(8.0f,static_cast<float>(cfg.maxDisparity))*enhancedFrame.cols/width;
        provisional.depthNormalized=true; provisional.enableTemporalSmoothing=false;
         provisional.swapEyes=cfg.swapEyes;
        provisional.resetTemporal=true;
        const float offset=provisional.focusDepth<0.9f ? 0.08f : -0.08f;
        cv::Mat plane(2,2,CV_32F,cv::Scalar(provisional.focusDepth+offset));
        const auto mode=cfg.mode==4 ? (cfg.halfStereo?OutputMode::TopAndBottom:OutputMode::FullTopAndBottom) :
            (cfg.mode==5?OutputMode::FullSbs:(cfg.mode==1 || cfg.mode==2 ? (cfg.halfStereo?OutputMode::HalfSbs:OutputMode::FullSbs) : OutputMode::Anaglyph));
        try { rendered=renderStereoBounded(enhancedFrame,plane,provisional,mode,0); }
        catch (const std::exception&) { rendered=enhancedFrame; }
    }

    // A missing depth result after seek/start must retain the selected packing.
    // Both eyes receive this very same current RGB frame with zero disparity.
    if (cfg.filterEnabled && (rendered.data == inputFrame.data || rendered.data == enhancedFrame.data)) {
        if (cfg.mode == 1 || cfg.mode == 2 || cfg.mode==5) {
            cv::Mat eye=enhancedFrame;
            if(cfg.halfStereo&&cfg.mode!=5) cv::resize(enhancedFrame,eye,cv::Size(std::max(1,enhancedFrame.cols/2),enhancedFrame.rows),0,0,cv::INTER_AREA);
            cv::hconcat(eye, eye, rendered);
        } else if (cfg.mode == 4) {
            cv::Mat eye;
            cv::resize(enhancedFrame, eye, cv::Size(enhancedFrame.cols, cfg.halfStereo?std::max(1,enhancedFrame.rows/2):enhancedFrame.rows),0,0,cv::INTER_AREA);
            cv::vconcat(eye, eye, rendered);
        } else if (cfg.mode == 3) {
            rendered = cv::Mat(enhancedFrame.size(), CV_8UC3, cv::Scalar(128,128,128));
        }
    }

    if (rendered.empty()) {
        FilterLog("processSample: renderer returned an empty frame");
        return S_OK;
    }

    if(cfg.dualDisplayOutput&&!cfg.captureOutputActive&&cfg.filterEnabled&&(cfg.mode==2||cfg.mode==5)){
        auto resolve=[](const wchar_t* name){struct Search{const wchar_t* name;HMONITOR found;} search{name,nullptr};EnumDisplayMonitors(nullptr,nullptr,[](HMONITOR m,HDC,LPRECT,LPARAM p)->BOOL{auto* s=reinterpret_cast<Search*>(p);MONITORINFOEXW i{};i.cbSize=sizeof(i);if(GetMonitorInfoW(m,&i)&&!wcscmp(i.szDevice,s->name))s->found=m;return TRUE;},reinterpret_cast<LPARAM>(&search));return search.found;};
        auto left=resolve(cfg.leftOutputDevice),right=resolve(cfg.rightOutputDevice);
        if(left&&right&&left!=right){nativeLeft_.fixedEye(0);nativeRight_.fixedEye(1);nativeLeft_.outputMonitor(left);nativeRight_.outputMonitor(right);nativeLeft_.submit(rendered,2,inputFrame.cols,inputFrame.rows,0);nativeRight_.submit(rendered,2,inputFrame.cols,inputFrame.rows,0);}else{nativeLeft_.stop();nativeRight_.stop();}
    }else{nativeLeft_.stop();nativeRight_.stop();}

    if(cfg.filterEnabled&&cfg.mode==6&&cfg.videoSuperResolution)rendered=enhancedFrame;
    const HRESULT layoutHr=outputPin_->refreshLayout();
    if(FAILED(layoutHr)) { FilterLog("Output layout change rejected: 0x%08X; reopen video to renegotiate",layoutHr); return layoutHr; }
    const auto& outMt = outputPin_->currentMediaType();
    VideoFormatInfo outInfo;
    if (!extractVideoFormatInfo(outMt, outInfo) || outInfo.width <= 0 || outInfo.height <= 0 ||
        (outMt.subtype != MEDIASUBTYPE_RGB24 && outMt.subtype != MEDIASUBTYPE_RGB32)) {
        FilterLog("processSample: invalid negotiated output media type subtype=%08X",
                  outMt.subtype.Data1);
        return VFW_E_INVALIDMEDIATYPE;
    }
    const bool hardwareSync=cfg.filterEnabled && cfg.serialSyncEnabled && (cfg.mode==1 || cfg.mode==2 || cfg.mode==4 || cfg.mode==5);
    serialWanted_=hardwareSync && state_.load()==State_Running;
    const int targetWidth=outInfo.width,targetHeight=outInfo.height;
    const bool shutter=cfg.filterEnabled&&cfg.mode==5; // Expand the cached stereo pair on a rational 120 Hz grid.
    if(shutter != lastShutterActive_) {
        outputPin_->shutterPlayback(shutter && state_.load()==State_Running);
        lastShutterActive_ = shutter;
    }
    bool repeatQueued=false;
    HRESULT hr=S_OK;
    if(shutter && state_.load()==State_Running && pSample->IsPreroll()!=S_OK) {
        REFERENCE_TIME start=0,end=0;
        if(FAILED(pSample->GetTime(&start,&end))) {start=shutterFallbackTime_;end=start+info.avgTimePerFrame;}
        if(end<=start) end=start+info.avgTimePerFrame;
        shutterFallbackTime_=end;
        const double work=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-frameArrival).count();
        videoWorkMs_=videoWorkMs_.load()*0.9+work*0.1;
        const HRESULT queued=outputPin_->submitShutterPair(rendered,start,end);
        repeatQueued=queued!=S_FALSE || !outputPin_->synchronousLayoutPending();
        if(repeatQueued) {hr=queued;if(queued==S_OK&&diagnostic>=3)diagnosticSubmitted_=rendered;}
        // The first sample of a dynamic layout must be acknowledged by the renderer.
    }
    if(!repeatQueued) {
    // Cache the packed pair once; each subframe only copies/resizes one eye.
    bool firstOutput=true;
    for(auto& surface:eyeSurfaces_)surface.beginSource();
    // Helper to deliver a single subframe / frame
    auto deliverSubSample = [&](const cv::Mat& srcFrame, REFERENCE_TIME tSubStart, REFERENCE_TIME tSubStop, int eye=-1) -> HRESULT {
        cv::Mat frameToDeliver = srcFrame;
        if (!outputPin_->allocator()) {
            FilterLog("deliverSubSample: outputPin_->allocator is null!");
            return S_OK;
        }
        const auto allocatorStart=std::chrono::steady_clock::now();
        IMediaSample* pOutSample = nullptr;
        HRESULT hrAlloc = outputPin_->allocator()->GetBuffer(&pOutSample, nullptr, nullptr, 0);
        if (hrAlloc == VFW_E_NOT_COMMITTED) {
            const HRESULT commitHr = outputPin_->allocator()->Commit();
            if (SUCCEEDED(commitHr) || commitHr == VFW_E_ALREADY_COMMITTED) {
                hrAlloc = outputPin_->allocator()->GetBuffer(&pOutSample, nullptr, nullptr, 0);
            }
        }
        if (FAILED(hrAlloc) || !pOutSample) {
            FilterLog("deliverSubSample: allocator GetBuffer failed: hr=0x%08X", hrAlloc);
            return S_OK;
        }

        const double allocatorWait=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-allocatorStart).count();
        static thread_local auto allocatorLogged=std::chrono::steady_clock::time_point{};
        if(allocatorWait>20 && std::chrono::steady_clock::now()-allocatorLogged>std::chrono::seconds(1)){
            allocatorLogged=std::chrono::steady_clock::now();
            FilterLog("Output allocator stall: %.2fms",allocatorWait);
        }
        BYTE* pDst = nullptr;
        outputPin_->adoptSampleLayout(pOutSample);
        extractVideoFormatInfo(outputPin_->currentMediaType(),outInfo);
        HRESULT hrPtr = pOutSample->GetPointer(&pDst);
        const bool outIsRgb24 = (outMt.subtype == MEDIASUBTYPE_RGB24);
        const size_t bytesPerPixel = outIsRgb24 ? 3u : 4u;
        const size_t outSurfaceWidth = static_cast<size_t>(outInfo.surfaceWidth > 0 ? outInfo.surfaceWidth : outInfo.width);
        const size_t outSurfaceHeight = static_cast<size_t>(outInfo.surfaceHeight > 0 ? outInfo.surfaceHeight : outInfo.height);
        const size_t outputStride =
            ((outSurfaceWidth * bytesPerPixel + 3) / 4) * 4;
        const size_t requiredOutputBytes = outputStride * outSurfaceHeight;
        const long outputCapacity = pOutSample->GetSize();
        if (FAILED(hrPtr) || !pDst || outputCapacity < 0 ||
            static_cast<size_t>(outputCapacity) < requiredOutputBytes ||
            requiredOutputBytes > static_cast<size_t>(std::numeric_limits<LONG>::max())) {
            FilterLog("deliverSubSample: invalid output buffer capacity=%ld required=%zu hr=0x%08X",
                      outputCapacity, requiredOutputBytes, hrPtr);
            pOutSample->Release();
            return S_OK;
        }

        // Extra allocator capacity reserves Full stereo; it must not be interpreted as row padding.
        const size_t effectiveOutputStride = outputStride;

        const size_t totalOutputBytes = effectiveOutputStride * outSurfaceHeight;

        try {
            const auto outputStart=std::chrono::steady_clock::now();
            if(eye>=0) eyeSurfaces_[eye].copy(frameToDeliver,pDst,targetWidth,targetHeight,effectiveOutputStride,
                static_cast<int>(outSurfaceHeight),outIsRgb24,outInfo.isTopDown);
            else writeStereoOutput(frameToDeliver,pDst,targetWidth,targetHeight,effectiveOutputStride,
                outIsRgb24,outInfo.isTopDown);
            if(outSurfaceHeight>static_cast<size_t>(targetHeight))
                memset(pDst+static_cast<size_t>(targetHeight)*effectiveOutputStride,0,
                    (outSurfaceHeight-targetHeight)*effectiveOutputStride);
            if(frameCount_%120==0) FilterLog("Output budget: write=%.1fms working=%dx%d output=%dx%d",
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-outputStart).count(),
                frameToDeliver.cols,frameToDeliver.rows,targetWidth,targetHeight);
            pOutSample->SetActualDataLength(static_cast<LONG>(totalOutputBytes));
        } catch (const cv::Exception& ex) {
            FilterLog("deliverSubSample: output conversion failed: %s", ex.what());
            pOutSample->Release();
            return S_OK;
        }

        if (tSubStart >= 0 && tSubStop > tSubStart) {
            pOutSample->SetTime(&tSubStart, &tSubStop);
        }
        pOutSample->SetSyncPoint(pSample->IsSyncPoint() == S_OK);
        pOutSample->SetPreroll(pSample->IsPreroll() == S_OK);
        pOutSample->SetDiscontinuity(firstOutput && pSample->IsDiscontinuity() == S_OK);

        // The renderer owns clock scheduling and backpressure. Waiting here
        // prevents processing the next source frame ahead of its presentation.
        const auto deliveryStart=std::chrono::steady_clock::now();
        const double prepareAndWaitMs=std::chrono::duration<double,std::milli>(deliveryStart-frameArrival).count();
        const double workMs=std::chrono::duration<double,std::milli>(deliveryStart-frameArrival).count();
        videoWorkMs_.store(videoWorkMs_.load()*0.9+workMs*0.1);
        HRESULT hrDeliver = outputPin_->deliver(pOutSample, shutter && state_.load()==State_Running && pSample->IsPreroll()!=S_OK);
        firstOutput=false;
        if(hrDeliver==S_OK && eye>=0 && state_.load()==State_Running && pSample->IsPreroll()!=S_OK) {
            serialWanted_=true;
        } else if(!hardwareSync) serialWanted_=false;
        if(frameCount_%120==0) FilterLog("Downstream delivery: %.1fms",
            std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-deliveryStart).count());
        const double downstreamAndSerialMs=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-deliveryStart).count();
        static thread_local auto lastTimingLog=std::chrono::steady_clock::time_point{};
        static thread_local auto previousSubmit=std::chrono::steady_clock::time_point{};
        static thread_local unsigned submitted=0;
        static thread_local double maxSubmitGap=0,maxDownstream=0;
        const auto timingNow=std::chrono::steady_clock::now();
        if(hrDeliver==S_OK)++submitted;
        if(previousSubmit.time_since_epoch().count()) maxSubmitGap=std::max(maxSubmitGap,
            std::chrono::duration<double,std::milli>(timingNow-previousSubmit).count());
        previousSubmit=timingNow;maxDownstream=std::max(maxDownstream,downstreamAndSerialMs);
        if(!lastTimingLog.time_since_epoch().count())lastTimingLog=timingNow;
        const double sampleWindow=std::chrono::duration<double>(timingNow-lastTimingLog).count();
        if(sampleWindow>=1){
            FilterLog("Playback cadence (producer; see output worker for actual delivery): submitted=%u fps=%.1f max_submit_gap_ms=%.2f max_downstream_ms=%.2f eye=%d pts=%lld..%lld prepare_ms=%.2f hr=%08X",
                submitted,submitted/sampleWindow,maxSubmitGap,maxDownstream,eye,tSubStart,tSubStop,prepareAndWaitMs,hrDeliver);
            lastTimingLog=timingNow;submitted=0;maxSubmitGap=0;maxDownstream=0;
        }
        pOutSample->Release();

        return hrDeliver;
    };

    REFERENCE_TIME tStart = 0, tStop = 0;
    const bool hasTime = SUCCEEDED(pSample->GetTime(&tStart, &tStop));
    if(shutter) {
        if(!hasTime) {tStart=shutterFallbackTime_;tStop=tStart+info.avgTimePerFrame;}
        if(tStop<=tStart) tStop=tStart+info.avgTimePerFrame;
        shutterFallbackTime_=tStop;
        // Absolute rational 120 Hz grid avoids 24/25/29.97 fps rounding drift.
        const auto first=shutterTickAtOrAfter(tStart);
        const auto last=shutterTickAtOrAfter(tStop);
        for(auto tick=first;tick<last;++tick) {
            const int eye=static_cast<int>(tick&1);
            const auto image=shutterEye(rendered,cfg.mode,eye);
            if(image.empty()) return VFW_E_INVALIDMEDIATYPE;
            hr=deliverSubSample(image,shutterTime(tick),shutterTime(tick+1),eye);
            if(hr!=S_OK) break;
            ++fpsFrameCount_;
            // Paused graphs need only a single preroll image, with no serial pulses.
            if(state_.load()!=State_Running) break;
        }
    } else {
        hr=deliverSubSample(rendered,hasTime?tStart:-1,hasTime?tStop:-1);
        ++fpsFrameCount_;
    }
    } // Synchronous/preroll path; normal shutter playback is supplied by the repeat worker.
    const auto completedAt=std::chrono::steady_clock::now();
    if(previousDelivery_.time_since_epoch().count()!=0 && info.avgTimePerFrame>0) {
        const double elapsed=std::chrono::duration<double,std::milli>(completedAt-previousDelivery_).count();
        if(elapsed>0 && elapsed<500) {
            const double ratio=elapsed/(info.avgTimePerFrame/10000.0);
            playbackRatio_.store(playbackRatio_.load()*0.95+ratio*0.05);
        }
    }
    previousDelivery_=completedAt;
    if(cfg.filterEnabled && cfg.renderResolution==0 && SUCCEEDED(hr)) {
        if(lastProcessingOutput_.time_since_epoch().count()!=0 && autoResolution_.observe(
            std::chrono::duration<double>(completedAt-lastProcessingOutput_).count(),
            10000000.0/info.avgTimePerFrame)) {
            FilterLog("Auto processing resolution downshift: level=%d",autoResolution_.level);
            requestTemporalReset();
        }
        lastProcessingOutput_=completedAt;
    }

    // Live FPS and Status Telemetry Calculation
    const auto now = std::chrono::steady_clock::now();
    if (lastFpsTime_.time_since_epoch().count() == 0) {
        lastFpsTime_ = now;
    } else {
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastFpsTime_).count();
        if (elapsedMs >= 500) {
            currentFps_ = (fpsFrameCount_ * 1000.0) / static_cast<double>(elapsedMs);
            fpsFrameCount_ = 0;
            lastFpsTime_ = now;
        }
    }

    if(repeatQueued) currentFps_=outputPin_->shutterFps();
    const std::string activeProvider = estimator_ ? estimator_->providerName() : "Unknown";
    const int providerId = activeProvider == "TensorRT" ? 4 : activeProvider == "CPU" ? 1 : activeProvider == "CUDA" ? 2 : activeProvider == "DirectML" ? 3 : 0;
    FilterConfigManager::instance().updateTelemetry(
        currentFps_, width, height, targetWidth, targetHeight,
        /*isProcessing=*/true, /*aiActive=*/(cfg.filterEnabled && cfg.mode!=6 && diagnostic!=1 && diagnostic<3 && estimator_ != nullptr),
        loadedModelSelection_, providerId, !cachedRawDepth_.empty(), depthUpdateHz_.load(),
        cachedRawDepth_.empty()?0.0:std::max(0.0,std::chrono::duration<double,std::milli>(completedAt-cachedDepthTime_).count()));

    frameCount_++;
    return hr;
}

} // namespace parallaxrt
