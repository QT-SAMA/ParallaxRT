#pragma once

#include <atomic>
#include "core/model_ids.h"
#include <algorithm>
#include <string>
#include <type_traits>
#include <windows.h>

namespace parallaxrt {

struct FilterConfig {
    int mode = 0;              // 0: Anaglyph, 2: FullSbs, 3: DepthMap, 4: TopAndBottom; 5: 120Hz shutter; legacy 1 maps to 2
    int modelSelection = kDefaultDepthModel; // DA3 Small / Base / Large (14 / 15 / 16).
    bool useModelMirror = false; // Prefer available mirrors/alternate sources for models and optional runtimes
    int renderResolution = 0; // Auto, Native, 4K, 2K (1440p), 1080p, 720p.
    int maxDisparity = 24;     // 0 - 120 px
    int focusPercent = 50;     // 0 - 100%
    bool enableTemporalReuse = false; // Legacy persisted setting; same-frame pipeline does not reuse depth.
    bool depthMismatchProtection = false;
    bool antiFlicker = true;
    bool depthPreviewAntialias = true;
    bool faceDepthEnhancement = false;
    int videoSuperResolution=0;
    bool dualDisplayOutput=false,captureOutputActive=false;
    wchar_t leftOutputDevice[32]{},rightOutputDevice[32]{};
    bool rawDepthComparison = false; // Session-only diagnostic baseline.
    int occlusionFillOffsetPixels = 0; // Background fill sampling offset, 0 - 12 pixels
    bool filterEnabled = true; // master bypass toggle
    bool serialSyncEnabled = false; // 120 fps alternating-eye output with serial markers in stereo modes.
    int syncComPort = 3;            // ESP32 COM port, 115200 baud.
    bool halfStereo = true; // Half SBS / half height top-bottom; default for new/reset settings.
    bool swapEyes = false;          // Swap Left and Right eyes (左右眼交换/翻转)
    int language = 0;               // 0: English (default), 1: Simplified Chinese (简体中文)
    int acceleration = 0; // Auto, TensorRT, CUDA, DirectML, CPU
    int inferenceResolution = 2; // 0: Low, 1: Medium, 2: High. DA3 fits the source aspect ratio.
    int aiResolution = 0;           // Adaptive depth cadence: 0 Quality, 1 Balanced, 2 Smooth. Input size is configured independently.
    int phaseOffsetUs = 0;     // NEW: DLP-Link pulse phase offset in us, range -4000..+4000
    int syncBlockCorner = 2; // Top-left, top-right, bottom-left, bottom-right.
    int syncBlockSize = 48; // Pixels in an unpacked native eye; scales with video presentation.
};

struct FilterTelemetry {
    double currentFps = 0.0;
    double depthHz = 0.0, depthAgeMs = 0.0;
    int inputWidth = 0;
    int inputHeight = 0;
    int outputWidth = 0;
    int outputHeight = 0;
    bool isProcessing = false;
    bool aiActive = false;
    int aiModel = -1;       // Actually loaded model, not the UI selection.
    int aiProvider = 0;    // 0: None, 1: CPU, 2: CUDA, 3: DirectML, 4: TensorRT.
    bool depthReady = false;
    ULONGLONG lastActiveTick = 0;
};

static_assert(std::is_trivially_copyable_v<FilterConfig> && std::is_trivially_copyable_v<FilterTelemetry>, "Control IPC requires plain copyable values");

// Settings and telemetry shared across the standalone app and player adapters.
class FilterConfigManager {
public:
    static FilterConfigManager& instance() {
        static FilterConfigManager inst;
        return inst;
    }

    FilterConfig getConfig() const {
        EnterCriticalSection(&cs_);
        refreshShared();
        FilterConfig copy = config_;
        LeaveCriticalSection(&cs_);
        return copy;
    }

    int getConfigEpoch() const {
        (void)getConfig();
        return configEpoch_.load(std::memory_order_relaxed);
    }

    void setConfig(const FilterConfig& cfg) {
        EnterCriticalSection(&cs_);
        config_ = cfg;
        config_.videoSuperResolution=std::clamp(config_.videoSuperResolution,0,2);
        config_.modelSelection=migrateDepthModel(config_.modelSelection);
        config_.acceleration=std::clamp(config_.acceleration,0,4);
        config_.inferenceResolution=std::clamp(config_.inferenceResolution,0,2);
        config_.syncBlockCorner=std::clamp(config_.syncBlockCorner,0,3);
        if(config_.syncBlockSize!=32&&config_.syncBlockSize!=48&&config_.syncBlockSize!=64)config_.syncBlockSize=48;
        if (config_.mode == 1) config_.mode = 2;
        configEpoch_.fetch_add(1, std::memory_order_relaxed);
        saveToRegistry();
        publishConfig();
        LeaveCriticalSection(&cs_);
    }

