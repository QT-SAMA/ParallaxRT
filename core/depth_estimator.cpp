#include "core/localization.h"
#include "core/depth_estimator.h"
#include "core/depth_input_geometry.h"

#include <algorithm>
#include <cmath>
#include <array>
#include <stdexcept>
#include <string>
#include <vector>
#include <mutex>
#include <fstream>

#include <onnxruntime_cxx_api.h>
#include <opencv2/imgproc.hpp>

#include "diagnostics/diagnostics.h"

namespace parallaxrt {
namespace {

std::mutex ortErrorMutex;
std::string ortErrors;
void ORT_API_CALL recordOrtLog(void*,OrtLoggingLevel severity,const char* category,
    const char*,const char*,const char* message) noexcept {
    try{
        if(!message)return;
        const std::string text=std::string(category?category:"ORT")+": "+message;
        if(severity>=ORT_LOGGING_LEVEL_WARNING||TensorRTRuntime::workerProcess())diagnostics::log("onnxruntime",text);
        if(severity>=ORT_LOGGING_LEVEL_ERROR){
            std::lock_guard<std::mutex> lock(ortErrorMutex);
            if(ortErrors.size()<12288){if(!ortErrors.empty())ortErrors+='\n';ortErrors+=text.substr(0,4096);}
        }
    }catch(...){}
}
void clearOrtErrors(){std::lock_guard<std::mutex> lock(ortErrorMutex);ortErrors.clear();}
std::string ortFailure(const std::string& message){
    std::lock_guard<std::mutex> lock(ortErrorMutex);
    return message+(ortErrors.empty()?std::string{}:"\nTensorRT / ONNX Runtime details:\n"+ortErrors)+"\nDiagnostics directory: "+diagnostics::directory().u8string();
}

Ort::SessionOptions makeSessionOptions(const ExecutionProvider provider, const std::filesystem::path& cache = {},
    Ort::Env* env=nullptr,const std::filesystem::path& model={},int inputSize=518, cv::Size fixedShape={}) {
    Ort::SessionOptions options;
    options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    if (provider == ExecutionProvider::DirectML) {
#ifdef PARALLAXRT_ENABLE_DIRECTML
        // DirectML requires sequential graph execution and disabled memory-pattern reuse.
        options.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        options.DisableMemPattern();
        if(fixedShape.width>0&&fixedShape.height>0){
            Ort::ThrowOnError(Ort::GetApi().AddFreeDimensionOverrideByName(options,"height",fixedShape.height));
            Ort::ThrowOnError(Ort::GetApi().AddFreeDimensionOverrideByName(options,"width",fixedShape.width));
        }        // Opt-in tracing only: profiling every playback frame has measurable cost.
        wchar_t profilePrefix[32768]{};
        if(GetEnvironmentVariableW(L"PARALLAXRT_DML_PROFILE",profilePrefix,32768)>0)
            options.EnableProfiling(profilePrefix);

        if(DirectMLRuntime::loadedBackend()!=2)throw std::runtime_error("Restart the application/player to select the DirectML runtime");
        // Resolve the official DML export from the verified runtime; no DML SDK or
        // import DLL is required on users' machines before they install the package.
        using AppendDml=OrtStatus*(ORT_API_CALL*)(OrtSessionOptions*,int);
        auto append=reinterpret_cast<AppendDml>(DirectMLRuntime::appendProvider());
        if(!append)throw std::runtime_error("DirectML provider export is missing");
        const int device=DirectMLRuntime::deviceId();
        if(device<0)throw std::runtime_error("No DirectX 12 hardware adapter is available");
        Ort::ThrowOnError(append(options,device));
#else
        throw std::runtime_error(
            parallaxrt::uiText("此构建未启用 DirectML；请使用 DirectML 版 ONNX Runtime 重新配置，或传入 --provider cpu。", "DirectML is disabled in this build. Enable DirectML or use --provider cpu."));
#endif
    }
    if(provider==ExecutionProvider::TensorRT){
#ifdef PARALLAXRT_ENABLE_CUDA
        TensorRTRuntime::prepare();
        Ort::SessionOptions inspectOptions;inspectOptions.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_DISABLE_ALL);
        Ort::Session metadata(*env,model.c_str(),inspectOptions);
        const auto shape=metadata.GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
        if(shape.size()!=4)throw std::runtime_error("TensorRT requires a four-dimensional depth input");
        Ort::AllocatorWithDefaultOptions allocator;auto name=metadata.GetInputNameAllocated(0,allocator);
        const bool dynamicSpatial=shape[2]<0||shape[3]<0;
        const std::string prefix=std::string(name.get())+":1x3x";
        int optimalSize=inputSize;
        // Preserve the profile that created the selected cache; the runtime
        // input size can still vary within its dynamic min/max dimensions.
        const auto folder=cache.filename().string();const auto separator=folder.rfind('-');
        if(separator!=std::string::npos) {
            const auto tier=folder.substr(separator+1);
            if(tier=="308"||tier=="392"||tier=="518")optimalSize=std::stoi(tier);
        }
        std::string profile=prefix+std::to_string(optimalSize)+"x"+std::to_string(optimalSize);
        if(!dynamicSpatial){profile=std::string(name.get())+":1";for(size_t i=1;i<4;++i)profile+="x"+std::to_string(shape[i]>0?shape[i]:1);}
        const std::string minProfile=dynamicSpatial?prefix+"84x84":profile;
        const std::string maxProfile=dynamicSpatial?prefix+"518x518":profile;
        wchar_t shortPath[32768]{};
        const auto cachePath=GetShortPathNameW(cache.c_str(),shortPath,32768)?std::filesystem::path(shortPath):cache;
        const std::string path=cachePath.u8string(),device=std::to_string(TensorRTRuntime::deviceId());
        OrtTensorRTProviderOptionsV2* raw=nullptr;const auto& api=Ort::GetApi();Ort::ThrowOnError(api.CreateTensorRTProviderOptions(&raw));
        std::unique_ptr<OrtTensorRTProviderOptionsV2,decltype(api.ReleaseTensorRTProviderOptions)> trt(raw,api.ReleaseTensorRTProviderOptions);
        const char* keys[]={"device_id","trt_fp16_enable","trt_engine_cache_enable","trt_engine_cache_path","trt_timing_cache_enable","trt_timing_cache_path","trt_max_workspace_size","trt_layer_norm_fp32_fallback","trt_detailed_build_log","trt_profile_min_shapes","trt_profile_opt_shapes","trt_profile_max_shapes","trt_builder_optimization_level"};
        const char* values[]={device.c_str(),"1","1",path.c_str(),"1",path.c_str(),"1073741824","1",TensorRTRuntime::workerProcess()?"1":"0",minProfile.c_str(),profile.c_str(),maxProfile.c_str(),"3"};
        Ort::ThrowOnError(api.UpdateTensorRTProviderOptions(raw,keys,values,std::size(keys)));
        Ort::ThrowOnError(api.SessionOptionsAppendExecutionProvider_TensorRT_V2(options,raw));
#else
        throw std::runtime_error("TensorRT requires a CUDA-enabled build");
#endif
    }
    if (provider == ExecutionProvider::Cuda || provider == ExecutionProvider::TensorRT) {
#ifdef PARALLAXRT_ENABLE_CUDA
        CudaRuntime::prepareGpu();
        OrtCUDAProviderOptions cudaOptions{};
        cudaOptions.device_id = TensorRTRuntime::deviceId();
        options.AppendExecutionProvider_CUDA(cudaOptions);
#else
        throw std::runtime_error(
            parallaxrt::uiText("此构建未启用 CUDA；请安装 CUDA 版 ONNX Runtime 与 CUDA Toolkit 后重新配置 PARALLAXRT_ENABLE_CUDA。 ", "CUDA is disabled in this build. Install the CUDA runtime and toolkit, then enable PARALLAXRT_ENABLE_CUDA."));
#endif
    }
    return options;
}

} // namespace

