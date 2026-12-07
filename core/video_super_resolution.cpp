#include "core/video_super_resolution.h"
#include "core/vsr_status.h"
#include "core/cuda_runtime_manager.h"
#include "diagnostics/diagnostics.h"
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_vsr.h>
#include <opencv2/imgproc.hpp>
#include <filesystem>
#include <stdexcept>
#include <chrono>
#include <thread>
#include <atomic>
namespace parallaxrt {
using Microsoft::WRL::ComPtr;
cv::Size videoSuperResolutionTarget(cv::Size source){
 if(source.width<=0||source.height<=0)return source;
 MONITORINFO m{sizeof(m)};POINT origin{};if(!GetMonitorInfoW(MonitorFromPoint(origin,MONITOR_DEFAULTTOPRIMARY),&m))return source;
 double f=std::max(1.,std::min({2.,double(m.rcMonitor.right-m.rcMonitor.left)/source.width,double(m.rcMonitor.bottom-m.rcMonitor.top)/source.height}));
 return {std::max(2,int(source.width*f)/2*2),std::max(2,int(source.height*f)/2*2)};
}
static void ngxCheck(NVSDK_NGX_Result r){if(NVSDK_NGX_FAILED(r))throw std::runtime_error("NGX error="+std::to_string(static_cast<unsigned>(r)));}
static void dxCheck(HRESULT r){if(FAILED(r))throw std::runtime_error("VSR D3D11 error="+std::to_string(static_cast<unsigned>(r)));}
struct VideoSuperResolution::Impl {
 ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> context;
 ComPtr<ID3D11Texture2D> input,output,readback;
 NVSDK_NGX_Parameter* params=nullptr;NVSDK_NGX_Handle* feature=nullptr;
 bool initialized=false;std::atomic<bool> prepared{false},failed{false};std::thread initializer;cv::Size inSize,outSize;unsigned frames=0;
 ~Impl(){if(initializer.joinable())initializer.join();if(feature)NVSDK_NGX_D3D11_ReleaseFeature(feature);if(params)NVSDK_NGX_D3D11_DestroyParameters(params);if(initialized)NVSDK_NGX_D3D11_Shutdown1(device.Get());}
 void init(){
  ComPtr<IDXGIFactory1> factory;dxCheck(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));ComPtr<IDXGIAdapter1> selected;
  for(UINT i=0;;++i){ComPtr<IDXGIAdapter1> a;if(factory->EnumAdapters1(i,&a)==DXGI_ERROR_NOT_FOUND)break;DXGI_ADAPTER_DESC1 d{};a->GetDesc1(&d);if(d.VendorId==0x10de&&!(d.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)){selected=a;break;}}
  if(!selected)throw std::runtime_error("No NVIDIA GPU found");
  D3D_FEATURE_LEVEL level;dxCheck(D3D11CreateDevice(selected.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&device,&level,&context));
  const auto directory=CudaRuntime::bundledDirectory()/L"tools"/L"rtx-video";
  auto cache=std::filesystem::temp_directory_path()/L"ParallaxRT-NGX";std::filesystem::create_directories(cache);
  const auto path=directory.wstring();const wchar_t* paths[]={path.c_str()};NVSDK_NGX_FeatureCommonInfo common{};common.PathListInfo={paths,1};
  ngxCheck(NVSDK_NGX_D3D11_Init(0,cache.c_str(),device.Get(),&common));initialized=true;
  ngxCheck(NVSDK_NGX_D3D11_GetCapabilityParameters(&params));int supported=0;ngxCheck(params->Get(NVSDK_NGX_Parameter_VSR_Available,&supported));
  if(!supported)throw std::runtime_error("RTX Video unavailable on selected GPU/driver");
  NVSDK_NGX_Feature_Create_Params create{};ngxCheck(NGX_D3D11_CREATE_VSR_EXT(context.Get(),&feature,params,&create));
  diagnostics::log("rtx-vsr","RTX Video SDK 1.1 initialized (D3D11)");
 }
 void textures(cv::Size in,cv::Size out){
  if(in==inSize&&out==outSize)return;
  input.Reset();output.Reset();readback.Reset();
  D3D11_TEXTURE2D_DESC d{};d.Width=in.width;d.Height=in.height;d.MipLevels=d.ArraySize=1;d.SampleDesc.Count=1;d.Format=DXGI_FORMAT_B8G8R8A8_UNORM;d.BindFlags=D3D11_BIND_SHADER_RESOURCE;
  dxCheck(device->CreateTexture2D(&d,nullptr,&input));
  d.Width=out.width;d.Height=out.height;d.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET|D3D11_BIND_UNORDERED_ACCESS;dxCheck(device->CreateTexture2D(&d,nullptr,&output));
  d.BindFlags=0;d.Usage=D3D11_USAGE_STAGING;d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;dxCheck(device->CreateTexture2D(&d,nullptr,&readback));inSize=in;outSize=out;
 }
};
VideoSuperResolution::VideoSuperResolution()=default;
VideoSuperResolution::~VideoSuperResolution()=default;
bool VideoSuperResolution::ready()const{return enabled_&&impl_&&impl_->prepared.load()&&!impl_->failed.load();}
cv::Mat VideoSuperResolution::enhance(const cv::Mat& bgr,int tier,cv::Size target){
 if(tier<=0){enabled_=false;publishVsrStatus(0);return bgr;} enabled_=true;
 if(bgr.empty()||bgr.type()!=CV_8UC3)return bgr;
 if(!impl_){
  impl_=std::make_unique<Impl>();auto* state=impl_.get();publishVsrStatus(1);
  state->initializer=std::thread([state]{try{state->init();state->prepared=true;}catch(const std::exception& ex){state->failed=true;diagnostics::log("rtx-vsr",std::string("Initialization failed; passthrough: ")+ex.what());}});
 }
 if(impl_->failed){publishVsrStatus(3);return bgr;}
 if(!impl_->prepared.load()){publishVsrStatus(1);return bgr;}
 try{
  auto begin=std::chrono::steady_clock::now();impl_->textures(bgr.size(),target);
  cv::Mat bgra;cv::cvtColor(bgr,bgra,cv::COLOR_BGR2BGRA);impl_->context->UpdateSubresource(impl_->input.Get(),0,nullptr,bgra.data,static_cast<UINT>(bgra.step),0);
  NVSDK_NGX_D3D11_VSR_Eval_Params eval{};eval.pInput=impl_->input.Get();eval.pOutput=impl_->output.Get();eval.InputSubrectSize={static_cast<unsigned>(bgr.cols),static_cast<unsigned>(bgr.rows)};eval.OutputSubrectSize={static_cast<unsigned>(target.width),static_cast<unsigned>(target.height)};eval.QualityLevel=tier==1?NVSDK_NGX_VSR_Quality_Low:NVSDK_NGX_VSR_Quality_High;
  ngxCheck(NGX_D3D11_EVALUATE_VSR_EXT(impl_->context.Get(),impl_->feature,impl_->params,&eval));
  impl_->context->CopyResource(impl_->readback.Get(),impl_->output.Get());D3D11_MAPPED_SUBRESOURCE map{};dxCheck(impl_->context->Map(impl_->readback.Get(),0,D3D11_MAP_READ,0,&map));
  cv::Mat result;try{cv::cvtColor(cv::Mat(target,CV_8UC4,map.pData,map.RowPitch),result,cv::COLOR_BGRA2BGR);}catch(...){impl_->context->Unmap(impl_->readback.Get(),0);throw;}impl_->context->Unmap(impl_->readback.Get(),0);
  if(impl_->frames++%120==0)diagnostics::log("rtx-vsr","Enhanced "+std::to_string(bgr.cols)+"x"+std::to_string(bgr.rows)+" -> "+std::to_string(target.width)+"x"+std::to_string(target.height)+" ms="+std::to_string(std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count()));
  publishVsrStatus(2);return result;
 }catch(const std::exception& ex){impl_->failed=true;publishVsrStatus(3);diagnostics::log("rtx-vsr",std::string("Disabled; using original RGB: ")+ex.what());return bgr;}
}
}