    void updateTelemetry(double fps, int inW, int inH, int outW, int outH, bool isProc, bool aiAct,
                         int model = -1, int provider = 0, bool depthReady = false,
                         double depthHz = 0, double depthAgeMs = 0) {
        EnterCriticalSection(&cs_);
        telemetry_.currentFps = fps;
        telemetry_.depthHz = depthHz; telemetry_.depthAgeMs = depthAgeMs;
        telemetry_.inputWidth = inW;
        telemetry_.inputHeight = inH;
        telemetry_.outputWidth = outW;
        telemetry_.outputHeight = outH;
        telemetry_.isProcessing = isProc;
        telemetry_.aiActive = aiAct;
        telemetry_.aiModel = model;
        telemetry_.aiProvider = provider;
        telemetry_.depthReady = depthReady;
        telemetry_.lastActiveTick = GetTickCount64();
        if(shared_ && lockShared(0)){shared_->telemetry=telemetry_;ReleaseMutex(sharedMutex_);}
        LeaveCriticalSection(&cs_);
    }

    FilterTelemetry getTelemetry() const {
        EnterCriticalSection(&cs_);
        if(shared_ && lockShared(0)){telemetry_=shared_->telemetry;ReleaseMutex(sharedMutex_);}
        FilterTelemetry copy = telemetry_;
        LeaveCriticalSection(&cs_);
        return copy;
    }

    void resetToDefaults() { auto cfg=FilterConfig();cfg.language=getConfig().language;setConfig(cfg); }

    void loadFromRegistry() {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegSubKey, 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            readDword(hKey, L"Mode", config_.mode);
            if (config_.mode == 1) config_.mode = 2;
            readDword(hKey, L"ModelSelection", config_.modelSelection);
            readBool(hKey, L"UseModelMirror", config_.useModelMirror);
            config_.modelSelection=migrateDepthModel(config_.modelSelection);
        config_.acceleration=std::clamp(config_.acceleration,0,4);
            readDword(hKey, L"MaxDisparity", config_.maxDisparity);
            readDword(hKey, L"FocusPercent", config_.focusPercent);
            readBool(hKey, L"TemporalReuse", config_.enableTemporalReuse);
            readBool(hKey, L"DepthMismatchProtection", config_.depthMismatchProtection);
            readDword(hKey, L"ProcessingResolution", config_.renderResolution);
            if(config_.renderResolution<0 || config_.renderResolution>5) config_.renderResolution=0;
            readBool(hKey, L"AntiFlicker", config_.antiFlicker);
            readBool(hKey, L"DepthPreviewAntialias", config_.depthPreviewAntialias);
            readDword(hKey,L"VideoSuperResolution",config_.videoSuperResolution);
            readBool(hKey, L"ExperimentalFaceDepth", config_.faceDepthEnhancement);
            readDword(hKey, L"OcclusionFillOffsetPixels", config_.occlusionFillOffsetPixels);
            readBool(hKey, L"FilterEnabled", config_.filterEnabled);
            readBool(hKey, L"SerialSyncEnabled", config_.serialSyncEnabled);
            readDword(hKey, L"SyncComPort", config_.syncComPort);
            readBool(hKey, L"SwapEyes", config_.swapEyes);
            readBool(hKey, L"HalfStereo", config_.halfStereo);
            readDword(hKey, L"Language", config_.language);
            readDword(hKey, L"AiResolution", config_.aiResolution);
            readDword(hKey,L"Acceleration",config_.acceleration);
            config_.acceleration=std::clamp(config_.acceleration,0,4);
            readDword(hKey,L"InferenceResolution",config_.inferenceResolution);
            config_.inferenceResolution=std::clamp(config_.inferenceResolution,0,2);
            readDword(hKey, L"PhaseOffsetUs", config_.phaseOffsetUs);
            readDword(hKey,L"SyncBlockCorner",config_.syncBlockCorner);
            readDword(hKey,L"SyncBlockSize",config_.syncBlockSize);
            config_.syncBlockCorner=std::clamp(config_.syncBlockCorner,0,3);
            if(config_.syncBlockSize!=32&&config_.syncBlockSize!=48&&config_.syncBlockSize!=64)config_.syncBlockSize=48;
            RegCloseKey(hKey);
        }
    }