struct DepthEstimator::Impl {
    std::filesystem::path modelFile;
    Ort::Env env{TensorRTRuntime::workerProcess()?ORT_LOGGING_LEVEL_INFO:ORT_LOGGING_LEVEL_WARNING,"ParallaxRT",recordOrtLog,nullptr};
    Ort::Session session;
    std::unique_ptr<DepthEstimator> detailEstimator;
    std::unique_ptr<Ort::Session> specialized;
    cv::Size specializedShape, rejectedShape;
    Ort::MemoryInfo memoryInfo{Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault)};
    std::string inputName;
    std::string outputName;
    int inputWidth = 518;
    int inputHeight = 518;
    bool inverseDepth=false,byteNhwc=false,dynamicSpatial=false;
    std::atomic_int inputLongEdge{518};
    cv::Mat resizedRgb;
    cv::Rect content;
    ExecutionProvider provider;
    std::mutex inferenceMutex;
    cv::Mat resizedBgr;
    std::array<cv::Mat, 3> bgrChannels;
    std::vector<float> inputBuffer;

    Impl(const std::filesystem::path& modelPath,
         const ExecutionProvider selectedProvider,
         const int dynamicInputSize, const std::filesystem::path& cache = {})
        : modelFile(modelPath), session(env, modelPath.c_str(), makeSessionOptions(selectedProvider,cache,&env,modelPath,dynamicInputSize)),
          provider(selectedProvider) {
        inverseDepth=modelPath.filename().wstring().find(L"DA3")!=std::wstring::npos;
        if (dynamicInputSize <= 0) {
            throw std::invalid_argument(parallaxrt::uiText("动态输入边长必须大于 0。", "Dynamic input size must be greater than zero."));
        }
        if (session.GetInputCount() < 1 || session.GetOutputCount() < 1) {
            throw std::runtime_error(parallaxrt::uiText("ONNX 模型必须至少包含一个输入和一个输出。", "The ONNX model must have at least one input and one output."));
        }

        Ort::AllocatorWithDefaultOptions allocator;
        auto inputNameAllocated = session.GetInputNameAllocated(0, allocator);
        auto outputNameAllocated = session.GetOutputNameAllocated(0, allocator);
        inputName = inputNameAllocated.get();
        outputName = outputNameAllocated.get();

        const auto inputInfo = session.GetInputTypeInfo(0).GetTensorTypeAndShapeInfo();
        const auto inputShape = inputInfo.GetShape();
        if (inputShape.size() != 4) {
            throw std::runtime_error(parallaxrt::uiText("模型输入需要是 [N,C,H,W] 四维张量。", "Model input must be a four-dimensional [N,C,H,W] tensor."));
        }
        byteNhwc=inputInfo.GetElementType()==ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8&&inputShape[3]==3;
        if (!byteNhwc && inputShape[1] > 0 && inputShape[1] != 3) {
            throw std::runtime_error(parallaxrt::uiText("模型输入通道数不是 3，当前只支持 RGB 深度模型。", "Model input must have three channels. Only RGB depth models are supported."));
        }
        inputHeight = inputShape[byteNhwc?1:2] > 0 ? static_cast<int>(inputShape[byteNhwc?1:2]) : (dynamicInputSize==308?168:dynamicInputSize==392?224:dynamicInputSize);
        inputWidth = inputShape[byteNhwc?2:3] > 0 ? static_cast<int>(inputShape[byteNhwc?2:3]) : dynamicInputSize;
        inputLongEdge=dynamicInputSize;
        dynamicSpatial=!byteNhwc&&(inputShape[2]<0||inputShape[3]<0);
        if(inverseDepth&&!dynamicSpatial)throw std::runtime_error("A legacy fixed-size DA3 graph was selected. Install the dynamic DA3 model.");
        resizedBgr.create(inputHeight, inputWidth, CV_8UC3);
        for (auto& channel : bgrChannels) {
            channel.create(inputHeight, inputWidth, CV_8UC1);
        }
        inputBuffer.resize(3 * static_cast<size_t>(inputWidth) * inputHeight);
    }
};

