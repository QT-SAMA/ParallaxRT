#include "core/localization.h"
#pragma once
#include <windows.h>
#include <dshow.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <atomic>
namespace parallaxrt {
// Only a filename crosses into the export process; no playback samples or COM objects.
inline std::atomic<DWORD> applicationPlayerPid{0};
inline HANDLE streamOwnerEvent=nullptr;
inline std::mutex streamOwnerMutex;
inline std::atomic_int streamFilterCount{0};
inline std::wstring streamOwnerName(){return L"Local\\ParallaxRT.StreamOwner."+std::to_wstring(GetCurrentProcessId());}
inline void signalStreamOwnerExit(){std::lock_guard<std::mutex> lock(streamOwnerMutex);if(streamOwnerEvent)SetEvent(streamOwnerEvent);}
inline void streamFilterCreated(){++streamFilterCount;}
inline void streamFilterDestroyed(){if(streamFilterCount.fetch_sub(1)==1)signalStreamOwnerExit();}
inline bool launchVideoTool(HWND owner,const wchar_t* filename,bool embedded=false,bool quiet=false) {
    HMODULE module=nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&launchVideoTool),&module);
    wchar_t file[32768]{};GetModuleFileNameW(module,file,32768);
    const auto exe=std::filesystem::path(file).parent_path()/filename;
    if(!std::filesystem::is_regular_file(exe)) {
        if(!quiet)MessageBoxW(owner,parallaxrt::uiText(L"视频工具组件缺失，请运行更新脚本或重新安装。", L"Video tool components are missing. Run the update script or reinstall."),L"ParallaxRT",MB_ICONERROR);return false;
    }
    const DWORD sourcePid=applicationPlayerPid.load()?applicationPlayerPid.load():GetCurrentProcessId();
    // Export and stream inputs are selected explicitly in their own pages.
    std::wstring command=L"\""+exe.wstring()+L"\"";
    command+=L" --player-pid "+std::to_wstring(wcscmp(filename,L"ParallaxRTStream.exe")==0?GetCurrentProcessId():sourcePid);
    if(wcscmp(filename,L"ParallaxRTStream.exe")==0){
        std::lock_guard<std::mutex> lock(streamOwnerMutex);
        if(!streamOwnerEvent)streamOwnerEvent=CreateEventW(nullptr,TRUE,FALSE,streamOwnerName().c_str());
        if(streamOwnerEvent){ResetEvent(streamOwnerEvent);command+=L" --owner-event \""+streamOwnerName()+L"\"";}
    }
    if(embedded)command+=L" --embed-parent "+std::to_wstring(reinterpret_cast<ULONG_PTR>(owner));
    STARTUPINFOW si{sizeof(si)};PROCESS_INFORMATION pi{};
    if(CreateProcessW(exe.c_str(),command.data(),nullptr,nullptr,FALSE,0,nullptr,exe.parent_path().c_str(),&si,&pi)) {
        CloseHandle(pi.hThread);CloseHandle(pi.hProcess);return true;
    } else if(!quiet)MessageBoxW(owner,parallaxrt::uiText(L"无法启动视频工具组件。", L"Unable to start the video tool component."),L"ParallaxRT",MB_ICONERROR);
    return false;
}
inline void launchVideoExport(HWND owner){launchVideoTool(owner,L"ParallaxRTExport.exe");}
inline void launchVideoStream(HWND owner){launchVideoTool(owner,L"ParallaxRTStream.exe");}
}