    void saveToRegistry() const {
        HKEY hKey = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegSubKey, 0, nullptr,
                            REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
            writeDword(hKey, L"Mode", config_.mode);
            writeDword(hKey, L"ModelSelection", config_.modelSelection);
            writeBool(hKey, L"UseModelMirror", config_.useModelMirror);
            writeDword(hKey, L"MaxDisparity", config_.maxDisparity);
            writeDword(hKey, L"FocusPercent", config_.focusPercent);
            writeBool(hKey, L"TemporalReuse", config_.enableTemporalReuse);
            writeBool(hKey, L"DepthMismatchProtection", config_.depthMismatchProtection);
            writeDword(hKey, L"ProcessingResolution", config_.renderResolution);
            writeBool(hKey, L"AntiFlicker", config_.antiFlicker);
            writeBool(hKey, L"DepthPreviewAntialias", config_.depthPreviewAntialias);
            writeDword(hKey,L"VideoSuperResolution",config_.videoSuperResolution);
            writeBool(hKey, L"ExperimentalFaceDepth", config_.faceDepthEnhancement);
            writeDword(hKey, L"OcclusionFillOffsetPixels", config_.occlusionFillOffsetPixels);
            writeBool(hKey, L"FilterEnabled", config_.filterEnabled);
            writeBool(hKey, L"SerialSyncEnabled", config_.serialSyncEnabled);
            writeDword(hKey, L"SyncComPort", config_.syncComPort);
            writeBool(hKey, L"SwapEyes", config_.swapEyes);
            writeBool(hKey, L"HalfStereo", config_.halfStereo);
            writeDword(hKey, L"Language", config_.language);
            writeDword(hKey, L"AiResolution", config_.aiResolution);
            writeDword(hKey,L"Acceleration",config_.acceleration);
            writeDword(hKey,L"InferenceResolution",config_.inferenceResolution);
            writeDword(hKey, L"PhaseOffsetUs", config_.phaseOffsetUs);
            writeDword(hKey,L"SyncBlockCorner",config_.syncBlockCorner);
            writeDword(hKey,L"SyncBlockSize",config_.syncBlockSize);
            RegCloseKey(hKey);
        }
    }

private:
    FilterConfigManager() {
        InitializeCriticalSection(&cs_);
        loadFromRegistry();
        sharedMutex_=CreateMutexW(nullptr,FALSE,L"Local\\ParallaxRT.Control.v10.Lock");
        if(sharedMutex_ && lockShared(1000)){
            sharedMapping_=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(SharedControl),L"Local\\ParallaxRT.Control.v10");
            if(sharedMapping_)shared_=static_cast<SharedControl*>(MapViewOfFile(sharedMapping_,FILE_MAP_ALL_ACCESS,0,0,sizeof(SharedControl)));
            if(shared_){if(shared_->magic!=0x50525431||shared_->bytes!=sizeof(SharedControl)){*shared_=SharedControl{};shared_->magic=0x50525431;shared_->bytes=sizeof(SharedControl);shared_->config=config_;shared_->generation=1;}else config_=shared_->config;seenGeneration_=shared_->generation;}
            ReleaseMutex(sharedMutex_);
        }
    }

    ~FilterConfigManager() {
        if(shared_)UnmapViewOfFile(shared_);
        if(sharedMapping_)CloseHandle(sharedMapping_);
        if(sharedMutex_)CloseHandle(sharedMutex_);
        DeleteCriticalSection(&cs_);
    }

    static void readDword(HKEY hKey, const wchar_t* name, int& value) {
        DWORD dwVal = 0;
        DWORD dwSize = sizeof(dwVal);
        if (RegQueryValueExW(hKey, name, nullptr, nullptr, reinterpret_cast<LPBYTE>(&dwVal), &dwSize) == ERROR_SUCCESS) {
            value = static_cast<int>(dwVal);
        }
    }

    static void readBool(HKEY hKey, const wchar_t* name, bool& value) {
        int v = value ? 1 : 0;
        readDword(hKey, name, v);
        value = (v != 0);
    }

    static void writeDword(HKEY hKey, const wchar_t* name, int value) {
        DWORD dwVal = static_cast<DWORD>(value);
        RegSetValueExW(hKey, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&dwVal), sizeof(dwVal));
    }

    static void writeBool(HKEY hKey, const wchar_t* name, bool value) {
        writeDword(hKey, name, value ? 1 : 0);
    }

    static constexpr wchar_t kRegSubKey[] = L"Software\\ParallaxRT\\Filter";

    struct SharedControl {DWORD magic=0,bytes=0;ULONGLONG generation=0;FilterConfig config;FilterTelemetry telemetry;};
    bool lockShared(DWORD timeout)const {if(!sharedMutex_)return false;auto result=WaitForSingleObject(sharedMutex_,timeout);return result==WAIT_OBJECT_0||result==WAIT_ABANDONED;}
    void refreshShared()const {if(shared_&&lockShared(0)){if(shared_->generation!=seenGeneration_){config_=shared_->config;seenGeneration_=shared_->generation;configEpoch_.fetch_add(1,std::memory_order_relaxed);}ReleaseMutex(sharedMutex_);}}
    void publishConfig(){if(shared_&&lockShared(1000)){shared_->config=config_;seenGeneration_=++shared_->generation;ReleaseMutex(sharedMutex_);}}
    HANDLE sharedMutex_=nullptr,sharedMapping_=nullptr;SharedControl* shared_=nullptr;
    mutable ULONGLONG seenGeneration_=0;
    mutable CRITICAL_SECTION cs_;
    mutable FilterConfig config_;
    mutable FilterTelemetry telemetry_;
    mutable std::atomic<int> configEpoch_{0};
};

} // namespace parallaxrt
