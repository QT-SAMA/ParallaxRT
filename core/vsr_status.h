#pragma once
#include <windows.h>
namespace parallaxrt {
struct VsrStatus { volatile LONG state; volatile LONG tick; };
inline VsrStatus* vsrStatus(){
    static HANDLE mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(VsrStatus),L"Local\\ParallaxRT.VsrStatus.v1");
    static auto* view=mapping?static_cast<VsrStatus*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(VsrStatus))):nullptr;
    return view;
}
inline void publishVsrStatus(LONG state){if(auto* p=vsrStatus()){InterlockedExchange(&p->state,state);InterlockedExchange(&p->tick,LONG(GetTickCount()));}}
inline LONG currentVsrStatus(){auto* p=vsrStatus();if(!p||DWORD(GetTickCount()-DWORD(InterlockedCompareExchange(&p->tick,0,0)))>3000)return 0;return InterlockedCompareExchange(&p->state,0,0);}
}