DepthEstimator::DepthEstimator(const std::filesystem::path& requestedPath,
                               const ExecutionProvider provider,
                               const int requestedInputSize,const std::atomic_bool* cancellation)
    : impl_(nullptr) {
    if(cancellation&&cancellation->load())throw std::runtime_error("Model load cancelled");
    auto modelPath=requestedPath;
    const bool da3=requestedPath.filename().wstring().find(L"DA3")!=std::wstring::npos;
    const int dynamicInputSize=requestedInputSize;
    static std::once_flag apiInitialized;
    std::call_once(apiInitialized, [provider] {
        using GetApiBase = const OrtApiBase* (*)();
        void* entry=nullptr;
        if(provider==ExecutionProvider::DirectML){
            try{entry=DirectMLRuntime::loadOrt();}
            catch(const std::exception& ex){DirectMLRuntime::disable(ex.what());}
        }
        if(!entry)entry=CudaRuntime::loadOrt();
        auto getApiBase = reinterpret_cast<GetApiBase>(entry);
        if (!getApiBase) throw std::runtime_error("Missing ONNX Runtime API");
        const auto* api = getApiBase()->GetApi(ORT_API_VERSION);
        if (!api) throw std::runtime_error("Incompatible ONNX Runtime version");
        Ort::InitApi(api);
    });
    ExecutionProvider selected=provider;
    if(selected==ExecutionProvider::TensorRT){
        std::filesystem::path cache;std::unique_ptr<TensorRTBuildNotice> progress;
        try{
            clearOrtErrors();
            const bool worker=TensorRTRuntime::workerProcess();
            progress=std::make_unique<TensorRTBuildNotice>(!worker&&TensorRTRuntime::building(),!worker,cancellation);
            auto& notice=*progress;
            cache=TensorRTRuntime::engineDirectory(modelPath,da3?518:dynamicInputSize);
            // Suppress repeated failed builds across restarts for this exact configuration.
            // A previous process failure must not permanently block future attempts.
            if(!worker) { std::error_code error; std::filesystem::remove(cache/L"failed.txt",error); }
            bool cached=std::filesystem::exists(cache/L"ready.txt"),hasEngine=false;
            for(const auto& file:std::filesystem::directory_iterator(cache))if(file.path().extension()==L".engine"&&file.is_regular_file()&&file.file_size()>0)hasEngine=true;
            if(!cached||!hasEngine){
                if(!worker){notice.show();notice.stage(1);TensorRTRuntime::compile(modelPath,da3?518:dynamicInputSize,cache,notice);}
            }
            if(cancellation&&cancellation->load())throw std::runtime_error("Model load cancelled");
            impl_=std::make_unique<Impl>(modelPath,selected,dynamicInputSize,cache);
            notice.stage(2);if(worker)std::ofstream(cache/L"stage.txt")<<2;
            const auto depth=infer(cv::Mat(impl_->inputHeight,impl_->inputWidth,CV_8UC3,cv::Scalar(127,127,127)));
            if(depth.empty()||!cv::checkRange(depth))throw std::runtime_error("TensorRT warm-up returned invalid depth");
            hasEngine=false;for(const auto& file:std::filesystem::directory_iterator(cache))if(file.path().extension()==L".engine"&&file.is_regular_file()&&file.file_size()>0)hasEngine=true;
            if(!hasEngine)throw std::runtime_error("TensorRT did not produce an accelerated engine");
            auto temporary=cache/L"ready.tmp";std::ofstream marker(temporary);marker<<"Validated FP16 engine\n";marker.close();
            if(!marker||!MoveFileExW(temporary.c_str(),(cache/L"ready.txt").c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))throw std::runtime_error("Cannot publish TensorRT engine marker");
            std::filesystem::last_write_time(cache,std::filesystem::file_time_type::clock::now());
        }catch(const std::exception& ex){
            impl_.reset();
            if(cancellation&&cancellation->load()){progress.reset();throw;}
            const bool cancelled=progress&&progress->cancelled();
            if(cancelled) TensorRTRuntime::cancelCurrentConfiguration();
            else TensorRTRuntime::disable(ex.what());
            progress.reset();
            if(!cache.empty()){
                std::error_code ec;std::filesystem::remove(cache/L"ready.txt",ec);
                // Preserve the worker's first, detailed error rather than replacing
                // it with the parent's generic failure wrapper on every startup.
                if(!cancelled&&!std::filesystem::exists(cache/L"failed.txt"))std::ofstream(cache/L"failed.txt")<<ortFailure(ex.what());
            }
            selected=CudaRuntime::ready()?ExecutionProvider::Cuda:DirectMLRuntime::ready()?ExecutionProvider::DirectML:ExecutionProvider::Cpu;
            diagnostics::log("inference",std::string("TensorRT preparation failed; falling back: ")+ex.what());
        }
    }
    if(!impl_){
        std::vector<ExecutionProvider> candidates{selected};
        if(selected==ExecutionProvider::TensorRT&&CudaRuntime::ready())candidates.push_back(ExecutionProvider::Cuda);
        if(selected!=ExecutionProvider::Cpu&&selected!=ExecutionProvider::DirectML&&DirectMLRuntime::ready())candidates.push_back(ExecutionProvider::DirectML);
        if(selected!=ExecutionProvider::Cpu)candidates.push_back(ExecutionProvider::Cpu);
        for(auto candidate:candidates){
            try{impl_=std::make_unique<Impl>(modelPath,candidate,dynamicInputSize);break;}
            catch(const std::exception& ex){
                if((cancellation&&cancellation->load())||candidate==ExecutionProvider::Cpu)throw;
                if(candidate==ExecutionProvider::DirectML)DirectMLRuntime::disable(ex.what());
                else if(candidate==ExecutionProvider::Cuda)CudaRuntime::disable(ex.what());
                diagnostics::log("inference",std::string("Backend initialization failed; trying fallback: ")+ex.what());
            }
        }
    }
    diagnostics::log("inference","Model input="+std::to_string(impl_->inputWidth)+"x"+std::to_string(impl_->inputHeight)+" model="+modelPath.u8string());
    diagnostics::log("inference",std::string("Depth backend: ")+providerName()+(impl_->provider==ExecutionProvider::DirectML?"; DXGI device "+std::to_string(DirectMLRuntime::deviceId()):""));
}

