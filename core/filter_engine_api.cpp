#include "diagnostics/diagnostics.h"
#include "core/filter_engine_api.h"
#include "core/directshow_filter.h"
#include <new>
extern "C" HRESULT WINAPI ParallaxRTCreateFilter(REFIID iid, void** object){
    parallaxrt::diagnostics::initialize(L"filter",false);
    if(!object)return E_POINTER;*object=nullptr;
    try { auto* filter=new parallaxrt::ParallaxRTTransformFilter();auto hr=filter->QueryInterface(iid,object);filter->Release();return hr; }
    catch(const std::bad_alloc&){return E_OUTOFMEMORY;}catch(...){return E_FAIL;}
}
extern "C" HRESULT WINAPI ParallaxRTEngineCanUnload(){return parallaxrt::streamFilterCount.load()==0?S_OK:S_FALSE;}
