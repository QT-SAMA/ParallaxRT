#pragma once
#include <windows.h>
namespace parallaxrt {
struct OpticalPresentState { volatile LONG eye, tick; };
inline OpticalPresentState* opticalPresentState(){
 static HANDLE mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(OpticalPresentState),L"Local\\ParallaxRT.OpticalPresent.v1");
 static auto state=mapping?static_cast<OpticalPresentState*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(OpticalPresentState))):nullptr;
 return state;
}
inline void publishOpticalEye(int eye){if(auto* state=opticalPresentState()){InterlockedExchange(&state->eye,eye);InterlockedExchange(&state->tick,LONG(GetTickCount()));}}
}
