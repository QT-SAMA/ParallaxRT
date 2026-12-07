#pragma once

#include <windows.h>
#include "core/model_ids.h"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace parallaxrt {

struct ModelSpec {
    int id;
    const wchar_t* name;
    const wchar_t* filename;
    const wchar_t* remotePath;
    uint64_t bytes;
    const char* sha256;
};

enum class ModelDownloadState { Idle, Downloading, Verifying, Ready, Failed, Cancelled };

struct ModelDownloadStatus {
    int model = -1;
    ModelDownloadState state = ModelDownloadState::Idle;
    uint64_t received = 0;
    uint64_t total = 0;
    double bytesPerSecond = 0;
    bool mirror = false;
    std::wstring detail;
    std::wstring assetName;
    std::wstring source;
};

class ModelManager {
public:
    static ModelManager& instance();
    static const ModelSpec& spec(int id);
    static std::filesystem::path cacheDirectory();
    static std::filesystem::path sourceConfigPath();
    std::filesystem::path find(int id) const;
    bool available(int id) const { return !find(id).empty(); }
    void request(int id, bool useMirror = false, bool onlyIfIdle = false);
    void cancel();
    ModelDownloadStatus status() const;
    void setActiveModel(int id) { activeModel_.store(id); }
    int activeModel() const { return activeModel_.load(); }
    bool busy() const;

private:
    friend class CudaRuntime;
    friend class DirectMLRuntime;
    friend class TensorRTRuntime;
    friend class FfmpegRuntime;
    friend class VrRuntime;
    struct WorkerContext;
    static DWORD WINAPI workerEntry(void* context);
    void run(int id, bool useMirror);
    bool download(int id, bool mirror);
    bool downloadFrom(int id, const std::wstring& url, bool allowSlowSwitch);
    bool downloadFile(const ModelSpec& model, const std::wstring& url, bool allowSlowSwitch,
                      uint64_t progressBase = 0, uint64_t progressTotal = 0);
    bool downloadFfmpegMirror(bool allowSlowSwitch);
    void publish(ModelDownloadState state, const std::wstring& detail = L"");
    bool verify(const std::filesystem::path& path, const ModelSpec& model);
    mutable std::mutex mutex_;
    ModelDownloadStatus status_;
    bool running_ = false;
    int pending_ = -1;
    bool pendingMirror_ = false;
    bool requestedMirror_ = false;
    std::atomic_bool cancelled_{false};
    void* activeRequest_ = nullptr; // Protected by mutex_; cancellation closes blocked WinHTTP I/O.
    std::atomic_int activeModel_{-1};
};

} // namespace parallaxrt
