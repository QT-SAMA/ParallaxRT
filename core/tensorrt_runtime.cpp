#include "core/filter_config.h"
#include "core/tensorrt_runtime.h"
#include "core/cuda_runtime_manager.h"
#include "core/directml_runtime.h"
#include "core/model_manager.h"
#include "core/localization.h"
#include "diagnostics/diagnostics.h"
#include <windows.h>
#include <commctrl.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace parallaxrt {
namespace {
constexpr wchar_t buildMutexName[]=L"Local\\ParallaxRT.TensorRT.EngineBuild.v1";
std::atomic_bool disabled{false};
std::atomic_int cancelledModel{-1}, cancelledTier{-1};
std::mutex errorMutex;
std::string lastError;
struct Device {
    bool supported=false;int ordinal=0,sm=0;std::string key;
    Device(){
        HMODULE driver=LoadLibraryExW(L"nvcuda.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);if(!driver)return;
        using Init=int(WINAPI*)(unsigned);using GetInt=int(WINAPI*)(int*);
        using GetDevice=int(WINAPI*)(int*,int);using Name=int(WINAPI*)(char*,int,int);
        using Capability=int(WINAPI*)(int*,int*,int);using Uuid=int(WINAPI*)(void*,int);using Memory=int(WINAPI*)(size_t*,int);
        const auto init=reinterpret_cast<Init>(GetProcAddress(driver,"cuInit"));
        const auto count=reinterpret_cast<GetInt>(GetProcAddress(driver,"cuDeviceGetCount"));
        const auto version=reinterpret_cast<GetInt>(GetProcAddress(driver,"cuDriverGetVersion"));
        const auto get=reinterpret_cast<GetDevice>(GetProcAddress(driver,"cuDeviceGet"));
        const auto name=reinterpret_cast<Name>(GetProcAddress(driver,"cuDeviceGetName"));
        const auto capability=reinterpret_cast<Capability>(GetProcAddress(driver,"cuDeviceComputeCapability"));
        const auto uuid=reinterpret_cast<Uuid>(GetProcAddress(driver,"cuDeviceGetUuid"));
        const auto memory=reinterpret_cast<Memory>(GetProcAddress(driver,"cuDeviceTotalMem_v2"));
        int devices=0,driverVersion=0;size_t bestMemory=0;
        if(init&&count&&get&&name&&capability&&version&&init(0)==0&&count(&devices)==0&&version(&driverVersion)==0){
            for(int index=0;index<devices;++index){
                int gpu=0,major=0,minor=0;char label[256]{};size_t bytes=0;std::array<unsigned char,16> id{};
                if(get(&gpu,index)!=0||name(label,static_cast<int>(sizeof(label)),gpu)!=0||capability(&major,&minor,gpu)!=0)continue;
                const bool eligible=major*10+minor>=75&&driverVersion>=12090;
                if(memory)memory(&bytes,gpu);
                if(index!=0&&(!eligible||(supported&&bytes<=bestMemory)))continue;
                supported=eligible;ordinal=index;sm=major*10+minor;bestMemory=bytes;
                std::ostringstream text;text<<major<<minor<<'-'<<driverVersion<<'-';
                if(uuid&&uuid(id.data(),gpu)==0)for(auto b:id)text<<std::hex<<std::setw(2)<<std::setfill('0')<<int(b);else text<<label;
                key=text.str();for(auto& ch:key)if(!std::isalnum(static_cast<unsigned char>(ch))&&ch!='-')ch='_';
            }
        }
        FreeLibrary(driver);
    }
};
const Device& device(){static const Device value;return value;}
std::string sha256(const std::filesystem::path& file){
    BCRYPT_ALG_HANDLE algorithm=nullptr;BCRYPT_HASH_HANDLE hash=nullptr;
    if(BCryptOpenAlgorithmProvider(&algorithm,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0)throw std::runtime_error("Cannot initialize model fingerprint");
    struct Cleanup{BCRYPT_ALG_HANDLE a;BCRYPT_HASH_HANDLE& h;~Cleanup(){if(h)BCryptDestroyHash(h);BCryptCloseAlgorithmProvider(a,0);}}cleanup{algorithm,hash};
    if(BCryptCreateHash(algorithm,&hash,nullptr,0,nullptr,0,0)<0)throw std::runtime_error("Cannot create model fingerprint");
    std::ifstream input(file,std::ios::binary);if(!input)throw std::runtime_error("Cannot read depth model");
    std::vector<unsigned char> bytes(1024*1024);
    while(input){input.read(reinterpret_cast<char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()));if(input.gcount()&&BCryptHashData(hash,bytes.data(),static_cast<ULONG>(input.gcount()),0)<0)throw std::runtime_error("Cannot hash depth model");}
    std::array<unsigned char,32> digest{};
    if(input.bad()||BCryptFinishHash(hash,digest.data(),static_cast<ULONG>(digest.size()),0)<0)throw std::runtime_error("Cannot finish model fingerprint");
    std::ostringstream text;for(auto b:digest)text<<std::hex<<std::setw(2)<<std::setfill('0')<<int(b);return text.str();
}
}
bool TensorRTRuntime::supported() noexcept {try{return device().supported;}catch(...){return false;}}
int TensorRTRuntime::deviceId() noexcept {try{return device().ordinal;}catch(...){return 0;}}
std::string TensorRTRuntime::deviceKey(){return device().key;}
std::filesystem::path TensorRTRuntime::directory(){return CudaRuntime::directory();}
void TensorRTRuntime::cancelCurrentConfiguration() noexcept {
    const auto cfg=FilterConfigManager::instance().getConfig();
    cancelledModel=cfg.modelSelection;cancelledTier=cfg.inferenceResolution;
}
bool TensorRTRuntime::ready() noexcept {
    const auto cfg=FilterConfigManager::instance().getConfig();
    if(cancelledModel==cfg.modelSelection && cancelledTier==cfg.inferenceResolution) return false;
    cancelledModel=-1;cancelledTier=-1;
#ifdef PARALLAXRT_ENABLE_CUDA
    try{return !disabled.load()&&supported()&&CudaRuntime::ready()&&installed();}catch(...){return false;}
#else
    return false;
#endif
}
void TensorRTRuntime::disable(const std::string& reason) noexcept {disabled=true;try{std::lock_guard<std::mutex> lock(errorMutex);lastError=reason;diagnostics::log("tensorrt",reason);}catch(...) {}}
std::string TensorRTRuntime::error(){std::lock_guard<std::mutex> lock(errorMutex);return lastError;}
void TensorRTRuntime::prepare(){
    if(!ready())throw std::runtime_error("TensorRT is unavailable; using another inference backend");
    CudaRuntime::prepareGpu();
    static std::once_flag once;
    std::call_once(once,[]{
        std::vector<std::wstring> libraries={L"nvinfer_10.dll",L"nvinfer_plugin_10.dll",L"nvonnxparser_10.dll",L"nvinfer_builder_resource_ptx_10.dll"};
        const auto architecture=L"nvinfer_builder_resource_sm"+std::to_wstring(device().sm)+L"_10.dll";
        if(std::filesystem::is_regular_file(directory()/architecture))libraries.push_back(architecture);
        else diagnostics::log("tensorrt","No exact SM resource file; preloading PTX builder resources");
        // TensorRT loads its builder resources lazily. AddDllDirectory alone does
        // not cover legacy LoadLibrary calls inside a third-party player. Pin
        // the verified absolute resource paths without changing the host's PATH.
        for(const auto& name:libraries){
            const std::string label(name.begin(),name.end());
            if(HMODULE prior=GetModuleHandleW(name.c_str())){wchar_t path[32768]{};if(!GetModuleFileNameW(prior,path,32768)||!std::filesystem::equivalent(path,directory()/name))throw std::runtime_error("Another TensorRT version is already loaded: "+label+". Restart the player.");}
            if(!LoadLibraryExW((directory()/name).c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))throw std::runtime_error("Cannot load TensorRT library "+label+" (Windows error "+std::to_string(GetLastError())+")");
            diagnostics::log("tensorrt","Preloaded "+label);
        }
        diagnostics::log("tensorrt","Builder resources ready; CUDA device="+std::to_string(deviceId())+" SM="+std::to_string(device().sm));
    });
}
std::filesystem::path TensorRTRuntime::cacheRoot(){
    PWSTR folder=nullptr;if(FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData,0,nullptr,&folder)))throw std::runtime_error("Cannot locate the TensorRT user cache");
    const auto userRoot=std::filesystem::path(folder);CoTaskMemFree(folder);
    return userRoot/L"ParallaxRT"/L"EngineCache";
}
std::filesystem::path TensorRTRuntime::engineDirectory(const std::filesystem::path& model,int inputSize){
    auto root=cacheRoot()/L"v7-ort1244-trt10141";
    std::filesystem::create_directories(root);
    const auto prefix=deviceKey()+"-"+sha256(model).substr(0,24)+"-";
    auto target=root/(prefix+std::to_string(inputSize));
    // All current tier profiles span 84..518. Reuse a validated engine built
    // at another optimal tier rather than treating that tier as a new model.
    auto valid=[](const std::filesystem::path& folder) {
        if(!std::filesystem::exists(folder/L"ready.txt"))return false;
        for(const auto& file:std::filesystem::directory_iterator(folder))
            if(file.path().extension()==L".engine"&&file.is_regular_file()&&file.file_size()>0)return true;
        return false;
    };
    if(!valid(target)) for(int tier:{518,392,308}) {
        const auto candidate=root/(prefix+std::to_string(tier));
        if(std::filesystem::is_directory(candidate)&&valid(candidate)){target=candidate;break;}
    }
    // Engine storage is independent of crash logs. Prune oldest model caches
    // before new builds; a single cache is allowed to finish even above budget.
    struct Entry{std::filesystem::path path;std::filesystem::file_time_type time;uint64_t bytes;};std::vector<Entry> entries;uint64_t total=0;
    for(const auto& entry:std::filesystem::directory_iterator(root))if(entry.is_directory()){
        uint64_t size=0;for(const auto& file:std::filesystem::recursive_directory_iterator(entry.path()))if(file.is_regular_file())size+=file.file_size();
        total+=size;if(entry.path()!=target)entries.push_back({entry.path(),entry.last_write_time(),size});
    }
    std::sort(entries.begin(),entries.end(),[](const Entry& a,const Entry& b){return a.time<b.time;});
    for(const auto& entry:entries){if(total<=5ULL*1024*1024*1024)break;std::error_code ec;std::filesystem::remove_all(entry.path,ec);if(!ec)total-=entry.bytes;}
    std::filesystem::create_directories(target);return target;
}
bool TensorRTRuntime::building() noexcept {
    HANDLE mutex=OpenMutexW(SYNCHRONIZE|MUTEX_MODIFY_STATE,FALSE,buildMutexName);if(!mutex)return false;
    DWORD result=WaitForSingleObject(mutex,0);if(result==WAIT_OBJECT_0||result==WAIT_ABANDONED)ReleaseMutex(mutex);CloseHandle(mutex);return result==WAIT_TIMEOUT;
}
bool TensorRTRuntime::workerProcess() noexcept {wchar_t value[8]{};return GetEnvironmentVariableW(L"PARALLAXRT_TRT_BUILD_WORKER",value,8)&&wcscmp(value,L"1")==0;}
void TensorRTRuntime::compile(const std::filesystem::path& model,int inputSize,const std::filesystem::path& cache,TensorRTBuildNotice& notice){
    const auto executable=CudaRuntime::bundledDirectory()/L"ParallaxRTExport.exe";
    std::wstring command=L"\""+executable.wstring()+L"\" --prepare-tensorrt \""+std::filesystem::absolute(model).wstring()+L"\" "+std::to_wstring(inputSize);
    HANDLE job=CreateJobObjectW(nullptr,nullptr);if(!job)throw std::runtime_error("Cannot create TensorRT build job");
    struct Job{HANDLE value;~Job(){CloseHandle(value);}}jobOwner{job};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};limits.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if(!SetInformationJobObject(job,JobObjectExtendedLimitInformation,&limits,sizeof(limits)))throw std::runtime_error("Cannot configure TensorRT build job");
    STARTUPINFOW startup{sizeof(startup)};startup.dwFlags=STARTF_USESHOWWINDOW;startup.wShowWindow=SW_HIDE;PROCESS_INFORMATION process{};
    std::error_code ec;std::filesystem::remove(cache/L"stage.txt",ec);
    if(!CreateProcessW(executable.c_str(),command.data(),nullptr,nullptr,FALSE,CREATE_SUSPENDED|CREATE_NO_WINDOW,nullptr,executable.parent_path().c_str(),&startup,&process))throw std::runtime_error("Cannot start TensorRT builder. Install the complete application update.");
    struct Process{PROCESS_INFORMATION value;~Process(){CloseHandle(value.hThread);CloseHandle(value.hProcess);}}processOwner{process};
    if(!AssignProcessToJobObject(job,process.hProcess)){TerminateProcess(process.hProcess,1);throw std::runtime_error("Cannot isolate the TensorRT builder");}
    if(ResumeThread(process.hThread)==DWORD(-1))throw std::runtime_error("Cannot resume TensorRT builder");
    const auto started=GetTickCount64();
    while(WaitForSingleObject(process.hProcess,100)==WAIT_TIMEOUT){
        int phase=1;std::ifstream(cache/L"stage.txt")>>phase;notice.stage(phase);
        if(notice.cancelled()||GetTickCount64()-started>30ULL*60*1000){TerminateJobObject(job,1);WaitForSingleObject(process.hProcess,5000);throw std::runtime_error(notice.cancelled()?"TensorRT preparation cancelled":"TensorRT preparation exceeded 30 minutes");}
    }
    DWORD exit=1;if(!GetExitCodeProcess(process.hProcess,&exit)||exit!=0){
        std::ifstream failure(cache/L"failed.txt",std::ios::binary);std::array<char,16384> text{};failure.read(text.data(),static_cast<std::streamsize>(text.size()));std::string reason(text.data(),static_cast<size_t>(failure.gcount()));
        throw std::runtime_error("TensorRT builder failed (exit "+std::to_string(exit)+"): "+reason);
    }
    if(!std::filesystem::exists(cache/L"ready.txt"))throw std::runtime_error("TensorRT builder did not validate an engine");
}
struct TensorRTBuildNotice::Impl {
    std::atomic_int step{-1}; std::atomic_bool cancel{false}; HANDLE mutex = nullptr;
    const std::atomic_bool* externalCancel = nullptr;
    bool published = false;
    static constexpr const wchar_t* key = L"Software\\ParallaxRT\\TensorRTProgress";
    void publish() {
        if (!published) return;
        DWORD pid = GetCurrentProcessId(), phase = DWORD(step.load());
        RegSetKeyValueW(HKEY_CURRENT_USER, key, L"Stage", REG_DWORD, &phase, sizeof(phase));
        RegSetKeyValueW(HKEY_CURRENT_USER, key, L"Pid", REG_DWORD, &pid, sizeof(pid));
    }
    void show() { published=true; publish(); }
    bool cancelled() const {
        DWORD pid = 0, bytes = sizeof(pid);
        RegGetValueW(HKEY_CURRENT_USER, key, L"CancelPid", RRF_RT_REG_DWORD, nullptr, &pid, &bytes);
        return cancel || pid == GetCurrentProcessId() || (externalCancel && externalCancel->load());
    }
    explicit Impl(bool visible, bool serialize, const std::atomic_bool* cancellation) : externalCancel(cancellation) {
        if (!serialize) { if (visible) show(); return; }
        mutex = CreateMutexW(nullptr, FALSE, buildMutexName);
        if (!mutex) throw std::runtime_error("Cannot create TensorRT build lock");
        DWORD result = WAIT_TIMEOUT;
        while (result == WAIT_TIMEOUT && !cancelled()) result = WaitForSingleObject(mutex, 100);
        if (result != WAIT_OBJECT_0 && result != WAIT_ABANDONED) { CloseHandle(mutex); mutex = nullptr; throw std::runtime_error("Cannot acquire TensorRT build lock"); }
        DWORD zero = 0; RegSetKeyValueW(HKEY_CURRENT_USER, key, L"CancelPid", REG_DWORD, &zero, sizeof(zero));
        step = 0; if (visible) show();
    }
    ~Impl() {
        if (published) { DWORD pid = 0, bytes = sizeof(pid); RegGetValueW(HKEY_CURRENT_USER, key, L"Pid", RRF_RT_REG_DWORD, nullptr, &pid, &bytes); if (pid == GetCurrentProcessId()) { pid = 0; RegSetKeyValueW(HKEY_CURRENT_USER, key, L"Pid", REG_DWORD, &pid, sizeof(pid)); RegSetKeyValueW(HKEY_CURRENT_USER, key, L"CancelPid", REG_DWORD, &pid, sizeof(pid)); } }
        if (mutex) { ReleaseMutex(mutex); CloseHandle(mutex); }
    }
};
TensorRTBuildNotice::TensorRTBuildNotice(bool visible,bool serialize,const std::atomic_bool* cancellation):impl_(std::make_unique<Impl>(visible,serialize,cancellation)){}
TensorRTBuildNotice::~TensorRTBuildNotice()=default;
void TensorRTBuildNotice::show(){impl_->show();}
void TensorRTBuildNotice::stage(int value){impl_->step=value;impl_->publish();}
bool TensorRTBuildNotice::cancelled() const{return impl_->cancelled();}
}
