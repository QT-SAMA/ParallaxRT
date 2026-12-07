#include "core/model_manager.h"
#include "core/localization.h"
#include "diagnostics/diagnostics.h"
#include "core/ffmpeg_runtime.h"
#include "core/vr_runtime.h"
#include "core/tensorrt_runtime.h"
#include "core/directml_runtime.h"
#include "core/cuda_runtime_manager.h"

#include <array>
#include <algorithm>
#include <thread>
#include <fstream>
#include <iomanip>
#include <memory>
#include <map>
#include <sstream>
#include <stdexcept>
#include <vector>
#include <winhttp.h>
#include <bcrypt.h>
#include <shlobj.h>

namespace parallaxrt {
namespace {
std::mutex sourcePreferenceMutex;
std::map<std::wstring,std::wstring> preferredSourceHosts;
const ModelSpec models[] = {
    {0,L"Retired",L"",L"",0,""},
    {1,L"Retired",L"",L"",0,""},
    {2,L"Retired",L"",L"",0,""},
    {3, L"CUDA Runtime", L"cuda-runtime-12.8.whl",
     L"https://files.pythonhosted.org/packages/16/ee/52508c74bee2a3de8d59c6fd9af4ca2f216052fa2bc916da3a6a7bb998af/nvidia_cuda_runtime_cu12-12.8.57-py3-none-win_amd64.whl",
     944309, "89be637e3ee967323865b85e0f147d75f9a5bd98360befa37481b02dd57af8f5"},
    {4, L"cuBLAS", L"cublas-12.8.whl",
     L"https://files.pythonhosted.org/packages/6c/54/fbfa3315b936d3358517f7da5f9f2557c279bf210e5261f0cf66cc0f9832/nvidia_cublas_cu12-12.8.3.14-py3-none-win_amd64.whl",
     578387959, "9ae5eae500aead01fc4bdfc458209df638b1a3551557ce11a78eea9ece602ae9"},
    {5, L"cuFFT", L"cufft-11.3.whl",
     L"https://files.pythonhosted.org/packages/32/f3/f6248aa119c2726b1bdd02d472332cae274133bd32ca5fa8822efb0c308c/nvidia_cufft_cu12-11.3.3.41-py3-none-win_amd64.whl",
     192216738, "f9760612886786601d27a0993bb29ce1f757e6b8b173499d0ecfa850d31b50f8"},
    {6, L"cuDNN", L"cudnn-9.27.whl",
     L"https://files.pythonhosted.org/packages/aa/38/f856579877f7c1c5066e61182e7de7bc27bf35a78c8d1b0fa592e6985bc4/nvidia_cudnn_cu12-9.27.0.42-py3-none-win_amd64.whl",
     743068852, "06e9b0026f3bad97d2b58666330fabec04fe1672f776661ecb0ce0029c27f142"},
    {7, L"NVRTC", L"nvrtc-12.8.whl",
     L"https://files.pythonhosted.org/packages/f8/5b/052d05aa068e4752415ad03bac58e852ea8bc17c9321e08546b3f261e47e/nvidia_cuda_nvrtc_cu12-12.8.61-py3-none-win_amd64.whl",
     73567440, "9c8887bf5e5dffc441018ba8c5dc59952372a6f4806819e8c1f03d62637dbeea"},
    {8, L"ONNX CUDA", L"onnxruntime-gpu-windows-1.24.4.nupkg",
     L"https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.gpu.windows/1.24.4/microsoft.ml.onnxruntime.gpu.windows.1.24.4.nupkg",
     172417405, "e897a13d318483e71e1eef91005634846201ab50bc6a582ae913dc5a6ccc0240"},
    {9, L"FFmpeg export", L"ffmpeg-8.1.2-essentials.zip",
     L"https://www.gyan.dev/ffmpeg/builds/packages/ffmpeg-8.1.2-essentials_build.zip",
     109728040, "db580001caa24ac104c8cb856cd113a87b0a443f7bdf47d8c12b1d740584a2ec"},
    {10,L"DirectML ONNX Runtime",L"onnxruntime-directml-1.24.4.nupkg",
     L"https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.directml/1.24.4/microsoft.ml.onnxruntime.directml.1.24.4.nupkg",
     12458649,"57e9f11b73437bef7a309496135d4c1f96b1a8e9ddba60013fa27bfc1d788681"},
    {11,L"Microsoft DirectML",L"directml-1.15.4.nupkg",
     L"https://api.nuget.org/v3-flatcontainer/microsoft.ai.directml/1.15.4/microsoft.ai.directml.1.15.4.nupkg",
     202292617,"4e7cb7ddce8cf837a7a75dc029209b520ca0101470fcdf275c1f49736a3615b9"},
    {12,L"NVIDIA TensorRT 10.14.1.48",L"tensorrt-cu12-10.14.1.48.whl",
     L"https://pypi.nvidia.com/tensorrt-cu12-libs/tensorrt_cu12_libs-10.14.1.48-py2.py3-none-win_amd64.whl",
     1879160299,"4585a3e8ff288ab63699f40566d9931dae663e3baa242c6c5b2e0b2262f1d777"},
    {13,L"VR network playback (LibVLC 3.0.23)",L"vlc-3.0.23-win64.zip",
     L"https://download.videolan.org/pub/videolan/vlc/3.0.23/win64/vlc-3.0.23-win64.zip",
     79893405,"992d19dbd0b8a7cde9167d2f7780b1ef6f92acc8a71acfa736101a21f35181e1"},
    {14,L"DA V2 Small",L"DA2-Small.onnx",L"/onnx-community/depth-anything-v2-small/resolve/main/onnx/model.onnx",99060839,"afb6a5c28f3b6bf1618c6e43f02073ef9dfdc70e937502d51603e57b0a1df10c"},
    {15,L"DA V2 Base",L"DA2-Base.onnx",L"/onnx-community/depth-anything-v2-base/resolve/main/onnx/model.onnx",388917010,"dab40f67d5ead5e0ed52acfae41a717a708b02bc57f6cb761c5de828f26a7289"},
    {16,L"DA V2 Large",L"DA2-Large.onnx",L"/onnx-community/depth-anything-v2-large/resolve/main/onnx/model.onnx",1336922232,"a93aa89b5e92e30e0afbe0f7c3ec692b35cfca791ae9004a190fb0ca2010e905"},
    {17,L"MiDaS v2.1 Small 256",L"MiDaS-Small-256.onnx",L"https://github.com/isl-org/MiDaS/releases/download/v2_1/model-small.onnx",66764249,"2d8c6cb8f415229daf1eb041024208e2608c9f98e17c81cc7c6ecb449c56fd58"},
    {18,L"Depth Anything V2 Base",L"DA2-Base.onnx",L"/onnx-community/depth-anything-v2-base/resolve/main/onnx/model.onnx",388917010,"dab40f67d5ead5e0ed52acfae41a717a708b02bc57f6cb761c5de828f26a7289"},
    {19,L"DA3 Base Official PyTorch (reference only)",L"DA3-Base.official.safetensors",L"/depth-anything/DA3-BASE/resolve/f4a6c9b3c95e41c82048423d3493a81ec3fa810e/model.safetensors",541518028,"e01067dc1659613083d9145a9a2547ccdbe6ccbbf83c4fe7b3e8a4e2bdae78b5"}
};
// User-maintained domestic distribution. Original version and hashes stay pinned.
const wchar_t* ffmpegMirrorRelease=L"https://gitee.com/QTsama/ffmpeg/releases/tag/v8.1.2";
const ModelSpec ffmpegMirrorParts[]={
    {9,L"FFmpeg Gitee 1/2",L"ffmpeg-8.1.2-essentials_build.zip.001",
     L"https://gitee.com/QTsama/ffmpeg/releases/download/v8.1.2/ffmpeg-8.1.2-essentials_build.zip.001",
     83886080,"adf73f8b45beb0ac52118193b06bb65f76f085296ddd28f1f51f9408a34dfad7"},
    {9,L"FFmpeg Gitee 2/2",L"ffmpeg-8.1.2-essentials_build.zip.002",
     L"https://gitee.com/QTsama/ffmpeg/releases/download/v8.1.2/ffmpeg-8.1.2-essentials_build.zip.002",
     25841960,"71298686a8dce403492d18c8afdd3dfb1df6d13d96d36620276e82e272659d09"}
};
struct InternetHandle {
    HINTERNET value = nullptr;
    explicit InternetHandle(HINTERNET handle) : value(handle) {}
    ~InternetHandle() { if (value) WinHttpCloseHandle(value); }
    InternetHandle(const InternetHandle&) = delete;
};
struct FileLock {
    HANDLE value = INVALID_HANDLE_VALUE;
    explicit FileLock(const std::filesystem::path& path) {
        value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    ~FileLock() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
std::wstring httpError(const wchar_t* operation) {
    return std::wstring(operation) + L" (Windows error " + std::to_wstring(GetLastError()) + L")";
}
bool fileWithSize(const std::filesystem::path& path, uint64_t bytes) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec) && std::filesystem::file_size(path, ec) == bytes && !ec;
}
std::filesystem::path moduleDirectory() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                      reinterpret_cast<LPCWSTR>(models), &module);
    wchar_t path[32768]{};
    if (!GetModuleFileNameW(module, path, 32768)) return {};
    return std::filesystem::path(path).parent_path();
}
} // namespace

