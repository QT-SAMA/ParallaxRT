#pragma once

#include <filesystem>
#include <memory>

#include <opencv2/core.hpp>
#include "core/cuda_runtime_manager.h"
#include "core/directml_runtime.h"
#include "core/tensorrt_runtime.h"
#include "core/filter_config.h"

namespace parallaxrt {

enum class ExecutionProvider {
    Cpu,
    DirectML,
    Cuda,
    TensorRT
};

// Prefer compatible RTX TensorRT, then CUDA, verified DirectML, and CPU.
inline ExecutionProvider defaultExecutionProvider() noexcept {
    const int preference=FilterConfigManager::instance().getConfig().acceleration;
    if(preference==4)return ExecutionProvider::Cpu;
    if(preference==3&&DirectMLRuntime::ready())return ExecutionProvider::DirectML;
#ifdef PARALLAXRT_ENABLE_CUDA
    // Legacy CUDA-only preference now follows the NVIDIA TensorRT -> CUDA chain.
    if(TensorRTRuntime::ready())return ExecutionProvider::TensorRT;
    try{if(CudaRuntime::ready())return ExecutionProvider::Cuda;}catch(...){}
#endif
#ifdef PARALLAXRT_ENABLE_DIRECTML
    if(DirectMLRuntime::ready())return ExecutionProvider::DirectML;
#endif
    return ExecutionProvider::Cpu;
}

// Loads the first image input and first tensor output from an ONNX depth model.
// Returns CV_32FC1 inverse depth (nearer = larger). Legacy DA V2 values are preserved.
// DA3 uses a single dynamic graph and fits its inference canvas to the source aspect ratio.
class DepthEstimator {
public:
    explicit DepthEstimator(const std::filesystem::path& modelPath,
                            ExecutionProvider provider = defaultExecutionProvider(),
                            int dynamicInputSize = 518, const std::atomic_bool* cancellation = nullptr);
    ~DepthEstimator();

    DepthEstimator(DepthEstimator&&) noexcept;
    DepthEstimator& operator=(DepthEstimator&&) noexcept;
    DepthEstimator(const DepthEstimator&) = delete;
    DepthEstimator& operator=(const DepthEstimator&) = delete;

    bool setInputLongEdge(int size);
    cv::Mat infer(const cv::Mat& bgrFrame);
    cv::Mat inferDetail(const cv::Mat& bgrFrame);
    const char* providerName() const noexcept;
    cv::Size inputSize() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace parallaxrt
