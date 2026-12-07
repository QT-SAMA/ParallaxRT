#pragma once
#include "core/dibr_renderer.h"
#include <filesystem>
#include <string>

namespace parallaxrt {
class ModelManager;
class CudaRuntime {
public:
    static std::filesystem::path directory();
    static std::filesystem::path bundledDirectory();
    static bool ready();
    static bool installed(); // Complete local package, even if this session disabled GPU use.
    static void install(ModelManager& downloads);
    static void* loadOrt();
    static void prepareGpu();
    static bool render(const cv::Mat& frame, const cv::Mat& depth,
                       const DibrParameters& parameters, OutputMode mode, cv::Mat& output);
    static void resetRenderer();
    static void disable(const std::string& reason);
    static std::string error();
};
} // namespace parallaxrt
