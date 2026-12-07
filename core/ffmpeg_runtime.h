#pragma once
#include <filesystem>
#include <functional>
namespace parallaxrt {
class ModelManager;
class FfmpegRuntime {
public:
    static std::filesystem::path directory();
    static bool installed();
    static void install(ModelManager& downloads);
    // Wait for the shared installer without cancelling an unrelated download.
    static void ensure(const std::function<bool()>& cancelled = {}, const std::function<void()>& progress = {});
};
}
