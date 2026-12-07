#pragma once
#include <dshow.h>
#include <dvdmedia.h>
#include <climits>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
namespace parallaxrt {
inline const VIDEOINFOHEADER* rgbVideoHeader(const AM_MEDIA_TYPE& type){
    return type.formattype==FORMAT_VideoInfo&&type.pbFormat&&type.cbFormat>=sizeof(VIDEOINFOHEADER)
        ?reinterpret_cast<const VIDEOINFOHEADER*>(type.pbFormat):nullptr;
}
// biWidth describes physical row storage. rcSource describes the visible image.
// Keep fresh filter dimensions, but do not discard a renderer's aligned surface.
inline bool adoptRgbSurface(AM_MEDIA_TYPE& type,const AM_MEDIA_TYPE& proposed){
    if(type.formattype==FORMAT_VideoInfo2&&type.pbFormat&&type.cbFormat>=sizeof(VIDEOINFOHEADER2)){
        auto* extended=reinterpret_cast<VIDEOINFOHEADER2*>(type.pbFormat);VIDEOINFOHEADER legacy{};
        legacy.rcSource=extended->rcSource;legacy.rcTarget=extended->rcTarget;legacy.bmiHeader=extended->bmiHeader;
        AM_MEDIA_TYPE adapted=type;adapted.formattype=FORMAT_VideoInfo;adapted.pbFormat=reinterpret_cast<BYTE*>(&legacy);adapted.cbFormat=sizeof(legacy);
        if(!adoptRgbSurface(adapted,proposed))return false;
        extended->rcSource=legacy.rcSource;extended->rcTarget=legacy.rcTarget;extended->bmiHeader=legacy.bmiHeader;type.lSampleSize=adapted.lSampleSize;return true;
    }

    const auto* current=rgbVideoHeader(type);const auto* surface=rgbVideoHeader(proposed);
    const VIDEOINFOHEADER2* surface2=proposed.formattype==FORMAT_VideoInfo2&&proposed.pbFormat&&proposed.cbFormat>=sizeof(VIDEOINFOHEADER2)?reinterpret_cast<const VIDEOINFOHEADER2*>(proposed.pbFormat):nullptr;
    if(!current||(!surface&&!surface2)||type.subtype!=proposed.subtype||
       (type.subtype!=MEDIASUBTYPE_RGB32&&type.subtype!=MEDIASUBTYPE_RGB24))return false;
    auto visible=[](const VIDEOINFOHEADER& header){
        const auto& rect=header.rcSource;
        return SIZE{rect.right>rect.left?rect.right-rect.left:header.bmiHeader.biWidth,
                    rect.bottom>rect.top?rect.bottom-rect.top:std::abs(header.bmiHeader.biHeight)};
    };
    const auto image=visible(*current);
    const auto& bitmap=surface?surface->bmiHeader:surface2->bmiHeader;
    const auto& rect=surface?surface->rcSource:surface2->rcSource;
    if(bitmap.biHeight==LONG_MIN)return false;
    // Some renderer allocators expose only the padded bitmap width, leaving
    // rcSource empty. Keep our visible crop instead of treating padding as pixels.
    const SIZE other{rect.right>rect.left?rect.right-rect.left:image.cx,rect.bottom>rect.top?rect.bottom-rect.top:std::abs(bitmap.biHeight)};
    if(image.cx<=0||image.cy<=0||image.cx!=other.cx||image.cy!=other.cy||
       bitmap.biWidth<image.cx||bitmap.biHeight==LONG_MIN||std::abs(bitmap.biHeight)!=image.cy||
       bitmap.biBitCount!=current->bmiHeader.biBitCount||bitmap.biCompression!=BI_RGB||
       rect.left!=0||rect.top!=0)return false;
    const uint64_t stride=((uint64_t(bitmap.biWidth)*bitmap.biBitCount+31)/32)*4;
    const uint64_t bytes=stride*image.cy;
    if(bytes>uint64_t(std::numeric_limits<LONG>::max()))return false;
    auto* output=reinterpret_cast<VIDEOINFOHEADER*>(type.pbFormat);
    if(output->bmiHeader.biWidth==bitmap.biWidth&&output->bmiHeader.biHeight==bitmap.biHeight)return false;
    output->bmiHeader.biWidth=bitmap.biWidth;output->bmiHeader.biHeight=bitmap.biHeight;
    output->bmiHeader.biSizeImage=DWORD(bytes);type.lSampleSize=ULONG(bytes);
    SetRect(&output->rcSource,0,0,image.cx,image.cy);output->rcTarget=output->rcSource;
    return true;
}
}