struct ModelManager::WorkerContext { ModelManager* manager; int id; HMODULE module; bool mirror; };

ModelManager& ModelManager::instance() {
    // Process lifetime: DLL worker holds a module reference until its last instruction.
    // No thread join or mutex destruction is performed under the Windows loader lock.
    static ModelManager* manager = new ModelManager;
    return *manager;
}
const ModelSpec& ModelManager::spec(int id) { return models[id >= 3 && id <= 19 ? id : kDefaultDepthModel]; }
std::filesystem::path ModelManager::cacheDirectory() {
#ifdef PARALLAXRT_MODEL_TESTS
    wchar_t testDirectory[32768]{};
    if (GetEnvironmentVariableW(L"PARALLAXRT_TEST_MODEL_DIR", testDirectory, 32768)) return testDirectory;
#endif
    const auto installed = moduleDirectory();
    if (installed.empty()) throw std::runtime_error("Cannot locate the filter installation directory");
    // A private subtree keeps download data separate from installed application files.
    // The installer grants write access only here and removes this subtree on uninstall.
    return installed / L"parallaxrt-data" / L"models";
}
static bool verifyModelContents(const std::filesystem::path& path, const ModelSpec& model, const std::atomic_bool* cancelled=nullptr) {
    if (!fileWithSize(path, model.bytes)) return false;
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0) {
        BCryptCloseAlgorithmProvider(algorithm, 0); return false;
    }
    std::ifstream input(path, std::ios::binary);
    std::vector<char> buffer(1024 * 1024);
    bool ok = true;
    while (input && !(cancelled&&cancelled->load())) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        if (input.gcount() && BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()),
                                             static_cast<ULONG>(input.gcount()), 0) < 0) { ok = false; break; }
    }
    std::array<unsigned char, 32> digest{};
    ok = ok && !input.bad() && !(cancelled&&cancelled->load()) && BCryptFinishHash(hash, digest.data(), 32, 0) >= 0;
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    std::ostringstream encoded;
    for (const auto byte : digest) encoded << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(byte);
    return ok && encoded.str() == model.sha256;
}
std::filesystem::path ModelManager::find(int id) const {
    if(id<3||id>19)return {};
    if(id==13)return VrRuntime::installed()?VrRuntime::directory():std::filesystem::path{};
    if (id == 12) return TensorRTRuntime::installed()?TensorRTRuntime::directory():std::filesystem::path{};
    if (id == 10) return DirectMLRuntime::installed()?DirectMLRuntime::directory():std::filesystem::path{};
    if (id == 9) return FfmpegRuntime::installed() ? FfmpegRuntime::directory() : std::filesystem::path{};
    if (id == 3) return CudaRuntime::installed() ? CudaRuntime::directory() : std::filesystem::path{};
    const auto& model = spec(id);
    auto verifiedCandidate=[&](const std::filesystem::path& cached)->std::filesystem::path {
    try {
        // Only published, hash-verified downloads have a matching manifest marker.
        std::ifstream marker(cached.wstring() + L".verified");
        std::string hash;
        uint64_t timestamp = 0;
        marker >> hash >> timestamp;
        marker.close();
        std::error_code ec;
        const auto modified = std::filesystem::last_write_time(cached, ec);
        if (!ec && hash == model.sha256 && timestamp == static_cast<uint64_t>(modified.time_since_epoch().count()) &&
            fileWithSize(cached, model.bytes)) return cached;
        if(!(isDepthModel(id)||id==19)||!fileWithSize(cached,model.bytes))return {};
        // Installer/updater copies have no download marker yet. Verify once,
        // publish the same identity marker, and never search the application root.
        struct Identity{std::filesystem::file_time_type time;bool valid;};
        static std::mutex importMutex;static std::map<std::filesystem::path,Identity> imported;
        std::lock_guard<std::mutex> lock(importMutex);
        const auto known=imported.find(cached);
        if(known!=imported.end()&&known->second.time==modified)return known->second.valid?cached:std::filesystem::path{};
        const bool valid=verifyModelContents(cached,model);
        if(std::filesystem::last_write_time(cached)!=modified)return {};
        imported[cached]={modified,valid};if(!valid)return {};
        const auto temporary=cached.wstring()+L".verified."+std::to_wstring(GetCurrentProcessId())+L".tmp";
        {std::ofstream output(temporary,std::ios::trunc);output<<model.sha256<<' '<<static_cast<uint64_t>(modified.time_since_epoch().count());}
        if(!MoveFileExW(temporary.c_str(),(cached.wstring()+L".verified").c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)){std::error_code ignored;std::filesystem::remove(temporary,ignored);}
        return cached;
    } catch (...) {}
    return {};
    };
    auto canonical=cacheDirectory()/model.filename;
    if(auto found=verifiedCandidate(canonical);!found.empty())return found;
    if(isDepthModel(id)){
        auto alias=std::wstring(model.filename);
        if(alias.rfind(L"DA3 ",0)==0)alias[3]=L'-';
        if(auto found=verifiedCandidate(cacheDirectory()/alias);!found.empty())return found;
    }
    return {};
}
ModelDownloadStatus ModelManager::status() const { std::lock_guard<std::mutex> lock(mutex_); return status_; }
bool ModelManager::busy() const { std::lock_guard<std::mutex> lock(mutex_); return running_; }
void ModelManager::publish(ModelDownloadState state, const std::wstring& detail) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cancelled_.load() && state == ModelDownloadState::Downloading) return;
    status_.state = state;
    if(state!=ModelDownloadState::Downloading)status_.bytesPerSecond=0;
    status_.detail = detail;
}
void ModelManager::cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    pending_ = -1;
    cancelled_.store(true);
    if (running_) { status_.state = ModelDownloadState::Cancelled; status_.bytesPerSecond = 0; }
    if (activeRequest_) { WinHttpCloseHandle(activeRequest_); activeRequest_ = nullptr; }
}
void ModelManager::request(int id, bool useMirror, bool onlyIfIdle) {
    if(id!=3&&id!=9&&id!=10&&id!=12&&id!=13&&id!=19&&!isDepthModel(id))return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        if(onlyIfIdle)return;
        if (status_.model != id || cancelled_.load() || requestedMirror_ != useMirror) {
            pending_ = id;
            pendingMirror_ = useMirror;
            cancelled_.store(true);
            if (activeRequest_) { WinHttpCloseHandle(activeRequest_); activeRequest_ = nullptr; }
        }
        return;
    }
    if (available(id)) return;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(models), &module)) return;
    auto context = std::make_unique<WorkerContext>(WorkerContext{this, id, module, useMirror});
    requestedMirror_ = useMirror;
    cancelled_.store(false);
    running_ = true;
    status_ = {id, ModelDownloadState::Downloading, 0, spec(id).bytes, 0, useMirror, L""};
    HANDLE worker = CreateThread(nullptr, 0, workerEntry, context.get(), 0, nullptr);
    if (!worker) {
        running_ = false;
        status_.state = ModelDownloadState::Failed;
        status_.detail = httpError(L"CreateThread");
        FreeLibrary(module);
        return;
    }
    context.release();
    CloseHandle(worker);
}
DWORD WINAPI ModelManager::workerEntry(void* raw) {
    auto* context = static_cast<WorkerContext*>(raw);
    auto* manager = context->manager;
    int id = context->id;
    HMODULE module = context->module;
    bool useMirror = context->mirror;
    delete context;
    for (;;) {
        try { manager->run(id, useMirror); }
        catch (const std::exception& ex) {
            const std::string message = ex.what();
            manager->publish(manager->cancelled_.load() ? ModelDownloadState::Cancelled : ModelDownloadState::Failed,
                             std::wstring(message.begin(), message.end()));
        } catch (...) { manager->publish(ModelDownloadState::Failed, L"Unexpected download error"); }
        bool finished = false;
        {
            std::lock_guard<std::mutex> lock(manager->mutex_);
            if (manager->pending_ < 0) { manager->running_ = false; finished = true; }
            else {
                id = manager->pending_;
                useMirror = manager->pendingMirror_;
                manager->requestedMirror_ = useMirror;
                manager->pending_ = -1;
                manager->cancelled_.store(false);
                manager->status_ = {id, ModelDownloadState::Downloading, 0, spec(id).bytes, 0, useMirror, L""};
            }
        }
        if (finished) break;
    }
    FreeLibraryAndExitThread(module, 0);
}
bool ModelManager::verify(const std::filesystem::path& path,const ModelSpec& model){return verifyModelContents(path,model,&cancelled_);}

