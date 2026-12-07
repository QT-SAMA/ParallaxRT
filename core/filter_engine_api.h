#pragma once
#include <windows.h>
#include <unknwn.h>
#ifdef PARALLAXRT_ENGINE_BUILD
#define PARALLAXRT_ENGINE_API __declspec(dllexport)
#else
#define PARALLAXRT_ENGINE_API __declspec(dllimport)
#endif
extern "C" PARALLAXRT_ENGINE_API HRESULT WINAPI ParallaxRTCreateFilter(REFIID iid, void** object);
extern "C" PARALLAXRT_ENGINE_API HRESULT WINAPI ParallaxRTEngineCanUnload();
