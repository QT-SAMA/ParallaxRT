#include "core/localization.h"
#include "core/cuda_runtime_manager.h"
#include "core/ffmpeg_runtime.h"
#include "core/directml_runtime.h"
#include "core/model_manager.h"
#include "core/tensorrt_runtime.h"
#include "core/vr_runtime.h"
#include <windows.h>
#include <array>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <vector>
#include <zlib.h>

namespace parallaxrt {
namespace {
const std::set<std::string> runtimeNames = {
    "cudart64_12.dll", "cublas64_12.dll", "cublasLt64_12.dll", "cufft64_11.dll",
    "cudnn64_9.dll", "cudnn_adv64_9.dll", "cudnn_cnn64_9.dll", "cudnn_ops64_9.dll",
    "cudnn_graph64_9.dll", "cudnn_engines_precompiled64_9.dll", "cudnn_engines_runtime_compiled64_9.dll",
    "cudnn_engines_tensor_ir64_9.dll", "cudnn_ext64_9.dll", "cudnn_heuristic64_9.dll",
    "nvrtc64_120_0.dll", "nvrtc-builtins64_128.dll",
    "onnxruntime_providers_cuda.dll", "onnxruntime_providers_shared.dll"
};
const std::set<std::string> trtNames={"onnxruntime_providers_tensorrt.dll","nvinfer_10.dll","nvinfer_plugin_10.dll","nvonnxparser_10.dll",
    "nvinfer_builder_resource_sm75_10.dll","nvinfer_builder_resource_sm80_10.dll","nvinfer_builder_resource_sm86_10.dll",
    "nvinfer_builder_resource_sm89_10.dll","nvinfer_builder_resource_sm90_10.dll","nvinfer_builder_resource_sm120_10.dll","nvinfer_builder_resource_ptx_10.dll"};
const std::set<std::string> dmlNames={"onnxruntime.dll","onnxruntime_providers_shared.dll","DirectML.dll"};
std::mutex runtimeMutex;
std::mutex trtCheckMutex;ULONGLONG trtChecked=0;bool trtPresent=false;
std::string lastError;
bool disabled = false;
ULONGLONG lastReadyCheck = 0;
bool cachedReady = false;
HMODULE renderer = nullptr;
using RenderFunction = BOOL (*)(const cv::Mat*, const cv::Mat*, const DibrParameters*, int, cv::Mat*, int);
using ResetFunction = void (*)();
RenderFunction renderFunction = nullptr;
ResetFunction resetFunction = nullptr;

uint16_t u16(const unsigned char* data) { return data[0] | static_cast<uint16_t>(data[1]) << 8; }
uint32_t u32(const unsigned char* data) { return u16(data) | static_cast<uint32_t>(u16(data + 2)) << 16; }
void readExact(std::ifstream& input, void* buffer, size_t bytes) {
    input.read(static_cast<char*>(buffer), static_cast<std::streamsize>(bytes));
    if (static_cast<size_t>(input.gcount()) != bytes) throw std::runtime_error("Truncated runtime archive");
}
void writeManifest(const std::filesystem::path& path, const std::string& identifier,
                   const std::vector<std::string>& names) {
    auto temporary = path; temporary += L".tmp";
    std::ofstream output(temporary);
    output << identifier << '\n';
    for (const auto& name : names) {
        const auto file = path.parent_path() / name;
        output << name << ' ' << std::filesystem::file_size(file) << ' '
               << std::filesystem::last_write_time(file).time_since_epoch().count() << '\n';
    }
    output.close();
    if (!output || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        throw std::runtime_error("Cannot publish CUDA verification manifest");
}
bool checkManifest(const std::filesystem::path& path, const std::string& identifier, bool all, bool tools = false, bool dml = false, bool trt = false) {
    const std::set<std::string> accepted=trt ? trtNames : dml ? dmlNames : tools ? std::set<std::string>{"ffmpeg.exe","ffprobe.exe"} : runtimeNames;
    std::ifstream input(path);
    std::string header, name;
    input >> header;
    if (header != identifier) return false;
    std::set<std::string> found;
    uint64_t bytes; int64_t timestamp;
    while (input >> name >> bytes >> timestamp) {
        if (!accepted.count(name)) return false;
        const auto file = path.parent_path() / name;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(file, ec) || std::filesystem::file_size(file, ec) != bytes || ec ||
            std::filesystem::last_write_time(file, ec).time_since_epoch().count() != timestamp || ec) return false;
        found.insert(name);
    }
    return !found.empty() && (!all || found == accepted);
}
// ZIP central-directory parsing with streaming DEFLATE extraction. Only fixed DLL names
// are accepted: headers, import libraries, other architectures and tools are discarded.
std::vector<std::string> extractRuntime(const std::filesystem::path& archive,
                                       const std::filesystem::path& destination, std::atomic_bool& cancelled, bool tools = false, bool dml = false, bool trt = false, bool vr = false) {
    std::ifstream input(archive, std::ios::binary);
    const auto bytes = std::filesystem::file_size(archive);
    const size_t tailBytes = static_cast<size_t>((std::min)(bytes, uint64_t(65557)));
    std::vector<unsigned char> tail(tailBytes);
    input.seekg(static_cast<std::streamoff>(bytes - tailBytes)); readExact(input, tail.data(), tailBytes);
    size_t end = tailBytes;
    while (end >= 22) { --end; if (end + 22 <= tailBytes && u32(tail.data() + end) == 0x06054b50) break; }
    if (end + 22 > tailBytes || u32(tail.data() + end) != 0x06054b50) throw std::runtime_error("Invalid runtime ZIP archive");
    const auto count = u16(tail.data() + end + 10);
    uint64_t centralOffset = u32(tail.data() + end + 16);
    if (count == 65535 || centralOffset == 0xffffffff) throw std::runtime_error("ZIP64 runtime archives are not supported");
    std::vector<std::string> extracted;
    for (unsigned int index = 0; index < count; ++index) {
        if (cancelled.load()) throw std::runtime_error("Runtime installation cancelled");
        input.clear(); input.seekg(static_cast<std::streamoff>(centralOffset));
        std::array<unsigned char, 46> entry{}; readExact(input, entry.data(), entry.size());
        if (u32(entry.data()) != 0x02014b50) throw std::runtime_error("Invalid ZIP directory");
        const auto nameSize = u16(entry.data() + 28), extraSize = u16(entry.data() + 30), commentSize = u16(entry.data() + 32);
        std::string fullName(nameSize, '\0'); readExact(input, fullName.data(), nameSize);
        centralOffset += 46 + nameSize + extraSize + commentSize;
        const auto slash = fullName.find_last_of("/\\");
        const auto name = fullName.substr(slash == std::string::npos ? 0 : slash + 1);
        std::string lowerName = name;
        std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        std::string relative;
        if(vr){const std::string prefix="vlc-3.0.23/";if(fullName.rfind(prefix,0)!=0)continue;relative=fullName.substr(prefix.size());if(relative.empty()||relative.back()=='/')continue;if(relative.find("..")!=std::string::npos||relative.find('\\')!=std::string::npos||relative.find(':')!=std::string::npos||relative.front()=='/')throw std::runtime_error("Unsafe VR package entry");}
        if(trt&&name=="onnxruntime_providers_tensorrt.dll"&&fullName.rfind("runtimes/win-x64/native/",0)!=0)continue;
        if(dml&&dmlNames.count(name)&&fullName.rfind("runtimes/win-x64/native/",0)!=0&&fullName.rfind("bin/x64-win/",0)!=0)continue;
        const bool runtimeFile = vr ? (lowerName.size()>4&&lowerName.substr(lowerName.size()-4)==".dll") : trt ? trtNames.count(name)!=0 : dml ? dmlNames.count(name)!=0 : tools ? (name=="ffmpeg.exe" || name=="ffprobe.exe") : runtimeNames.count(name) != 0;
        const bool licenseFile = lowerName == "license" || lowerName == "license.txt" || (dml && lowerName=="license-code.txt") ||
                                 lowerName == "thirdpartynotices.txt" || (tools && (lowerName=="readme.txt" || lowerName=="copying.gplv3")) || (vr&&(lowerName.rfind("copying",0)==0||lowerName.rfind("authors",0)==0||lowerName.rfind("thanks",0)==0));
        if (!runtimeFile && !licenseFile) continue;
        if (u16(entry.data() + 8) & 1) throw std::runtime_error("Encrypted runtime archive");
        const auto method = u16(entry.data() + 10);
        uint64_t remaining = u32(entry.data() + 20), expected = u32(entry.data() + 24);
        const auto expectedCrc = u32(entry.data() + 16), localOffset = u32(entry.data() + 42);
        if (licenseFile && expected > 4 * 1024 * 1024) throw std::runtime_error("Oversized runtime license file");
        if (remaining == 0xffffffff || expected == 0xffffffff || localOffset == 0xffffffff || (method != 0 && method != 8))
            throw std::runtime_error("Unsupported runtime archive entry");
        input.seekg(localOffset);
        std::array<unsigned char, 30> local{}; readExact(input, local.data(), local.size());
        if (u32(local.data()) != 0x04034b50) throw std::runtime_error("Invalid ZIP entry header");
        input.seekg(u16(local.data() + 26) + u16(local.data() + 28), std::ios::cur);
        const auto target = vr ? destination/relative : runtimeFile ? destination / name :
            destination / L"licenses" / archive.filename() / name;
        std::filesystem::create_directories(target.parent_path());
        auto temporary = target; temporary += L".extracting";
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error("Cannot extract runtime DLL");
        std::array<unsigned char, 65536> compressed{}, uncompressed{};
        uint64_t written = 0; uLong crc = crc32(0, nullptr, 0);
        z_stream stream{};
        if (method == 8 && inflateInit2(&stream, -MAX_WBITS) != Z_OK) throw std::runtime_error("Cannot initialize ZIP decoder");
        int result = Z_OK;
        try {
            while (remaining && !cancelled.load()) {
                const auto block = static_cast<size_t>((std::min)(remaining, uint64_t(compressed.size())));
                readExact(input, compressed.data(), block); remaining -= block;
                stream.next_in = compressed.data(); stream.avail_in = static_cast<uInt>(block);
                do {
                    size_t produced = block;
                    const unsigned char* data = compressed.data();
                    if (method == 8) {
                        stream.next_out = uncompressed.data(); stream.avail_out = static_cast<uInt>(uncompressed.size());
                        result = inflate(&stream, Z_NO_FLUSH);
                        if (result != Z_OK && result != Z_STREAM_END && !(result == Z_BUF_ERROR && stream.avail_in == 0))
                            throw std::runtime_error("runtime ZIP decompression failed (zlib " + std::to_string(result) + ")");
                        produced = uncompressed.size() - stream.avail_out; data = uncompressed.data();
                    }
                    written += produced;
                    if (written > expected) throw std::runtime_error("runtime ZIP entry size mismatch");
                    output.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(produced));
                    crc = crc32(crc, data, static_cast<uInt>(produced));
                    if (!output) throw std::runtime_error("runtime DLL write failed (check disk space)");
                    if (method == 0 || result == Z_STREAM_END || result == Z_BUF_ERROR) break;
                } while (stream.avail_in || stream.avail_out == 0);
            }
        } catch (...) { if (method == 8) inflateEnd(&stream); throw; }
        if (method == 8) inflateEnd(&stream);
        output.close();
        if (cancelled.load()) throw std::runtime_error("Runtime installation cancelled");
        if (!output || written != expected || crc != expectedCrc || (method == 8 && result != Z_STREAM_END))
            throw std::runtime_error("runtime DLL checksum mismatch");
        if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("Cannot publish runtime DLL (restart the player if it is in use)");
        if (runtimeFile) extracted.push_back(vr?relative:name);
    }
    if (extracted.empty()) throw std::runtime_error("Archive contains no matching CUDA runtime DLLs");
    return extracted;
}
} // namespace

