#pragma once
#include <windows.h>
namespace parallaxrt {
struct FaceDepthStatus { volatile LONG state; volatile LONG tick; };
inline FaceDepthStatus* faceDepthStatus(){
    static HANDLE mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(FaceDepthStatus),L"Local\\ParallaxRT.FaceDepthStatus.v1");
    static auto* view=mapping?static_cast<FaceDepthStatus*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(FaceDepthStatus))):nullptr;
    return view;
}
inline void publishFaceDepthStatus(LONG state){if(auto* p=faceDepthStatus()){InterlockedExchange(&p->state,state);InterlockedExchange(&p->tick,LONG(GetTickCount()));}}
inline LONG currentFaceDepthStatus(){auto* p=faceDepthStatus();if(!p||DWORD(GetTickCount()-DWORD(InterlockedCompareExchange(&p->tick,0,0)))>3000)return 0;return InterlockedCompareExchange(&p->state,0,0);}
}
