#pragma once
#include <filesystem>
namespace parallaxrt {
class ModelManager;
class VrRuntime {
public:
    static std::filesystem::path directory();
    static bool installed();
    static void install(ModelManager&);
    static void uninstall();
};
}