void ModelManager::run(int id, bool useMirror) {
    if(id==13){VrRuntime::install(*this);return;}
    if (id == 9) { FfmpegRuntime::install(*this); return; }
    if (id == 12) { TensorRTRuntime::install(*this); return; }
    if (id == 10) { DirectMLRuntime::install(*this); return; }
    if (id == 3) { CudaRuntime::install(*this); return; }
    if (available(id)) { publish(ModelDownloadState::Ready); return; }
    const auto directory = cacheDirectory();
    std::filesystem::create_directories(directory);
    const auto& model = spec(id);
    FileLock lock(directory / (std::wstring(model.filename) + L".lock"));
    if (lock.value == INVALID_HANDLE_VALUE) {
        publish(ModelDownloadState::Failed, L"Another player is downloading this model. Retry later."); return;
    }
    ULARGE_INTEGER freeBytes{};
    if (!GetDiskFreeSpaceExW(directory.c_str(), &freeBytes, nullptr, nullptr))
        throw std::runtime_error("Cannot check available disk space");
    const auto temporary = directory / (std::wstring(model.filename) + L".part");
    std::error_code ec;
    const uint64_t partial = std::filesystem::exists(temporary) ? std::filesystem::file_size(temporary, ec) : 0;
    if (freeBytes.QuadPart < model.bytes - (partial < model.bytes ? partial : 0) + 64 * 1024 * 1024) {
        publish(ModelDownloadState::Failed, L"Not enough disk space"); return;
    }
    const bool downloaded=download(id,useMirror);
    if (cancelled_.load()) { publish(ModelDownloadState::Cancelled); return; }
    if (!downloaded) { publish(ModelDownloadState::Failed, status().detail); return; }
    const auto target = directory / model.filename;
    if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        publish(ModelDownloadState::Failed, httpError(L"Publish model")); return;
    }
    std::ofstream marker(target.wstring() + L".verified", std::ios::trunc);
    marker << model.sha256 << ' ' << static_cast<uint64_t>(std::filesystem::last_write_time(target).time_since_epoch().count());
    marker.close();
    if (!marker) { publish(ModelDownloadState::Failed, L"Cannot save model verification marker"); return; }
    publish(ModelDownloadState::Ready);
}
std::filesystem::path ModelManager::sourceConfigPath(){
    const auto path=cacheDirectory().parent_path()/L"download-sources.txt";
    std::filesystem::create_directories(path.parent_path());
    if(!std::filesystem::exists(path)){
        HANDLE file=CreateFileW(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if(file!=INVALID_HANDLE_VALUE){
            const std::string help="# ParallaxRT download sources / 下载源配置 (UTF-8)\n# Format / 格式: asset_id=https://完整文件直链\n# IDs: 14=DA3 Small, 15=DA3 Base, 16=DA3 Large, 17=MiDaS Small, 18=DA V2 Base, 19=DA3 official Base reference, 13=VR LibVLC\n# 3=CUDA,4=cuBLAS,5=cuFFT,6=cuDNN,7=NVRTC,8=ORT CUDA\n# 9=FFmpeg,10=ORT DirectML,11=DirectML,12=TensorRT\n# Custom sources first; repeat IDs for alternatives. HTTPS only.\n# 自定义源优先；相同编号可填写多行备用源；仅支持 HTTPS。\n# Remove # to enable / 删除示例开头的 # 后启用:\n# 14=https://gh-proxy.org/https://github.com/QT-SAMA/ParallaxRT/releases/download/models-da3-v1/DA3-Small.dynamic.onnx\n# Base: change ID to 15 and Small to Base; Large: ID 16 and Large.\n# Base 将编号改成15、Small改成Base；Large 对应16和Large。\n# Proxy prefix + original asset URL, not release page.\n# 代理前缀加附件原始链接，不是发布页面链接。\n# Other prefixes / 备用前缀: https://ghfast.top/ , https://ghproxy.net/\n# Enable mirror download in settings for built-in GitHub proxies.\n# 开启镜像下载选项后自动尝试内置 GitHub 代理。\n# Public proxies may throttle/fail. Never include access tokens.\n# 公共代理可能限速或失效，不保证速度；勿填写账号令牌。\n# Resume and pinned size/SHA-256 checks apply to all sources.\n# 所有源均保留断点续传、固定大小及 SHA-256 校验。\n";
            DWORD written=0;WriteFile(file,help.data(),static_cast<DWORD>(help.size()),&written,nullptr);CloseHandle(file);
        }
    }
    return path;
}
bool ModelManager::download(int id,bool mirror){
    if(id>=3)mirror=FilterConfigManager::instance().getConfig().useModelMirror;
    const auto& model=spec(id);const std::wstring remote=model.remotePath;const std::wstring official=remote.empty()?L"":remote.rfind(L"https://",0)==0?remote:L"https://huggingface.co"+remote;
    std::vector<std::wstring> sources,alternatives;
    auto add=[&](const std::wstring& url){if(url.rfind(L"https://",0)==0&&std::find(sources.begin(),sources.end(),url)==sources.end())sources.push_back(url);};
    try{
        std::ifstream config(sourceConfigPath());std::string line;
        while(sources.size()<8&&std::getline(config,line)){
            const auto prefix=std::to_string(id)+"=";if(line.rfind(prefix,0)!=0)continue;
            auto value=line.substr(prefix.size());if(!value.empty()&&value.back()=='\r')value.pop_back();
            if(value.empty()||value.size()>4096)continue;
            const int count=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,value.data(),static_cast<int>(value.size()),nullptr,0);
            if(count>0){std::wstring url(count,0);MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,value.data(),static_cast<int>(value.size()),url.data(),count);add(url);}
        }
    }catch(...){}
    // Prefer the domestic FFmpeg release even on a fresh default configuration.
    if(id==9)add(ffmpegMirrorRelease);
    const size_t customCount=sources.size();
    if((isDepthModel(id)||id==19)&&std::wstring(model.remotePath).rfind(L"/",0)==0)alternatives.push_back(L"https://hf-mirror.com"+std::wstring(model.remotePath));
    else if(official.rfind(L"https://files.pythonhosted.org/packages/",0)==0){
        const auto relative=official.substr(std::wstring(L"https://files.pythonhosted.org/packages/").size());
        alternatives.push_back(L"https://mirrors.tuna.tsinghua.edu.cn/pypi/web/packages/"+relative);
        alternatives.push_back(L"https://mirrors.aliyun.com/pypi/packages/"+relative);
    }else if(official.rfind(L"https://api.nuget.org/",0)==0){
        alternatives.push_back(L"https://globalcdn.nuget.org/packages/"+official.substr(official.find_last_of(L'/')+1));
    }else if(id==9)alternatives.push_back(L"https://github.com/GyanD/codexffmpeg/releases/download/8.1.2/ffmpeg-8.1.2-essentials_build.zip");
    if(official.rfind(L"https://github.com/",0)==0){ for(const auto* prefix:{L"https://gh-proxy.org/",L"https://ghfast.top/",L"https://ghproxy.net/"}) alternatives.push_back(std::wstring(prefix)+official); }
    if(id==13)alternatives.push_back(L"https://get.videolan.org/vlc/3.0.23/win64/vlc-3.0.23-win64.zip");
    if(!mirror)add(official);for(const auto& url:alternatives)add(url);if(mirror)add(official);
    const std::wstring group=(isDepthModel(id)?L"models":id<=7?L"pypi":id==8||id==10||id==11?L"nuget":id==9?L"ffmpeg":id==13?L"vr-vlc":L"tensorrt")+std::wstring(mirror?L"-mirror":L"-official");
    {std::lock_guard<std::mutex> lock(sourcePreferenceMutex);const auto found=preferredSourceHosts.find(group);if(found!=preferredSourceHosts.end()){
        const auto prefix=L"https://"+found->second+L"/";auto begin=sources.begin()+static_cast<std::ptrdiff_t>(customCount);
        const auto it=std::find_if(begin,sources.end(),[&](const std::wstring& url){return url.rfind(prefix,0)==0;});if(it!=sources.end())std::rotate(begin,it,it+1);
    }}
    if(sources.empty()){publish(ModelDownloadState::Failed,uiText(L"动态 DA3 模型尚未配置下载源，请使用新版安装包或配置模型下载源。",L"No dynamic DA3 download source is configured. Use the new installer or configure a model source."));return false;}
    const size_t attempts=sources.size()+1;std::wstring failure;
    for(size_t attempt=0;attempt<attempts&&!cancelled_.load();++attempt){
        {std::lock_guard<std::mutex> lock(mutex_);status_.mirror=mirror;status_.bytesPerSecond=0;status_.detail=uiText(L"正在连接下载源…",L"Connecting to download source...");}
        const auto& source=sources[attempt%sources.size()];
        const bool downloaded=id==9&&source==ffmpegMirrorRelease
            ? downloadFfmpegMirror(attempt+1<attempts)
            : downloadFrom(id,source,sources.size()>1&&attempt+1<attempts);
        if(downloaded){const auto host=status().source;std::lock_guard<std::mutex> lock(sourcePreferenceMutex);if(!host.empty())preferredSourceHosts[group]=host;return true;}
        if(cancelled_.load())return false;
        failure=status().detail;
        diagnostics::log("download","asset="+std::to_string(id)+" attempt="+std::to_string(attempt+1)+" failed; trying next verified source");
        if(attempt+1<attempts){publish(ModelDownloadState::Downloading,std::wstring(uiText(L"连接失败或速度过低，正在切换备用源…",L"Connection failed or too slow; switching source..."))+L" "+failure);for(int i=0;i<5&&!cancelled_.load();++i)Sleep(100);}
    }
    publish(ModelDownloadState::Downloading,failure);return false;
}
bool ModelManager::downloadFrom(int id,const std::wstring& sourceUrl,bool allowSlowSwitch) {
    return downloadFile(spec(id),sourceUrl,allowSlowSwitch);
}
bool ModelManager::downloadFfmpegMirror(bool allowSlowSwitch){
    const auto& archive=spec(9);
    const auto final=cacheDirectory()/(std::wstring(archive.filename)+L".part");
    auto staging=final;staging+=L".joining";
    try{
        {std::lock_guard<std::mutex> lock(mutex_);status_.source=L"gitee.com";status_.assetName=L"FFmpeg Gitee";}
        if(fileWithSize(final,archive.bytes)){
            {std::lock_guard<std::mutex> lock(mutex_);status_.received=archive.bytes;status_.total=archive.bytes;status_.bytesPerSecond=0;}
            publish(ModelDownloadState::Verifying,uiText(L"正在校验本地完整安装包…",L"Verifying the complete local archive..."));
            if(verify(final,archive))return true;
            if(cancelled_.load())return false;
        }
        uint64_t base=0;
        for(const auto& part:ffmpegMirrorParts){
            if(cancelled_.load())return false;
            {std::lock_guard<std::mutex> lock(mutex_);status_.assetName=part.name;}
            if(!downloadFile(part,part.remotePath,allowSlowSwitch,base,archive.bytes))return false;
            base+=part.bytes;
        }
        publish(ModelDownloadState::Verifying,uiText(L"分片校验完成，正在合并 FFmpeg 安装包…",L"Parts verified; assembling the FFmpeg archive..."));
        std::ofstream output(staging,std::ios::binary|std::ios::trunc);
        if(!output)throw std::runtime_error("Cannot create the combined FFmpeg archive");
        std::vector<char> buffer(1024*1024);
        for(const auto& part:ffmpegMirrorParts){
            std::ifstream input(cacheDirectory()/(std::wstring(part.filename)+L".part"),std::ios::binary);
            if(!input)throw std::runtime_error("A verified FFmpeg part is missing");
            while(input&&!cancelled_.load()){
                input.read(buffer.data(),static_cast<std::streamsize>(buffer.size()));
                if(input.gcount())output.write(buffer.data(),input.gcount());
                if(!output)throw std::runtime_error("Cannot assemble FFmpeg (check disk space)");
            }
            if(input.bad())throw std::runtime_error("Cannot read a verified FFmpeg part");
            if(cancelled_.load()){output.close();std::error_code ec;std::filesystem::remove(staging,ec);return false;}
        }
        output.close();
        if(!output||!fileWithSize(staging,archive.bytes)||!verify(staging,archive)){
            std::error_code ec;std::filesystem::remove(staging,ec);
            if(cancelled_.load())return false;
            throw std::runtime_error("Combined FFmpeg SHA-256 verification failed");
        }
        if(cancelled_.load())return false;
        if(!MoveFileExW(staging.c_str(),final.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))throw std::runtime_error("Cannot publish the verified FFmpeg archive");
        for(const auto& part:ffmpegMirrorParts){std::error_code ec;std::filesystem::remove(cacheDirectory()/(std::wstring(part.filename)+L".part"),ec);}
        {std::lock_guard<std::mutex> lock(mutex_);status_.received=archive.bytes;status_.total=archive.bytes;status_.bytesPerSecond=0;status_.assetName=L"FFmpeg Gitee";}
        diagnostics::log("download","Gitee FFmpeg parts verified and assembled successfully");return true;
    }catch(const std::exception& ex){
        std::error_code ec;std::filesystem::remove(staging,ec);
        diagnostics::log("download",std::string("Gitee FFmpeg mirror failed; retaining verified parts for retry: ")+ex.what());
        publish(ModelDownloadState::Downloading,uiText(L"Gitee 分片下载或合并失败，尝试备用源…",L"Gitee download or assembly failed; trying another source..."));return false;
    }
}
bool ModelManager::downloadFile(const ModelSpec& model,const std::wstring& sourceUrl,bool allowSlowSwitch,
    uint64_t progressBase,uint64_t progressTotal) {
    if(!progressTotal)progressTotal=model.bytes;
    const auto temporary = cacheDirectory() / (std::wstring(model.filename) + L".part");
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.state = ModelDownloadState::Downloading;
        status_.detail=uiText(L"正在连接下载源…",L"Connecting to download source...");
    }
    auto fail = [&](const std::wstring& detail) { publish(ModelDownloadState::Downloading, detail); return false; };
