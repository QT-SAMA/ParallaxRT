#pragma once
#include <windows.h>
namespace parallaxrt {
inline constexpr int filterDiagnosticMode() { return 0; }
inline constexpr int renderDiagnosticMode() { return 0; }
inline constexpr int renderDiagnosticRate() { return 0; }
inline void setActualDiagnosticRenderer(int) {}
 
struct RenderActivity { volatile LONG phase=0,sequence=0,startTick=0,endTick=0,elapsed=0; };
inline RenderActivity* renderActivity(){
 static HANDLE mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(RenderActivity),L"Local\\ParallaxRT.RenderActivity.v1");
 static auto p=mapping?static_cast<RenderActivity*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(RenderActivity))):nullptr;return p;
}
struct RenderActivityScope {
 RenderActivity* p=renderActivity();
 RenderActivityScope(){if(p){InterlockedIncrement(&p->sequence);InterlockedExchange(&p->startTick,LONG(GetTickCount()));InterlockedExchange(&p->phase,1);}}
 ~RenderActivityScope(){if(p){const LONG end=LONG(GetTickCount());InterlockedExchange(&p->endTick,end);InterlockedExchange(&p->elapsed,LONG(DWORD(end)-DWORD(p->startTick)));InterlockedExchange(&p->phase,0);}}
};

inline constexpr int opticalQueueMode() { return 1; }
inline constexpr int inferenceLimitHz() { return 0; }
inline constexpr int opticalGpuPriority() { return 0; }
inline constexpr int opticalPresentationMode() { return 0; }
}