DepthEstimator::~DepthEstimator() = default;
DepthEstimator::DepthEstimator(DepthEstimator&&) noexcept = default;
DepthEstimator& DepthEstimator::operator=(DepthEstimator&&) noexcept = default;

const char* DepthEstimator::providerName() const noexcept {
    if (!impl_) {
        return "Unknown";
    }
    switch (impl_->provider) {
        case ExecutionProvider::TensorRT: return "TensorRT";
        case ExecutionProvider::Cuda: return "CUDA";
        case ExecutionProvider::DirectML: return "DirectML";
        case ExecutionProvider::Cpu: return "CPU";
    }
    return "Unknown";
}

bool DepthEstimator::setInputLongEdge(int size){
    if(size<84||size>518)throw std::invalid_argument("Unsupported DA3 inference tier size");
    if(!impl_)return false;
    if(!impl_->dynamicSpatial||impl_->inputLongEdge.load()==size)return false;
    impl_->inputLongEdge.store(size);
    diagnostics::log("inference","Reusing loaded backend session; inference long edge="+std::to_string(size));
    return true;
}
cv::Size DepthEstimator::inputSize() const noexcept{return impl_?cv::Size(impl_->inputWidth,impl_->inputHeight):cv::Size();}

cv::Mat DepthEstimator::inferDetail(const cv::Mat& frame){
    const int longEdge = impl_->inputLongEdge.load();
    if(!impl_->detailEstimator)impl_->detailEstimator=std::make_unique<DepthEstimator>(impl_->modelFile,impl_->provider,longEdge);
    impl_->detailEstimator->setInputLongEdge(longEdge);
    return impl_->detailEstimator->infer(frame);
}