#ifdef PARALLAXRT_MODEL_TESTS
    wchar_t noNetwork[8]{};
    if (GetEnvironmentVariableW(L"PARALLAXRT_TEST_NO_NETWORK", noNetwork, 8))
        return fail(L"Network is forbidden during offline validation");
#endif
    std::error_code ec;
    uint64_t offset = std::filesystem::exists(temporary) ? std::filesystem::file_size(temporary, ec) : 0;
    if (ec || offset > model.bytes) offset = 0;
    {std::lock_guard<std::mutex> lock(mutex_);status_.received=progressBase+offset;status_.total=progressTotal;}
    if (offset == model.bytes) {
        publish(ModelDownloadState::Verifying);
        if (verify(temporary, model)) return true;
        if (cancelled_.load()) return false;
        std::filesystem::remove(temporary, ec);
        offset = 0;
    }
    InternetHandle session(WinHttpOpen(L"ParallaxRT/1.0 ModelDownloader", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.value) return fail(httpError(L"WinHttpOpen"));
    if (!WinHttpSetTimeouts(session.value, 8000, 10000, 15000, 20000))
        return fail(httpError(L"Configure network timeout"));
    URL_COMPONENTS parts{};parts.dwStructSize=sizeof(parts);parts.dwHostNameLength=parts.dwUrlPathLength=parts.dwExtraInfoLength=static_cast<DWORD>(-1);
    if(!WinHttpCrackUrl(sourceUrl.c_str(),0,0,&parts)||parts.nScheme!=INTERNET_SCHEME_HTTPS)return fail(L"Invalid HTTPS download URL");
    std::wstring hostStorage(parts.lpszHostName,parts.dwHostNameLength),requestPath(parts.lpszUrlPath,parts.dwUrlPathLength);
    if(parts.dwExtraInfoLength)requestPath.append(parts.lpszExtraInfo,parts.dwExtraInfoLength);
    const wchar_t* host=hostStorage.c_str();
    {std::lock_guard<std::mutex> lock(mutex_);status_.source=hostStorage;status_.received=progressBase+offset;status_.total=progressTotal;status_.bytesPerSecond=0;}
#ifdef PARALLAXRT_MODEL_TESTS
    wchar_t testHost[256]{};
    if (hostStorage==L"huggingface.co" && GetEnvironmentVariableW(L"PARALLAXRT_TEST_OFFICIAL_HOST", testHost, 256)) host = testHost;
#endif
    InternetHandle connection(WinHttpConnect(session.value, host,
                                            parts.nPort, 0));
    if (!connection.value) return fail(httpError(L"WinHttpConnect"));
    InternetHandle request(WinHttpOpenRequest(connection.value, L"GET", requestPath.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request.value) return fail(httpError(L"WinHttpOpenRequest"));
    const HINTERNET requestHandle = request.value;
    request.value = nullptr; // The guarded active slot owns this handle now.
    auto releaseRequest = [this](void* handle) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (activeRequest_ == handle) { WinHttpCloseHandle(handle); activeRequest_ = nullptr; }
    };
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancelled_.load()) { WinHttpCloseHandle(requestHandle); return false; }
        activeRequest_ = requestHandle;
    }
    std::unique_ptr<void, decltype(releaseRequest)> activeGuard(requestHandle, releaseRequest);
    std::atomic_bool finished{false};std::atomic<ULONGLONG> lastData{GetTickCount64()};
    std::thread watchdog([&]{while(!finished.load()){Sleep(100);if(!finished.load()&&!cancelled_.load()&&GetTickCount64()-lastData.load()>25000){std::lock_guard<std::mutex> lock(mutex_);if(activeRequest_==requestHandle){WinHttpCloseHandle(requestHandle);activeRequest_=nullptr;}break;}}});
    struct WatchdogGuard{std::atomic_bool& done;std::thread& thread;~WatchdogGuard(){done=true;if(thread.joinable())thread.join();}}watchdogGuard{finished,watchdog};
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(requestHandle, WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects));
    std::wstring headers = L"Accept-Encoding: identity\r\n";
    if (offset) headers += L"Range: bytes=" + std::to_wstring(offset) + L"-\r\n";
    if (cancelled_.load()) return false;
    if (!WinHttpSendRequest(requestHandle, headers.c_str(), static_cast<DWORD>(headers.size()),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(requestHandle, nullptr))
        return fail(httpError(L"Download request"));
    DWORD code = 0, size = sizeof(code);
    if (!WinHttpQueryHeaders(requestHandle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &code, &size, WINHTTP_NO_HEADER_INDEX))
        return fail(httpError(L"HTTP status"));
    lastData=GetTickCount64();
    if (code != 200 && code != 206) return fail(L"HTTP " + std::to_wstring(code));
    if(code==200){
        wchar_t length[64]{};DWORD lengthBytes=sizeof(length);
        if(WinHttpQueryHeaders(requestHandle,WINHTTP_QUERY_CONTENT_LENGTH,WINHTTP_HEADER_NAME_BY_INDEX,length,&lengthBytes,WINHTTP_NO_HEADER_INDEX)&&_wcstoui64(length,nullptr,10)!=model.bytes)
            return fail(uiText(L"来源文件大小不匹配，切换备用源",L"Source file size mismatch; trying another source"));
        offset=0;
    }
    if (code == 206) {
        wchar_t range[256]{}; DWORD rangeSize = sizeof(range);
        unsigned long long start = 0, end = 0, total = 0;
        if (!WinHttpQueryHeaders(requestHandle, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX,
                                 range, &rangeSize, WINHTTP_NO_HEADER_INDEX) ||
            swscanf_s(range, L"bytes %llu-%llu/%llu", &start, &end, &total) != 3 ||
            start != offset || total != model.bytes || end < start || end >= total)
            return fail(L"Invalid resume response");
    }
    std::ofstream output(temporary, std::ios::binary | (offset ? std::ios::app : std::ios::trunc));
    if (!output) return fail(L"Cannot write model file");
    std::array<char, 65536> buffer{};
    uint64_t received = offset;
    auto sampleAt=GetTickCount64(),slowAt=sampleAt;uint64_t sampleBytes=offset,slowBytes=offset;
    {std::lock_guard<std::mutex> lock(mutex_);status_.detail=uiText(L"正在接收文件…",L"Receiving file...");}
    while (!cancelled_.load()) {
        DWORD count = 0;
        if (!WinHttpReadData(requestHandle, buffer.data(), static_cast<DWORD>(buffer.size()), &count))
            return fail(httpError(L"Receive data"));
        if (!count) break;
        if (received + count > model.bytes) return fail(L"Unexpected model size");
        output.write(buffer.data(), count);
        if (!output) return fail(L"Write failed (check disk space)");
        received += count;
        const auto now=GetTickCount64();lastData=now;
        if(allowSlowSwitch&&now-slowAt>=20000&&model.bytes-received>2ULL*1024*1024){
            const auto rate=(received-slowBytes)*1000/(now-slowAt);slowAt=now;slowBytes=received;
            if(rate<256*1024)return fail(uiText(L"持续低速，尝试其他下载源",L"Sustained low speed; trying another source"));
        }
        std::lock_guard<std::mutex> guard(mutex_);status_.received=progressBase+received;
        if(now-sampleAt>=1000){status_.bytesPerSecond=(received-sampleBytes)*1000.0/(now-sampleAt);sampleAt=now;sampleBytes=received;}
    }
    output.close();finished=true;
    if (cancelled_.load()) return false;
    if (received != model.bytes || !output) return fail(L"Incomplete model download");
    publish(ModelDownloadState::Verifying,uiText(L"下载完成，正在校验 SHA-256…",L"Download complete; verifying SHA-256..."));
    if (!verify(temporary, model)) {
        if (!cancelled_.load()) std::filesystem::remove(temporary, ec);
        return fail(L"SHA-256 verification failed");
    }
    return true;
}
} // namespace parallaxrt
