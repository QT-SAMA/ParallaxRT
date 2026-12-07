#include "core/directml_runtime.h"
#include "core/model_manager.h"
#include "diagnostics/diagnostics.h"
#include <windows.h>
#include <dxgi1_2.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <stdexcept>
namespace parallaxrt {
namespace {
std::atomic<int> backend{0};std::atomic<bool> disabled{false};
std::mutex errorMutex;std::string lastError;HMODULE ort=nullptr;
struct Adapters {
    int best=-1;bool nvidia=false;
    Adapters() {
        using Microsoft::WRL::ComPtr;
        ComPtr<IDXGIFactory1> factory;
        if(FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))return;
        // Load D3D12 dynamically so older Windows can still run the CPU path.
        HMODULE d3d=LoadLibraryExW(L"d3d12.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(!d3d)return;
        using CreateDevice=HRESULT(WINAPI*)(IUnknown*,D3D_FEATURE_LEVEL,REFIID,void**);
        auto create=reinterpret_cast<CreateDevice>(GetProcAddress(d3d,"D3D12CreateDevice"));
        SIZE_T bestMemory=0;
        for(UINT index=0;;++index){ComPtr<IDXGIAdapter1> adapter;HRESULT hr=factory->EnumAdapters1(index,&adapter);if(hr==DXGI_ERROR_NOT_FOUND)break;if(FAILED(hr))break;
            DXGI_ADAPTER_DESC1 desc{};if(FAILED(adapter->GetDesc1(&desc))||(desc.Flags&DXGI_ADAPTER_FLAG_SOFTWARE))continue;
            if(create&&SUCCEEDED(create(adapter.Get(),D3D_FEATURE_LEVEL_11_0,__uuidof(ID3D12Device),nullptr))){
                nvidia=nvidia||desc.VendorId==0x10de;
                if(best<0||desc.DedicatedVideoMemory>bestMemory){best=int(index);bestMemory=desc.DedicatedVideoMemory;}
            }
        }
        FreeLibrary(d3d);
    }
};
const Adapters& adapters(){static const Adapters info;return info;}
}
std::filesystem::path DirectMLRuntime::directory(){return ModelManager::cacheDirectory().parent_path()/L"runtime"/L"directml-ort1.24.4-dml1.15.4";}
int DirectMLRuntime::deviceId() noexcept {try{return adapters().best;}catch(...){return -1;}}
bool DirectMLRuntime::hasNvidiaAdapter() noexcept {try{return adapters().nvidia;}catch(...){return false;}}
int DirectMLRuntime::loadedBackend() noexcept{return backend.load();}
void DirectMLRuntime::pinBackend(int value) noexcept{backend.store(value);}
bool DirectMLRuntime::ready() noexcept {
#ifdef PARALLAXRT_ENABLE_DIRECTML
    try{return backend.load()!=1&&!disabled.load()&&deviceId()>=0&&installed();}catch(...){return false;}
#else
    return false;
#endif
}
void DirectMLRuntime::disable(const std::string& reason) noexcept {disabled.store(true);try{std::lock_guard<std::mutex> lock(errorMutex);lastError=reason;diagnostics::log("directml",reason);}catch(...) {}}
std::string DirectMLRuntime::error(){std::lock_guard<std::mutex> lock(errorMutex);return lastError;}
void* DirectMLRuntime::loadOrt(){
    static std::once_flag once;
    std::call_once(once,[]{
        if(!installed())throw std::runtime_error("DirectML runtime is not installed or verified");
        const auto folder=directory();
        if(HMODULE existing=GetModuleHandleW(L"onnxruntime.dll")){wchar_t path[32768]{};if(!GetModuleFileNameW(existing,path,32768)||!std::filesystem::equivalent(path,folder/L"onnxruntime.dll"))throw std::runtime_error("Another ONNX runtime is loaded; restart the application/player to enable DirectML");}
        // Keep modules loaded as long as any ORT object may exist.
        if(!LoadLibraryExW((folder/L"DirectML.dll").c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))throw std::runtime_error("Cannot load DirectML.dll; update Windows and the graphics driver (error "+std::to_string(GetLastError())+")");
        ort=LoadLibraryExW((folder/L"onnxruntime.dll").c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if(!ort)throw std::runtime_error("Cannot load DirectML ONNX runtime (error "+std::to_string(GetLastError())+")");
        pinBackend(2);
    });
    return reinterpret_cast<void*>(GetProcAddress(ort,"OrtGetApiBase"));
}
void* DirectMLRuntime::appendProvider(){return ort?reinterpret_cast<void*>(GetProcAddress(ort,"OrtSessionOptionsAppendExecutionProvider_DML")):nullptr;}
}
