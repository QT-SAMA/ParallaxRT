#pragma once
#include <windows.h>
#include <filesystem>
#include <mutex>
#include <atomic>
namespace parallaxrt {
inline constexpr UINT ApplicationAttachPlayer=WM_APP+120;
inline std::mutex applicationLaunchMutex;
inline ULONGLONG applicationLastLaunch=0;
inline void ensureApplicationNow(){
    std::lock_guard<std::mutex> lock(applicationLaunchMutex);
    auto existing=FindWindowW(L"ParallaxRTTrayMsgWindowClass",L"ParallaxRT Application");
    if(existing){PostMessageW(existing,ApplicationAttachPlayer,GetCurrentProcessId(),0);return;}
    if(GetTickCount64()-applicationLastLaunch<3000)return;
    HMODULE module=nullptr;GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCWSTR>(&ensureApplicationNow),&module);
    wchar_t path[32768]{};GetModuleFileNameW(module,path,32768);auto exe=std::filesystem::path(path).parent_path()/L"ParallaxRT.exe";
    std::wstring command=L"\""+exe.wstring()+L"\" --background --player-pid "+std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW startup{sizeof(startup)};startup.dwFlags=STARTF_USESHOWWINDOW;startup.wShowWindow=SW_HIDE;PROCESS_INFORMATION child{};
    applicationLastLaunch=GetTickCount64();
    if(CreateProcessW(exe.c_str(),command.data(),nullptr,nullptr,FALSE,0,nullptr,exe.parent_path().c_str(),&startup,&child)){CloseHandle(child.hThread);CloseHandle(child.hProcess);}
}
inline std::atomic_bool applicationLaunchPending{false};
inline DWORD WINAPI applicationLaunchWorker(void* retained){
    try{ensureApplicationNow();}catch(...){}
    applicationLaunchPending=false;
    FreeLibraryAndExitThread(static_cast<HMODULE>(retained),0);
}
inline void ensureApplication(){
    auto existing=FindWindowW(L"ParallaxRTTrayMsgWindowClass",L"ParallaxRT Application");
    if(existing){PostMessageW(existing,ApplicationAttachPlayer,GetCurrentProcessId(),0);return;}
    if(applicationLaunchPending.exchange(true))return;
    HMODULE module=nullptr;
    if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,reinterpret_cast<LPCWSTR>(&applicationLaunchWorker),&module)){applicationLaunchPending=false;return;}
    auto thread=CreateThread(nullptr,0,applicationLaunchWorker,module,0,nullptr);
    if(thread)CloseHandle(thread);else{applicationLaunchPending=false;FreeLibrary(module);}
}

}
