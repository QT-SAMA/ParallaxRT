#pragma once
#include <filesystem>
#include <string>
#include <memory>
#include <atomic>
namespace parallaxrt {
class ModelManager;
class TensorRTBuildNotice;
class TensorRTRuntime {
public:
    static bool supported() noexcept;
    static int deviceId() noexcept;
    static std::filesystem::path cacheRoot();
    static bool installed();
    static bool ready() noexcept;
    static void install(ModelManager& downloads);
    static void prepare();
    static std::filesystem::path directory();
    static std::filesystem::path engineDirectory(const std::filesystem::path& model, int inputSize);
    static void cancelCurrentConfiguration() noexcept;
    static void disable(const std::string& reason) noexcept;
    static std::string error();
    static std::string deviceKey();
    static bool building() noexcept;
    static bool workerProcess() noexcept;
    static void compile(const std::filesystem::path& model, int inputSize,
                        const std::filesystem::path& cache, TensorRTBuildNotice& notice);
};

// Owns a responsive progress window on a separate UI thread. Inference remains
// blocked until session construction and a real warm-up inference have completed.
class TensorRTBuildNotice {
public:
    explicit TensorRTBuildNotice(bool visible, bool serialize = true,const std::atomic_bool* cancellation = nullptr);
    ~TensorRTBuildNotice();
    void show();
    void stage(int value);
    bool cancelled() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