cv::Mat DepthEstimator::infer(const cv::Mat& bgrFrame) {
    if (!impl_) {
        throw std::logic_error(parallaxrt::uiText("深度估计器已被移动，无法继续推理。", "The depth estimator has been moved and cannot run inference."));
    }
    // DML does not allow concurrent Run calls on the same session.
    std::unique_lock<std::mutex> inferenceLock(impl_->inferenceMutex);
    if (bgrFrame.empty() || bgrFrame.type() != CV_8UC3) {
        throw std::invalid_argument(parallaxrt::uiText("输入帧必须是非空的 8 位 BGR 图像。", "The input frame must be a nonempty 8-bit BGR image."));
    }

    if(impl_->dynamicSpatial){
        const int longEdge=impl_->inputLongEdge.load();
        const auto target=impl_->inverseDepth?depthInputGeometry(bgrFrame.size(),longEdge):cv::Size(longEdge,longEdge);
        if(target!=cv::Size(impl_->inputWidth,impl_->inputHeight)){
            impl_->inputWidth=target.width;impl_->inputHeight=target.height;
            impl_->resizedBgr.create(target,CV_8UC3);
            for(auto& channel:impl_->bgrChannels)channel.create(target,CV_8UC1);
            impl_->inputBuffer.resize(3*static_cast<size_t>(target.width)*target.height);
            diagnostics::log("inference","Adaptive DA3 input="+std::to_string(target.width)+"x"+std::to_string(target.height)+" source="+std::to_string(bgrFrame.cols)+"x"+std::to_string(bgrFrame.rows));
        }
    }
    impl_->content=cv::Rect(0,0,impl_->inputWidth,impl_->inputHeight);
    if(impl_->inverseDepth){
        const double scale=std::min(double(impl_->inputWidth)/bgrFrame.cols,double(impl_->inputHeight)/bgrFrame.rows);
        const int w=std::max(1,int(std::round(bgrFrame.cols*scale))),h=std::max(1,int(std::round(bgrFrame.rows*scale)));
        impl_->content=cv::Rect((impl_->inputWidth-w)/2,(impl_->inputHeight-h)/2,w,h);
        impl_->resizedBgr.setTo(cv::Scalar(104,116,124));
        auto roi=impl_->resizedBgr(impl_->content);cv::resize(bgrFrame,roi,roi.size(),0,0,cv::INTER_AREA);
    }else cv::resize(bgrFrame,impl_->resizedBgr,cv::Size(impl_->inputWidth,impl_->inputHeight),0,0,cv::INTER_LINEAR);
    if(!impl_->byteNhwc){
    cv::split(impl_->resizedBgr, impl_->bgrChannels.data());

    constexpr std::array<float, 3> mean{0.485f, 0.456f, 0.406f};
    constexpr std::array<float, 3> stddev{0.229f, 0.224f, 0.225f};
    const size_t planeSize = static_cast<size_t>(impl_->inputWidth) * impl_->inputHeight;
    for (int channel = 0; channel < 3; ++channel) {
        cv::Mat normalizedPlane(impl_->inputHeight, impl_->inputWidth, CV_32FC1,
                                impl_->inputBuffer.data() +
                                    static_cast<size_t>(channel) * planeSize);
        const double scale = 1.0 / (255.0 * stddev[channel]);
        const double offset = -mean[channel] / stddev[channel];
        // OpenCV's vectorized conversion writes directly into the reusable NCHW buffer.
        impl_->bgrChannels[2 - channel].convertTo(
            normalizedPlane, CV_32FC1, scale, offset);
    }

    }
    const std::array<int64_t,4> inputShape=impl_->byteNhwc?std::array<int64_t,4>{1,impl_->inputHeight,impl_->inputWidth,3}:std::array<int64_t,4>{1,3,impl_->inputHeight,impl_->inputWidth};
    Ort::Value inputTensor{nullptr};
    if(impl_->byteNhwc){
        cv::cvtColor(impl_->resizedBgr,impl_->resizedRgb,cv::COLOR_BGR2RGB);
        inputTensor=Ort::Value::CreateTensor<uint8_t>(impl_->memoryInfo,impl_->resizedRgb.ptr<uint8_t>(),impl_->resizedRgb.total()*3,inputShape.data(),inputShape.size());
    }else inputTensor=Ort::Value::CreateTensor<float>(impl_->memoryInfo,impl_->inputBuffer.data(),impl_->inputBuffer.size(),inputShape.data(),inputShape.size());
    const char* inputNames[] = {impl_->inputName.c_str()};
    const char* outputNames[] = {impl_->outputName.c_str()};
    const cv::Size shape(impl_->inputWidth,impl_->inputHeight);
    if(impl_->provider==ExecutionProvider::DirectML&&impl_->dynamicSpatial&&
       !GetEnvironmentVariableW(L"PARALLAXRT_DML_DYNAMIC_ONLY",nullptr,0)&&shape!=impl_->rejectedShape){
        if(!impl_->specialized||impl_->specializedShape!=shape){
            impl_->specialized.reset(); // Bound GPU memory to one specialized shape.
            try{
                impl_->specialized=std::make_unique<Ort::Session>(impl_->env,impl_->modelFile.c_str(),
                    makeSessionOptions(ExecutionProvider::DirectML,{},&impl_->env,impl_->modelFile,impl_->inputLongEdge.load(),shape));
                impl_->specializedShape=shape;
                diagnostics::log("inference","DirectML specialized session="+std::to_string(shape.width)+"x"+std::to_string(shape.height));
            }catch(const std::exception& ex){
                impl_->rejectedShape=shape;
                diagnostics::log("inference",std::string("DirectML specialization failed; using dynamic session: ")+ex.what());
            }
        }
    }
    Ort::Session* active=impl_->specialized&&impl_->specializedShape==shape&&!GetEnvironmentVariableW(L"PARALLAXRT_DML_DYNAMIC_ONLY",nullptr,0)?impl_->specialized.get():&impl_->session;
    std::vector<Ort::Value> outputs;
    try{outputs=active->Run(Ort::RunOptions{nullptr},inputNames,&inputTensor,1,outputNames,1);}
    catch(const Ort::Exception& ex){
        if(active==&impl_->session)throw;
        impl_->specialized.reset();impl_->rejectedShape=shape;
        diagnostics::log("inference",std::string("DirectML specialized Run failed; retrying dynamic session: ")+ex.what());
        outputs=impl_->session.Run(Ort::RunOptions{nullptr},inputNames,&inputTensor,1,outputNames,1);
    }
    if (outputs.empty() || !outputs.front().IsTensor()) {
        throw std::runtime_error(parallaxrt::uiText("ONNX 模型没有返回深度张量。", "The ONNX model did not return a depth tensor."));
    }

    const auto outputInfo = outputs.front().GetTensorTypeAndShapeInfo();
    if (outputInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        throw std::runtime_error(parallaxrt::uiText("当前只支持 FP32 ONNX 深度输出。", "Only FP32 ONNX depth output is supported."));
    }
    const auto outputShape = outputInfo.GetShape();
    if (outputShape.size() < 2 || outputShape.back() <= 0 || outputShape[outputShape.size() - 2] <= 0) {
        throw std::runtime_error(parallaxrt::uiText("无法识别模型输出的深度图宽高。", "Unable to identify output depth dimensions."));
    }
    const int outputHeight = static_cast<int>(outputShape[outputShape.size() - 2]);
    const int outputWidth = static_cast<int>(outputShape.back());
    const size_t expectedValues = static_cast<size_t>(outputHeight) * outputWidth;
    if (outputInfo.GetElementCount() < expectedValues) {
        throw std::runtime_error(parallaxrt::uiText("模型输出张量元素数量与深度图尺寸不匹配。", "Output tensor element count does not match depth dimensions."));
    }

    const float* outputData = outputs.front().GetTensorData<float>();
    cv::Mat result=cv::Mat(outputHeight,outputWidth,CV_32FC1,const_cast<float*>(outputData)).clone();
    if(impl_->inverseDepth){
        auto r=impl_->content;const double sx=double(outputWidth)/impl_->inputWidth,sy=double(outputHeight)/impl_->inputHeight;
        cv::Rect crop(int(std::round(r.x*sx)),int(std::round(r.y*sy)),std::max(1,int(std::round(r.width*sx))),std::max(1,int(std::round(r.height*sy))));
        crop&=cv::Rect(0,0,outputWidth,outputHeight);result=result(crop).clone();
        for(int y=0;y<result.rows;++y)for(int x=0;x<result.cols;++x){float& d=result.at<float>(y,x);d=std::isfinite(d)&&d>1e-6f?1.f/d:0.f;}
    }
    return result;
}

} // namespace parallaxrt
