#pragma once
#include <filesystem>
#include <string>
namespace parallaxrt {
class ModelManager;
class DirectMLRuntime {
public:
    static std::filesystem::path directory();
    static bool installed();
    static void install(ModelManager& downloads);
    static bool ready() noexcept;
    static int deviceId() noexcept;
    static bool hasNvidiaAdapter() noexcept;
    static void disable(const std::string& reason) noexcept;
    static std::string error();
    static void* loadOrt();
    // One ORT API is pinned per module/process lifetime; installing another backend needs restart.
    static int loadedBackend() noexcept; // 0: not loaded, 1: CUDA/CPU runtime, 2: DirectML runtime
    static void pinBackend(int backend) noexcept;
    static void* appendProvider();
};
}