std::filesystem::path VrRuntime::directory(){return ModelManager::cacheDirectory().parent_path()/L"runtime"/L"vlc-3.0.23";}
bool VrRuntime::installed(){
    // Settings polls this frequently. Revalidate on publication and at most every 5 s.
    static std::mutex mutex;static ULONGLONG checked=0;static bool present=false;
    static std::filesystem::file_time_type previous{};
    std::lock_guard<std::mutex> guard(mutex);
    try{
        const auto root=directory();std::error_code error;
        const auto modified=std::filesystem::last_write_time(root/L"complete.manifest",error);
        const auto now=GetTickCount64();
        if(!error&&checked&&modified==previous&&now-checked<5000)return present;
        checked=now;previous=modified;present=false;if(error)return false;
        std::ifstream manifest(root/L"complete.manifest");std::string id,name;manifest>>id;
        if(id!=ModelManager::spec(13).sha256)return false;
        uint64_t bytes;int64_t stamp;unsigned files=0;
        while(manifest>>name){
            if(!(manifest>>bytes>>stamp)||name.find("..")!=std::string::npos||name.find(':')!=std::string::npos||name.front()=='/'||name.find('\\')!=std::string::npos)return false;
            const auto path=root/name;
            if(!std::filesystem::is_regular_file(path)||std::filesystem::file_size(path)!=bytes||std::filesystem::last_write_time(path).time_since_epoch().count()!=stamp)return false;
            ++files;
        }
        present=manifest.eof()&&files>10&&std::filesystem::is_regular_file(root/L"libvlc.dll")&&std::filesystem::is_regular_file(root/L"libvlccore.dll")&&std::filesystem::is_directory(root/L"plugins");
        return present;
    }catch(...){present=false;return false;}
}
void VrRuntime::install(ModelManager& downloads){
    if(installed()){downloads.publish(ModelDownloadState::Ready);return;}auto root=directory();std::filesystem::create_directories(root);std::filesystem::create_directories(ModelManager::cacheDirectory());
    HANDLE lock=CreateFileW((root/L"install.lock").c_str(),GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);if(lock==INVALID_HANDLE_VALUE)throw std::runtime_error("VR runtime is being installed by another process");struct Guard{HANDLE h;~Guard(){CloseHandle(h);}} guard{lock};
    if(installed()){downloads.publish(ModelDownloadState::Ready);return;}
    HANDLE usage=CreateFileW((root/L"use.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(usage==INVALID_HANDLE_VALUE)throw std::runtime_error("Close the VR player before repairing its runtime");Guard usageGuard{usage};
    ULARGE_INTEGER free{};if(!GetDiskFreeSpaceExW(root.c_str(),&free,nullptr,nullptr)||free.QuadPart<600ULL*1024*1024)throw std::runtime_error("VR runtime setup requires 600 MB free space");
    {std::lock_guard<std::mutex> status(downloads.mutex_);downloads.status_.assetName=ModelManager::spec(13).name;downloads.status_.total=ModelManager::spec(13).bytes;}
    const auto archive=CudaRuntime::bundledDirectory()/L"tools"/L"vr"/ModelManager::spec(13).filename;
    downloads.publish(ModelDownloadState::Verifying,uiText(L"正在校验离线 VR 环境…",L"Verifying bundled VR runtime..."));
    if(!downloads.verify(archive,ModelManager::spec(13)))throw std::runtime_error("Bundled VR archive missing or corrupt; reinstall ParallaxRT");
    auto files=extractRuntime(archive,root,downloads.cancelled_,false,false,false,true);
    if(downloads.cancelled_)throw std::runtime_error("VR runtime installation cancelled");writeManifest(root/L"complete.manifest",ModelManager::spec(13).sha256,files);if(!installed())throw std::runtime_error("Incomplete VR network playback runtime");
    std::ofstream(root/L"SOURCES.txt")<<"VideoLAN VLC 3.0.23, portable Windows x64 runtime\nhttps://download.videolan.org/pub/videolan/vlc/3.0.23/\nhttps://code.videolan.org/videolan/vlc/-/tree/3.0.23\nSee included COPYING files and upstream licenses.\n";
    downloads.publish(ModelDownloadState::Ready);
}

void VrRuntime::uninstall(){
    const auto root=directory();if(!std::filesystem::exists(root))return;
    HANDLE installer=CreateFileW((root/L"install.lock").c_str(),GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(installer==INVALID_HANDLE_VALUE)throw std::runtime_error("VR runtime setup is busy");
    struct Guard{HANDLE value;~Guard(){CloseHandle(value);}} installGuard{installer};
    HANDLE usage=CreateFileW((root/L"use.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(usage==INVALID_HANDLE_VALUE)throw std::runtime_error("Close all VR playback windows before uninstalling the VR runtime");
    Guard usageGuard{usage};
    // Both locks remain in this dedicated runtime folder. No models, GPU runtime,
    // application binaries, or user media are included in this traversal.
    std::filesystem::remove(root/L"complete.manifest");
    for(const auto& item:std::filesystem::directory_iterator(root)){
        const auto name=item.path().filename();if(name==L"install.lock"||name==L"use.lock")continue;
        std::filesystem::remove_all(item.path());
    }
}

namespace {
bool packagedFfmpeg(){
    try{
        const auto root=CudaRuntime::bundledDirectory()/L"tools"/L"ffmpeg";
        std::ifstream marker(root/L"VERSION.txt");std::string version;marker>>version;
        return version=="8.1.2"&&std::filesystem::is_regular_file(root/L"ffmpeg.exe")&&std::filesystem::is_regular_file(root/L"ffprobe.exe")&&
            std::filesystem::file_size(root/L"ffmpeg.exe")==101897728&&std::filesystem::file_size(root/L"ffprobe.exe")==101692928;
    }catch(...){return false;}
}
}
std::filesystem::path FfmpegRuntime::directory() {
    if(packagedFfmpeg())return CudaRuntime::bundledDirectory()/L"tools"/L"ffmpeg";
    return ModelManager::cacheDirectory().parent_path()/L"runtime"/L"ffmpeg-8.1.2";
}
bool FfmpegRuntime::installed() {
    if(packagedFfmpeg())return true;
    try{
        const auto root=directory();if(!checkManifest(root/L"complete.manifest",ModelManager::spec(9).sha256,true,true))return false;
        return std::filesystem::is_regular_file(root/L"ffmpeg.exe")&&std::filesystem::is_regular_file(root/L"ffprobe.exe")&&
            std::filesystem::file_size(root/L"ffmpeg.exe")==101897728&&std::filesystem::file_size(root/L"ffprobe.exe")==101692928;
    }catch(...){return false;}
}

void FfmpegRuntime::install(ModelManager& downloads){
    if(installed()){downloads.publish(ModelDownloadState::Ready);return;}
    const auto root=directory();std::filesystem::create_directories(root);std::filesystem::create_directories(ModelManager::cacheDirectory());
    HANDLE handle=CreateFileW((root/L"install.lock").c_str(),GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    while(handle==INVALID_HANDLE_VALUE&&GetLastError()==ERROR_SHARING_VIOLATION&&!downloads.cancelled_.load()){
        downloads.publish(ModelDownloadState::Downloading,uiText(L"正在等待其他进程完成环境安装…",L"Waiting for another process to finish runtime setup..."));
        Sleep(100);handle=CreateFileW((root/L"install.lock").c_str(),GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    }
    if(handle==INVALID_HANDLE_VALUE)throw std::runtime_error("Cannot lock the FFmpeg installation directory");
    struct Lock{HANDLE h;~Lock(){CloseHandle(h);}}lock{handle};
    if(installed()){downloads.publish(ModelDownloadState::Ready);return;}
    ULARGE_INTEGER free{};if(!GetDiskFreeSpaceExW(root.c_str(),&free,nullptr,nullptr)||free.QuadPart<400ULL*1024*1024)throw std::runtime_error("FFmpeg setup needs 400 MB of free disk space");
    const auto& spec=ModelManager::spec(9);
    {std::lock_guard<std::mutex> guard(downloads.mutex_);downloads.status_.assetName=spec.name;downloads.status_.total=spec.bytes;downloads.status_.received=0;}
    if(!downloads.download(9,false)){downloads.publish(downloads.cancelled_.load()?ModelDownloadState::Cancelled:ModelDownloadState::Failed,downloads.status().detail);return;}
    downloads.publish(ModelDownloadState::Verifying,uiText(L"正在安装 FFmpeg…",L"Installing FFmpeg..."));
    const auto archive=ModelManager::cacheDirectory()/(std::wstring(spec.filename)+L".part");
    const auto names=extractRuntime(archive,root,downloads.cancelled_,true);
    if(std::set<std::string>(names.begin(),names.end())!=std::set<std::string>{"ffmpeg.exe","ffprobe.exe"})throw std::runtime_error("FFmpeg package is incomplete");
    if(downloads.cancelled_.load()){downloads.publish(ModelDownloadState::Cancelled);return;}
    writeManifest(root/L"complete.manifest",spec.sha256,names);std::filesystem::remove(archive);
    std::ofstream(root/L"VERSION.txt")<<"8.1.2\n";
    std::ofstream(root/L"SOURCES.txt")<<"FFmpeg 8.1.2 essentials (Gyan, GPLv3)\nhttps://www.gyan.dev/ffmpeg/builds/\nDomestic mirror: https://gitee.com/QTsama/ffmpeg/releases/tag/v8.1.2\nhttps://github.com/FFmpeg/FFmpeg/tree/n8.1.2\nOriginal notices are preserved under licenses/.\n";
    downloads.publish(ModelDownloadState::Ready);
}
void FfmpegRuntime::ensure(const std::function<bool()>& cancelled,const std::function<void()>& progress){
    auto& manager=ModelManager::instance();bool requested=false;
    while(!installed()){
        if(cancelled&&cancelled())throw std::runtime_error("FFmpeg setup wait cancelled");
        if(progress)progress();
        if(!manager.busy()){
            const auto state=manager.status();
            if(requested&&state.model==9&&(state.state==ModelDownloadState::Failed||state.state==ModelDownloadState::Cancelled))throw std::runtime_error("FFmpeg installation failed or was cancelled. Retry in Advanced settings.");
            manager.request(9,false,true);requested=true;
        }
        Sleep(100);
    }
}
bool TensorRTRuntime::installed(){
    std::lock_guard<std::mutex> guard(trtCheckMutex);const auto now=GetTickCount64();
    if(trtChecked&&now-trtChecked<5000)return trtPresent;trtChecked=now;
    try{trtPresent=checkManifest(directory()/L"tensorrt.manifest","ParallaxRT-TRT-10.14.1.48-ORT1.24.4",true,false,false,true);}catch(...){trtPresent=false;}return trtPresent;
}
void TensorRTRuntime::install(ModelManager& downloads){
    if(!CudaRuntime::installed()){
        CudaRuntime::install(downloads);
        if(downloads.cancelled_.load()||downloads.status().state!=ModelDownloadState::Ready)return;
    }
    const auto root=directory();std::filesystem::create_directories(root);
    HANDLE handle=CreateFileW((root/L"install.lock").c_str(),GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    while(handle==INVALID_HANDLE_VALUE&&GetLastError()==ERROR_SHARING_VIOLATION&&!downloads.cancelled_.load()){
        downloads.publish(ModelDownloadState::Downloading,uiText(L"正在等待其他进程完成环境安装…",L"Waiting for another process to finish runtime setup..."));
        Sleep(100);handle=CreateFileW((root/L"install.lock").c_str(),GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    }
    if(handle==INVALID_HANDLE_VALUE)throw std::runtime_error("Cannot lock the NVIDIA runtime installation directory");
    struct Lock{HANDLE h;~Lock(){CloseHandle(h);}}lock{handle};
    if(installed()){downloads.publish(ModelDownloadState::Ready);return;}
    ULARGE_INTEGER free{};if(!GetDiskFreeSpaceExW(root.c_str(),&free,nullptr,nullptr)||free.QuadPart<6ULL*1024*1024*1024)throw std::runtime_error("TensorRT setup needs 6 GB of free disk space");
    for(int asset:{8,12}){
        if(downloads.cancelled_.load()){downloads.publish(ModelDownloadState::Cancelled);return;}
        const auto& spec=ModelManager::spec(asset);
        {std::lock_guard<std::mutex> guard(downloads.mutex_);downloads.status_.assetName=spec.name;downloads.status_.total=spec.bytes;downloads.status_.received=0;}
        if(!downloads.download(asset,false)){downloads.publish(downloads.cancelled_.load()?ModelDownloadState::Cancelled:ModelDownloadState::Failed,downloads.status().detail);return;}
        downloads.publish(ModelDownloadState::Verifying,uiText(L"正在安装 TensorRT…",L"Installing TensorRT..."));
        const auto archive=ModelManager::cacheDirectory()/(std::wstring(spec.filename)+L".part");
        const auto names=extractRuntime(archive,root,downloads.cancelled_,false,false,true);
        if(downloads.cancelled_.load()){downloads.publish(ModelDownloadState::Cancelled);return;}
        const auto expected=asset==8?std::set<std::string>{"onnxruntime_providers_tensorrt.dll"}:[] {auto names=trtNames;names.erase("onnxruntime_providers_tensorrt.dll");return names;}();
        if(std::set<std::string>(names.begin(),names.end())!=expected)throw std::runtime_error("TensorRT package is missing required runtime libraries");
        std::filesystem::remove(archive);
    }
    if(downloads.cancelled_.load()){downloads.publish(ModelDownloadState::Cancelled);return;}
    writeManifest(root/L"tensorrt.manifest","ParallaxRT-TRT-10.14.1.48-ORT1.24.4",{trtNames.begin(),trtNames.end()});
    {std::lock_guard<std::mutex> guard(trtCheckMutex);trtChecked=0;}
    std::ofstream(root/L"TENSORRT-SOURCES.txt")<<"NVIDIA TensorRT 10.14.1.48 CUDA 12, official NVIDIA wheel\nhttps://pypi.nvidia.com/tensorrt-cu12-libs/\nONNX Runtime GPU Windows 1.24.4 (MIT), NuGet\nOriginal notices are preserved under licenses/.\n";
    downloads.publish(ModelDownloadState::Ready,uiText(L"TensorRT 已安装，请重启软件及播放器。",L"TensorRT installed. Restart the application and player."));
}

bool DirectMLRuntime::installed() {
    // Both the live filter and settings UI poll availability; avoid per-frame disk I/O.
    static std::mutex mutex;static ULONGLONG checked=0;static bool present=false;
    std::lock_guard<std::mutex> guard(mutex);const auto now=GetTickCount64();
    if(checked&&now-checked<5000)return present;
    checked=now;
    try{present=checkManifest(directory()/L"complete.manifest","ParallaxRT-DML-1.24.4-1.15.4",true,false,true);}catch(...){present=false;}
    return present;
}
void DirectMLRuntime::install(ModelManager& downloads) {
    if(installed()){downloads.publish(ModelDownloadState::Ready);return;}
    const auto destination=directory();std::filesystem::create_directories(destination);
    std::filesystem::create_directories(ModelManager::cacheDirectory());
    HANDLE handle=CreateFileW((destination/L"install.lock").c_str(),GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(handle==INVALID_HANDLE_VALUE)throw std::runtime_error("Another application is installing DirectML; retry later");
    struct Lock {HANDLE handle;~Lock(){CloseHandle(handle);}}lock{handle};
    ULARGE_INTEGER free{};if(!GetDiskFreeSpaceExW(destination.c_str(),&free,nullptr,nullptr)||free.QuadPart<512ULL*1024*1024)throw std::runtime_error("DirectML setup needs 512 MB of free disk space");
    for(int asset:{10,11}){
        if(downloads.cancelled_.load()){downloads.publish(ModelDownloadState::Cancelled);return;}
        const auto& spec=ModelManager::spec(asset);
        const auto marker=destination/(L"component-"+std::to_wstring(asset)+L".manifest");
        if(checkManifest(marker,spec.sha256,false,false,true))continue;
        {std::lock_guard<std::mutex> guard(downloads.mutex_);downloads.status_.assetName=spec.name;downloads.status_.received=0;downloads.status_.total=spec.bytes;}
        if(!downloads.download(asset,false)){downloads.publish(downloads.cancelled_.load()?ModelDownloadState::Cancelled:ModelDownloadState::Failed,downloads.status().detail);return;}
        downloads.publish(ModelDownloadState::Verifying,parallaxrt::uiText(L"Installing DirectML / 正在安装 DirectML 环境", L"Installing DirectML"));
        const auto archive=ModelManager::cacheDirectory()/(std::wstring(spec.filename)+L".part");
        const auto files=extractRuntime(archive,destination,downloads.cancelled_,false,true);
        const std::set<std::string> found(files.begin(),files.end());
        const std::set<std::string> expected=asset==10?std::set<std::string>{"onnxruntime.dll","onnxruntime_providers_shared.dll"}:std::set<std::string>{"DirectML.dll"};
        if(found!=expected)throw std::runtime_error("DirectML package is missing required x64 runtime DLLs");
        if(downloads.cancelled_.load()){downloads.publish(ModelDownloadState::Cancelled);return;}
        writeManifest(marker,spec.sha256,files);std::filesystem::remove(archive);
    }
    std::ofstream sources(destination/L"SOURCES.txt");
    sources<<"Microsoft ONNX Runtime DirectML 1.24.4 (MIT)\nhttps://www.nuget.org/packages/Microsoft.ML.OnnxRuntime.DirectML/1.24.4\n"
           <<"Microsoft.AI.DirectML 1.15.4\nhttps://www.nuget.org/packages/Microsoft.AI.DirectML/1.15.4\n"
           <<"Original license and notice files are preserved under licenses/.\n";
    sources.close();
    writeManifest(destination/L"complete.manifest","ParallaxRT-DML-1.24.4-1.15.4",{dmlNames.begin(),dmlNames.end()});
    downloads.publish(ModelDownloadState::Ready,parallaxrt::uiText(L"DirectML 已安装；请重启软件和播放器 / Restart the application and player to enable DirectML", L"DirectML installed. Restart the application and player to enable it."));
}

std::filesystem::path CudaRuntime::directory() {
    return ModelManager::cacheDirectory().parent_path() / L"runtime" / L"cuda12.8-ort1.24.4-cudnn9.27";
}
std::filesystem::path CudaRuntime::bundledDirectory() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                      reinterpret_cast<LPCWSTR>(&runtimeMutex), &module);
    wchar_t path[32768]{};
    if (!GetModuleFileNameW(module, path, 32768)) throw std::runtime_error("Cannot locate filter runtime");
    return std::filesystem::path(path).parent_path();
}
bool CudaRuntime::ready() {
    if (DirectMLRuntime::loadedBackend()==2 || !DirectMLRuntime::hasNvidiaAdapter() || !installed()) return false;
    std::lock_guard<std::mutex> lock(runtimeMutex);
    return !disabled;
}
bool CudaRuntime::installed() {
    std::lock_guard<std::mutex> lock(runtimeMutex);
    const auto now = GetTickCount64();
    if (lastReadyCheck && now - lastReadyCheck < 5000) return cachedReady;
    lastReadyCheck = now;
    try { cachedReady = checkManifest(directory() / L"complete.manifest", "ParallaxRT-CUDA-1", true); return cachedReady; }
    catch (...) { cachedReady = false; return false; }
}
std::string CudaRuntime::error() { std::lock_guard<std::mutex> lock(runtimeMutex); return lastError; }
void CudaRuntime::disable(const std::string& reason) {
    std::lock_guard<std::mutex> lock(runtimeMutex); disabled = true; lastError = reason;
}
void CudaRuntime::install(ModelManager& downloads) {
    const auto destination = directory();
    std::filesystem::create_directories(destination);
    std::filesystem::create_directories(ModelManager::cacheDirectory());
    const auto lockPath = destination / L"install.lock";
    HANDLE lock = CreateFileW(lockPath.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock == INVALID_HANDLE_VALUE) throw std::runtime_error("Another player is installing CUDA; retry later");
    struct LockOwner { HANDLE handle; ~LockOwner() { CloseHandle(handle); } } owner{lock};
    ULARGE_INTEGER freeBytes{};
    if (!GetDiskFreeSpaceExW(destination.c_str(), &freeBytes, nullptr, nullptr) || freeBytes.QuadPart < 4ULL * 1024 * 1024 * 1024)
        throw std::runtime_error("CUDA setup needs at least 4 GB of free disk space");
    for (int asset = 3; asset <= 8; ++asset) {
        if (downloads.cancelled_.load()) { downloads.publish(ModelDownloadState::Cancelled); return; }
        const auto& spec = ModelManager::spec(asset);
        const auto component = destination / (L"component-" + std::to_wstring(asset) + L".manifest");
        if (checkManifest(component, spec.sha256, false)) continue;
        {
            std::lock_guard<std::mutex> guard(downloads.mutex_);
            downloads.status_.received = 0; downloads.status_.total = spec.bytes;
            downloads.status_.assetName = spec.name;
        }
        if (!downloads.download(asset, false)) {
            downloads.publish(downloads.cancelled_.load() ? ModelDownloadState::Cancelled : ModelDownloadState::Failed,
                              downloads.status().detail);
            return;
        }
        downloads.publish(ModelDownloadState::Verifying, L"Extracting runtime DLLs");
        const auto archive = ModelManager::cacheDirectory() / (std::wstring(spec.filename) + L".part");
        const auto extracted = extractRuntime(archive, destination, downloads.cancelled_);
        writeManifest(component, spec.sha256, extracted);
        if(asset!=8)std::filesystem::remove(archive); // Reused by the optional TensorRT provider installer.
    }
    writeManifest(destination / L"complete.manifest", "ParallaxRT-CUDA-1", {runtimeNames.begin(), runtimeNames.end()});
    {
        std::lock_guard<std::mutex> guard(runtimeMutex); disabled = false; lastError.clear(); lastReadyCheck = 0;
    }
    downloads.publish(ModelDownloadState::Ready);
}
void* CudaRuntime::loadOrt() {
    // Always load ORT from the writable versioned cache. Its CUDA provider loader
    // expects provider DLLs next to onnxruntime.dll, including after an in-session download.
    static std::once_flag initialized;
    static HMODULE ort = nullptr;
    std::call_once(initialized, [] {
        const auto destination = directory(); std::filesystem::create_directories(destination);
        for (const auto* name : {L"onnxruntime.dll", L"onnxruntime_providers_shared.dll"}) {
            const auto source = bundledDirectory() / name, target = destination / name;
            if (!std::filesystem::exists(source) && wcscmp(name, L"onnxruntime_providers_shared.dll") == 0) continue;
            if (!std::filesystem::exists(target)) {
                auto temporary = target; temporary += L".base.tmp";
                std::filesystem::copy_file(source, temporary, std::filesystem::copy_options::overwrite_existing);
                if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH) && !std::filesystem::exists(target))
                    throw std::runtime_error("Cannot prepare base ONNX runtime");
            }
        }
        AddDllDirectory(destination.c_str());
        ort = LoadLibraryExW((destination / L"onnxruntime.dll").c_str(), nullptr,
                             LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!ort) throw std::runtime_error("Cannot load base ONNX runtime");
    });
    DirectMLRuntime::pinBackend(1);
    return reinterpret_cast<void*>(GetProcAddress(ort, "OrtGetApiBase"));
}
void CudaRuntime::prepareGpu() {
    if (!ready()) throw std::runtime_error("CUDA runtime is not verified or available");
    static std::once_flag initialized;
    std::call_once(initialized, [] {
        const auto cache = directory();
        AddDllDirectory(cache.c_str());
        // cuDNN dynamically loads sublibraries using legacy LoadLibrary calls.
        // Preload pinned absolute paths instead of changing the player's global search policy.
        for (const auto& name : runtimeNames) {
            if (name.find("onnxruntime") == 0) continue;
            const std::wstring wideName(name.begin(), name.end());
            if (auto existing = GetModuleHandleW(wideName.c_str())) {
                wchar_t loadedPath[32768]{};
                if (!GetModuleFileNameW(existing, loadedPath, 32768) ||
                    !std::filesystem::equivalent(loadedPath, cache / name))
                    throw std::runtime_error("Another plugin loaded a different " + name + "; restart the player or use CPU");
            }
            if (!LoadLibraryExW((cache / name).c_str(), nullptr,
                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))
                throw std::runtime_error("Cannot load CUDA runtime " + name + " (Windows error " +
                    std::to_string(GetLastError()) + ")");
        }
    });
}
bool CudaRuntime::render(const cv::Mat& frame, const cv::Mat& depth, const DibrParameters& parameters,
                         OutputMode mode, cv::Mat& output) {
    if (!ready()) return false;
    try { prepareGpu(); }
    catch (const std::exception& ex) { disable(ex.what()); return false; }
    RenderFunction function = nullptr;
    {
        std::lock_guard<std::mutex> guard(runtimeMutex);
        if (!renderer) {
            AddDllDirectory(directory().c_str());
            renderer = LoadLibraryExW((bundledDirectory() / L"ParallaxRTCuda.dll").c_str(), nullptr,
                                      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (renderer) {
                renderFunction = reinterpret_cast<RenderFunction>(GetProcAddress(renderer, "ParallaxRenderCudaOnDevice"));
                resetFunction = reinterpret_cast<ResetFunction>(GetProcAddress(renderer, "ParallaxResetCuda"));
            }
        }
        function = renderFunction;
    }
    if (!function || !function(&frame, &depth, &parameters, static_cast<int>(mode), &output, TensorRTRuntime::deviceId())) {
        disable("CUDA renderer unavailable; CPU fallback is active"); return false;
    }
    return true;
}
void CudaRuntime::resetRenderer() {
    std::lock_guard<std::mutex> guard(runtimeMutex); if (resetFunction) resetFunction();
}
} // namespace parallaxrt
