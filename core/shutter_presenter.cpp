#include "core/shutter_presenter.h"
#include "core/shutter_presenter_shader.h"
#include "diagnostics/diagnostics.h"
#include <windows.h>
#include <windowsx.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <chrono>
#include <algorithm>
#include <cstring>
#include <opencv2/imgproc.hpp>
#include "core/optical_present_state.h"
#include "core/filter_config.h"
#include <stdexcept>
using Microsoft::WRL::ComPtr;
namespace parallaxrt {
static void checked(HRESULT hr){if(FAILED(hr))throw std::runtime_error("D3D11 shutter presenter HRESULT="+std::to_string(static_cast<unsigned>(hr)));}
static thread_local HWND wheelOverlay=nullptr;
static std::atomic<unsigned> presenterExitGeneration{0};
static LRESULT CALLBACK overlayWheelHook(int code,WPARAM wp,LPARAM lp){
 if(code==HC_ACTION&&wheelOverlay&&(wp==WM_MOUSEWHEEL||wp==WM_MOUSEHWHEEL)&&IsWindowVisible(wheelOverlay)){
  const auto* data=reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);RECT rect{};GetWindowRect(wheelOverlay,&rect);
  if(PtInRect(&rect,data->pt)&&GetWindowLongPtrW(wheelOverlay,GWLP_USERDATA)){
   WPARAM keys=MAKEWPARAM((GetKeyState(VK_CONTROL)<0?MK_CONTROL:0)|(GetKeyState(VK_SHIFT)<0?MK_SHIFT:0),HIWORD(data->mouseData));
   PostMessageW(wheelOverlay,UINT(wp),keys,MAKELPARAM(data->pt.x,data->pt.y));return 1;
  }
 }
 return CallNextHookEx(nullptr,code,wp,lp);
}
static LRESULT CALLBACK shutterWindow(HWND window,UINT message,WPARAM wp,LPARAM lp){
 if(message>=WM_MOUSEFIRST&&message<=WM_MOUSELAST){
  HWND source=reinterpret_cast<HWND>(GetWindowLongPtrW(window,GWLP_USERDATA));
  if(source&&IsWindow(source)){
   POINT screen{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
   if(message!=WM_MOUSEWHEEL&&message!=WM_MOUSEHWHEEL)ClientToScreen(window,&screen);
   HWND target=reinterpret_cast<HWND>(GetPropW(window,L"DragTarget"));
   if(!target||!IsWindow(target)){target=source;for(int i=0;i<16;++i){POINT local=screen;ScreenToClient(target,&local);HWND child=ChildWindowFromPointEx(target,local,CWP_SKIPINVISIBLE|CWP_SKIPDISABLED);if(!child||child==target)break;target=child;}}
   if(message==WM_LBUTTONDOWN||message==WM_RBUTTONDOWN||message==WM_MBUTTONDOWN){SetPropW(window,L"DragTarget",target);SetCapture(window);SetForegroundWindow(source);}
   if(message==WM_MOUSEMOVE){
    HWND foreground=GetForegroundWindow();if(foreground!=source&&GetAncestor(foreground,GA_ROOT)!=source)SetForegroundWindow(source);
    DWORD_PTR hit=0;SendMessageTimeoutW(target,WM_NCHITTEST,0,MAKELPARAM(screen.x,screen.y),SMTO_ABORTIFHUNG,2,&hit);
    PostMessageW(target,WM_SETCURSOR,reinterpret_cast<WPARAM>(target),MAKELPARAM(HTCLIENT,WM_MOUSEMOVE));
   }
   POINT local=screen;ScreenToClient(target,&local);
   if(message==WM_MOUSEWHEEL||message==WM_MOUSEHWHEEL){
    GUITHREADINFO focusInfo{sizeof(focusInfo)};DWORD threadId=GetWindowThreadProcessId(source,nullptr);
    if(GetGUIThreadInfo(threadId,&focusInfo)&&focusInfo.hwndFocus&&GetAncestor(focusInfo.hwndFocus,GA_ROOT)==source)target=focusInfo.hwndFocus;
   }
   PostMessageW(target,message,wp,(message==WM_MOUSEWHEEL||message==WM_MOUSEHWHEEL)?MAKELPARAM(screen.x,screen.y):MAKELPARAM(local.x,local.y));
   if(message==WM_LBUTTONUP||message==WM_RBUTTONUP||message==WM_MBUTTONUP){RemovePropW(window,L"DragTarget");ReleaseCapture();}
   return 0;
  }
 }
 if(message==WM_MOUSEACTIVATE)return MA_NOACTIVATE;
 if(message==WM_NCHITTEST)return GetWindowLongPtrW(window,GWLP_USERDATA)?HTCLIENT:HTTRANSPARENT;
 if(message==WM_HOTKEY){
  if(wp==1){PostMessageW(window,WM_CLOSE,0,0);return 0;}
  auto cfg=FilterConfigManager::instance().getConfig();
  const int step=wp>=5?1:10;
  cfg.phaseOffsetUs=wp==4?0:std::clamp(cfg.phaseOffsetUs+((wp==3||wp==6)?step:-step),-4000,4000);
  FilterConfigManager::instance().setConfig(cfg);return 0;
 }
 if(message==WM_CLOSE){++presenterExitGeneration;ShowWindow(window,SW_HIDE);PostQuitMessage(0);return 0;}

 return DefWindowProcW(window,message,wp,lp);
}
void ShutterPresenter::submit(const cv::Mat& pair,int mode,int width,int height,int marker){
 if(pair.empty() || dismissed_)return;
 cv::Mat ready; if(pair.channels()==3)cv::cvtColor(pair,ready,cv::COLOR_BGR2BGRA);else ready=pair.clone();
 {std::lock_guard<std::mutex> lock(mutex_);pending_=ready;mode_=mode;width_=width;height_=height;marker_=marker;}
 active_=true;
 if(!running_){if(thread_.joinable())thread_.join();running_=true;thread_=std::thread(&ShutterPresenter::loop,this);}
}
void ShutterPresenter::stop(){running_=false;if(thread_.joinable())thread_.join();dismissed_=false;active_=false;
 std::lock_guard<std::mutex> lock(mutex_);pending_.release();}
void ShutterPresenter::loop(){
 SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_ABOVE_NORMAL);
 HWND window=nullptr;HANDLE latency=nullptr;HHOOK wheelHook=nullptr;
 struct SerialOwner{HANDLE handle=INVALID_HANDLE_VALUE;~SerialOwner(){if(handle!=INVALID_HANDLE_VALUE)CloseHandle(handle);}} serial;
 int sentPhase=INT_MIN,displayPhase=INT_MIN;bool displayUsb=false;std::atomic<bool> serialOk{false};ULONGLONG retryAt=0;
 std::atomic<bool> serialRunning{true};
 std::thread serialThread([&]{while(serialRunning){
   const auto cfg=FilterConfigManager::instance().getConfig();
   if(cfg.mode!=5||fixedEye_>=0){Sleep(50);continue;}
   if(serial.handle==INVALID_HANDLE_VALUE&&GetTickCount64()>=retryAt){
    retryAt=GetTickCount64()+10000;
    const auto port=std::wstring(LR"(\\.\COM)")+std::to_wstring(cfg.syncComPort);
    serial.handle=CreateFileW(port.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,0,nullptr);
    if(serial.handle==INVALID_HANDLE_VALUE)diagnostics::log("shutter-presenter","Open COM"+std::to_string(cfg.syncComPort)+" failed error="+std::to_string(GetLastError()));
    if(serial.handle!=INVALID_HANDLE_VALUE){DCB dcb{};dcb.DCBlength=sizeof(dcb);GetCommState(serial.handle,&dcb);dcb.BaudRate=115200;dcb.ByteSize=8;dcb.Parity=NOPARITY;dcb.StopBits=ONESTOPBIT;
     dcb.fBinary=TRUE;dcb.fParity=FALSE;dcb.fOutxCtsFlow=FALSE;dcb.fOutxDsrFlow=FALSE;
     dcb.fDtrControl=DTR_CONTROL_ENABLE;dcb.fDsrSensitivity=FALSE;dcb.fOutX=FALSE;dcb.fInX=FALSE;
     dcb.fRtsControl=RTS_CONTROL_DISABLE;dcb.fAbortOnError=FALSE;
     COMMTIMEOUTS timeouts{};timeouts.WriteTotalTimeoutConstant=500;
     if(!SetCommState(serial.handle,&dcb)||!SetCommTimeouts(serial.handle,&timeouts)){CloseHandle(serial.handle);serial.handle=INVALID_HANDLE_VALUE;}
     Sleep(250); // Allow native USB CDC line-state changes to settle off the display thread.
     sentPhase=INT_MIN;
     if(serial.handle!=INVALID_HANDLE_VALUE){const unsigned char enable[]={0xAA,0x05};DWORD n=0;
      if(!WriteFile(serial.handle,enable,2,&n,nullptr)||n!=2){diagnostics::log("shutter-presenter","Enable write failed error="+std::to_string(GetLastError())+" bytes="+std::to_string(n));CloseHandle(serial.handle);serial.handle=INVALID_HANDLE_VALUE;}
     }
    }
   }
   if(serial.handle!=INVALID_HANDLE_VALUE&&sentPhase!=cfg.phaseOffsetUs){
    const auto phase=static_cast<unsigned short>(static_cast<short>(cfg.phaseOffsetUs));
    const unsigned char command[]={0xAA,0x03,static_cast<unsigned char>(phase>>8),static_cast<unsigned char>(phase),};DWORD written=0;
    serialOk=WriteFile(serial.handle,command,sizeof(command),&written,nullptr)&&written==sizeof(command);
    const DWORD writeError=serialOk?0:GetLastError();
    if(!serialOk)diagnostics::log("shutter-presenter","Serial write error="+std::to_string(writeError)+" bytes="+std::to_string(written));
    if(serialOk)sentPhase=cfg.phaseOffsetUs;else{CloseHandle(serial.handle);serial.handle=INVALID_HANDLE_VALUE;}
    diagnostics::log("shutter-presenter","Phase COM"+std::to_string(cfg.syncComPort)+" us="+std::to_string(cfg.phaseOffsetUs)+(serialOk?" write OK (no acknowledgment)":" write FAILED"));

   }

 Sleep(50);}});
 struct JoinSerial{std::atomic<bool>& flag;std::thread& thread;~JoinSerial(){flag=false;if(thread.joinable())thread.join();}} joinSerial{serialRunning,serialThread};
 try{
  const HINSTANCE instance=GetModuleHandleW(nullptr);
  WNDCLASSW cls{};cls.lpfnWndProc=shutterWindow;cls.hInstance=instance;cls.lpszClassName=L"ParallaxRT.ShutterPresenter";RegisterClassW(&cls);
  POINT origin{0,0};MONITORINFOEXW monitor{};monitor.cbSize=sizeof(monitor);
  if(!GetMonitorInfoW(outputMonitor_?static_cast<HMONITOR>(outputMonitor_.load()):MonitorFromPoint(origin,MONITOR_DEFAULTTOPRIMARY),&monitor))throw std::runtime_error("Cannot query primary display");
  int screenW=monitor.rcMonitor.right-monitor.rcMonitor.left,screenH=monitor.rcMonitor.bottom-monitor.rcMonitor.top;
  DEVMODEW display{};display.dmSize=sizeof(display);
  if(!EnumDisplaySettingsW(monitor.szDevice,ENUM_CURRENT_SETTINGS,&display) || (fixedEye_<0 && FilterConfigManager::instance().getConfig().mode==5 && (display.dmDisplayFrequency<118 || display.dmDisplayFrequency>122)))
   throw std::runtime_error("Set the primary monitor to 120Hz before starting shutter playback");
  window=CreateWindowExW(WS_EX_TOPMOST|WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,cls.lpszClassName,L"ParallaxRT 120Hz - Esc to close",WS_POPUP,
   monitor.rcMonitor.left,monitor.rcMonitor.top,screenW,screenH,nullptr,nullptr,instance,nullptr);
  if(!window)throw std::runtime_error("Cannot create shutter display window");
  SetWindowLongPtrW(window,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(outputMonitor_?nullptr:follow_.load()));

  const UINT mods=MOD_CONTROL|MOD_ALT|MOD_NOREPEAT;
  if(fixedEye_!=1 && !RegisterHotKey(window,1,mods,VK_F12))throw std::runtime_error("Ctrl+Alt+F12 is occupied; desktop 3D was not started");
  if(fixedEye_<0){
  if(!RegisterHotKey(window,2,mods,VK_LEFT)||!RegisterHotKey(window,3,mods,VK_RIGHT)||
     !RegisterHotKey(window,4,mods,VK_HOME)||!RegisterHotKey(window,5,mods|MOD_SHIFT,VK_LEFT)||
     !RegisterHotKey(window,6,mods|MOD_SHIFT,VK_RIGHT))throw std::runtime_error("Desktop 3D phase hotkeys are occupied");
  }
  if(!SetWindowDisplayAffinity(window,0x11))throw std::runtime_error("Cannot exclude stereo output from desktop capture");
  ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> context;D3D_FEATURE_LEVEL level;
  checked(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&device,&level,&context));
  ComPtr<IDXGIDevice> dxgi;checked(device.As(&dxgi));ComPtr<IDXGIAdapter> adapter;checked(dxgi->GetAdapter(&adapter));
  ComPtr<IDXGIFactory2> factory;checked(adapter->GetParent(IID_PPV_ARGS(&factory)));
  DXGI_SWAP_CHAIN_DESC1 desc{};desc.Width=screenW;desc.Height=screenH;desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count=1;desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;desc.BufferCount=2;
  desc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;desc.Flags=DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
  ComPtr<IDXGISwapChain1> swap;checked(factory->CreateSwapChainForHwnd(device.Get(),window,&desc,nullptr,nullptr,&swap));
  factory->MakeWindowAssociation(window,DXGI_MWA_NO_ALT_ENTER);
  ComPtr<IDXGISwapChain2> swap2;checked(swap.As(&swap2));checked(swap2->SetMaximumFrameLatency(1));latency=swap2->GetFrameLatencyWaitableObject();
  ComPtr<ID3D11Texture2D> back;checked(swap->GetBuffer(0,IID_PPV_ARGS(&back)));
  ComPtr<ID3D11RenderTargetView> target;checked(device->CreateRenderTargetView(back.Get(),nullptr,&target));
  const char* shader=shutterShader;
  ComPtr<ID3DBlob> vsBytes,psBytes,errors;
  checked(D3DCompile(shader,strlen(shader),nullptr,nullptr,nullptr,"vs","vs_5_0",D3DCOMPILE_ENABLE_STRICTNESS,0,&vsBytes,&errors));
  checked(D3DCompile(shader,strlen(shader),nullptr,nullptr,nullptr,"ps","ps_5_0",D3DCOMPILE_ENABLE_STRICTNESS,0,&psBytes,&errors));
  ComPtr<ID3D11VertexShader> vs;ComPtr<ID3D11PixelShader> ps;
  checked(device->CreateVertexShader(vsBytes->GetBufferPointer(),vsBytes->GetBufferSize(),nullptr,&vs));
  checked(device->CreatePixelShader(psBytes->GetBufferPointer(),psBytes->GetBufferSize(),nullptr,&ps));
  D3D11_BUFFER_DESC constants{};constants.ByteWidth=48;constants.Usage=D3D11_USAGE_DEFAULT;constants.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
  ComPtr<ID3D11Buffer> params;checked(device->CreateBuffer(&constants,nullptr,&params));
  D3D11_SAMPLER_DESC samplerDesc{};samplerDesc.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;samplerDesc.AddressU=samplerDesc.AddressV=samplerDesc.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;samplerDesc.MaxLOD=D3D11_FLOAT32_MAX;
  ComPtr<ID3D11SamplerState> sampler;checked(device->CreateSamplerState(&samplerDesc,&sampler));
  D3D11_RASTERIZER_DESC raster{};raster.FillMode=D3D11_FILL_SOLID;raster.CullMode=D3D11_CULL_NONE;raster.DepthClipEnable=TRUE;
  ComPtr<ID3D11RasterizerState> rasterState;checked(device->CreateRasterizerState(&raster,&rasterState));context->RSSetState(rasterState.Get());
  D3D11_VIEWPORT viewport{0,0,float(screenW),float(screenH),0,1};context->RSSetViewports(1,&viewport);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);context->VSSetShader(vs.Get(),nullptr,0);context->PSSetShader(ps.Get(),nullptr,0);
  ID3D11SamplerState* samplers[]={sampler.Get()};context->PSSetSamplers(0,1,samplers);
  ID3D11Buffer* buffers[]={params.Get()};context->PSSetConstantBuffers(0,1,buffers);
  ComPtr<ID3D11Texture2D> texture;ComPtr<ID3D11ShaderResourceView> view;
  cv::Mat latched,bgra;int mode=2,sourceW=1,sourceH=1,marker=48,eye=0;const unsigned char* uploaded=nullptr;
  if(fixedEye_<0)publishOpticalEye(2);
  wheelOverlay=window;wheelHook=SetWindowsHookExW(WH_MOUSE_LL,overlayWheelHook,GetModuleHandleW(nullptr),0);if(!wheelHook)diagnostics::log("window-input","Wheel hook failed error="+std::to_string(GetLastError()));
  diagnostics::log("shutter-presenter","Output ready eye="+std::to_string(fixedEye_.load())+" display="+std::to_string(monitor.rcMonitor.left)+","+std::to_string(monitor.rcMonitor.top)+" size="+std::to_string(screenW)+"x"+std::to_string(screenH));
  ShowWindow(window,SW_SHOWNOACTIVATE);
  diagnostics::log("shutter-presenter","Started flip-model Present(1), frame latency=1, monitor="+std::to_string(display.dmDisplayFrequency)+"Hz; Ctrl+Alt+F12 closes; native cursor and input pass through");
  auto statsStart=std::chrono::steady_clock::now(),previous=statsStart;unsigned count=0;double worst=0;UINT statsPresent=0,statsRefresh=0,missed=0;bool statsAvailable=false;
  const unsigned exitGeneration=presenterExitGeneration.load();bool escapeHeld=(GetAsyncKeyState(VK_ESCAPE)&0x8000)!=0;
  while(running_){
   const bool escapeDown=(GetAsyncKeyState(VK_ESCAPE)&0x8000)!=0;
   if(escapeDown&&!escapeHeld)++presenterExitGeneration;
   escapeHeld=escapeDown;
   if(presenterExitGeneration.load()!=exitGeneration)break;
   MSG message;while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)){if(message.message==WM_QUIT)running_=false;TranslateMessage(&message);DispatchMessageW(&message);}
   if(!running_)break;
   if(auto source=static_cast<HWND>(follow_.load());source && !outputMonitor_){
    if(!IsWindow(source))break;
    if(IsIconic(source)||!IsWindowVisible(source)||GetPropW(window,L"Interaction")){ShowWindow(window,SW_HIDE);Sleep(20);continue;}
    RECT rect{};GetClientRect(source,&rect);POINT point{0,0};ClientToScreen(source,&point);
    const int w=rect.right,h=rect.bottom;if(w<=0||h<=0){Sleep(20);continue;}
    if(w!=screenW||h!=screenH){context->OMSetRenderTargets(0,nullptr,nullptr);target.Reset();back.Reset();checked(swap->ResizeBuffers(0,w,h,DXGI_FORMAT_UNKNOWN,desc.Flags));checked(swap->GetBuffer(0,IID_PPV_ARGS(&back)));checked(device->CreateRenderTargetView(back.Get(),nullptr,&target));screenW=w;screenH=h;viewport.Width=float(w);viewport.Height=float(h);context->RSSetViewports(1,&viewport);}
    HWND foreground=GetAncestor(GetForegroundWindow(),GA_ROOT);
    if(foreground!=source&&foreground!=window){ShowWindow(window,SW_HIDE);Sleep(10);continue;}
    RECT actual{};GetWindowRect(window,&actual);
    if(!IsWindowVisible(window)||actual.left!=point.x||actual.top!=point.y||actual.right-actual.left!=w||actual.bottom-actual.top!=h)
     SetWindowPos(window,HWND_TOPMOST,point.x,point.y,w,h,SWP_NOACTIVATE|SWP_SHOWWINDOW);
   }
   if(latency && WaitForSingleObject(latency,100)!=WAIT_OBJECT_0)continue;
   // Latch only at the start of an eye pair so both eyes use the same source.
   if(eye==0 || latched.empty()){
    std::unique_lock<std::mutex> lock(mutex_,std::try_to_lock);
    if(lock.owns_lock()&&!pending_.empty()){latched=pending_;mode=mode_;sourceW=width_;sourceH=height_;marker=marker_;}
   }
   if(latched.empty())continue;
   const auto cfg=FilterConfigManager::instance().getConfig();


   if(uploaded!=latched.data){
    bgra=latched; // Prepared on producer thread; display only uploads immutable pixels.
    D3D11_TEXTURE2D_DESC td{};td.Width=bgra.cols;td.Height=bgra.rows;td.MipLevels=td.ArraySize=1;td.Format=DXGI_FORMAT_B8G8R8A8_UNORM;td.SampleDesc.Count=1;td.Usage=D3D11_USAGE_DEFAULT;td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    D3D11_TEXTURE2D_DESC old{};if(texture)texture->GetDesc(&old);
    if(!texture||old.Width!=td.Width||old.Height!=td.Height){view.Reset();texture.Reset();checked(device->CreateTexture2D(&td,nullptr,&texture));checked(device->CreateShaderResourceView(texture.Get(),nullptr,&view));}
    context->UpdateSubresource(texture.Get(),0,nullptr,bgra.data,static_cast<UINT>(bgra.step),0);uploaded=latched.data;
   }
   const bool usb=serialOk.load();
   if(displayPhase!=cfg.phaseOffsetUs||displayUsb!=usb){
    displayPhase=cfg.phaseOffsetUs;displayUsb=usb;
    cv::Mat status(80,bgra.cols,CV_8UC4,cv::Scalar(0,0,0,255));
    for(int side=0;side<2;++side){const int x=side*(status.cols/2)+20;
     cv::putText(status,"Phase: "+std::to_string(displayPhase)+" us  USB: "+(usb?"written":"unavailable"),{x,35},cv::FONT_HERSHEY_SIMPLEX,0.65,{180,180,180,255},1);
     cv::putText(status,"Ctrl+Alt: Arrows 10us, Shift+Arrows 1us, Home 0, F12 exit",{x,65},cv::FONT_HERSHEY_SIMPLEX,0.5,{180,180,180,255},1);
    }
    D3D11_BOX box{0,0,0,static_cast<UINT>(status.cols),80,1};
    context->UpdateSubresource(texture.Get(),0,&box,status.data,static_cast<UINT>(status.step),0);
   }
   const int displayMode=fixedEye_>=0?7:FilterConfigManager::instance().getConfig().filterEnabled?FilterConfigManager::instance().getConfig().mode:6;
   const auto outputConfig=FilterConfigManager::instance().getConfig();
   const float videoAspect=(float(sourceW)/sourceH)*(!outputConfig.halfStereo?(displayMode==2?2.f:displayMode==4?0.5f:1.f):1.f),screenAspect=float(screenW)/screenH;
   const bool playing=active_.load();
   POINT pointer{};GetCursorPos(&pointer);const int iw=inputW_.load(),ih=inputH_.load();
   const float cursorX=iw>0?((pointer.x-inputX_.load())/float(iw)-0.5f)*std::min(1.f,videoAspect/screenAspect)*screenW+screenW*0.5f:0;
   const float cursorY=ih>0?((pointer.y-inputY_.load())/float(ih)-0.5f)*std::min(1.f,screenAspect/videoAspect)*screenH+screenH*0.5f:0;
   float values[12]={float(fixedEye_>=0?fixedEye_.load():eye),float(mode),std::min(1.f,videoAspect/screenAspect),std::min(1.f,screenAspect/videoAspect),float(screenW),float(screenH),0.f,playing?1.f:0.f,cursorX,cursorY,iw>0&&ih>0?1.f:0.f,float(displayMode)};
   context->UpdateSubresource(params.Get(),0,nullptr,values,0,0);
   ID3D11ShaderResourceView* images[]={view.Get()};context->PSSetShaderResources(0,1,images);
   ID3D11RenderTargetView* targets[]={target.Get()};context->OMSetRenderTargets(1,targets,nullptr);context->Draw(3,0);
   if(fixedEye_<0)publishOpticalEye(displayMode==5?eye:-1);
   const auto result=swap->Present(1,0);checked(result);
   if(result==DXGI_STATUS_OCCLUDED){Sleep(20);continue;}
   DXGI_FRAME_STATISTICS statistics{};
   if(SUCCEEDED(swap->GetFrameStatistics(&statistics))){
    statsAvailable=true;
    if(statsPresent && statistics.PresentCount>statsPresent && statistics.PresentRefreshCount>=statsRefresh){
        const UINT refreshDelta=statistics.PresentRefreshCount-statsRefresh,presentDelta=statistics.PresentCount-statsPresent;
        if(refreshDelta>presentDelta)missed+=refreshDelta-presentDelta;
    }
    statsPresent=statistics.PresentCount;statsRefresh=statistics.PresentRefreshCount;
   }
   if(playing&&displayMode==5)eye^=1;
   const auto now=std::chrono::steady_clock::now();worst=std::max(worst,std::chrono::duration<double,std::milli>(now-previous).count());previous=now;++count;
   const double seconds=std::chrono::duration<double>(now-statsStart).count();
   if(seconds>=1){statsStart=now;count=0;worst=0;missed=0;}
  }
 }catch(const std::exception& error){diagnostics::log("shutter-presenter",error.what());}
 if(fixedEye_<0)publishOpticalEye(-1);
 if(wheelHook)UnhookWindowsHookEx(wheelHook);wheelOverlay=nullptr;
 if(window){for(int id=1;id<=8;++id)UnregisterHotKey(window,id);DestroyWindow(window);}if(latency)CloseHandle(latency);dismissed_=true;running_=false;
}
}
