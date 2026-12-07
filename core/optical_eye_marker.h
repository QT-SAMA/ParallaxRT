#pragma once
#include <algorithm>
#include <cstddef>

namespace parallaxrt {
// Draw after output resizing, directly in the negotiated RGB surface. Colors
// encode packed eye slots, not video frame parity: left/top white, right/bottom
// black. PotPlayer's own shutter conversion then presents marker and eye together.
inline bool writeOpticalEyeMarkers(unsigned char* pixels,int width,int height,
    size_t stride,bool rgb24,bool topDown,int mode,bool half,int corner,int size){
    const int channels=rgb24?3:4;
    if(!pixels||width<=0||height<=0||stride<size_t(width)*channels||
       (mode!=2&&mode!=4)||(mode==2&&width<2)||(mode==4&&height<2))return false;
    corner=std::clamp(corner,0,3);if(size!=32&&size!=48&&size!=64)size=48;
    // Half packing is stretched by the player along this axis. Compensate so
    // the marker is square in an unpacked eye at the source's native scale.
    const int markerWidth=half&&mode==2?(size+1)/2:size;
    const int markerHeight=half&&mode==4?(size+1)/2:size;
    for(int eye=0;eye<2;++eye){
        const int ox=mode==2&&eye?width/2:0,oy=mode==4&&eye?height/2:0;
        const int ew=mode==2?(eye?width-width/2:width/2):width;
        const int eh=mode==4?(eye?height-height/2:height/2):height;
        const int rw=std::min(markerWidth,ew),rh=std::min(markerHeight,eh);
        const int x=ox+((corner==1||corner==3)?ew-rw:0),y=oy+(corner>=2?eh-rh:0);
        for(int row=y;row<y+rh;++row){
            auto* out=pixels+size_t(topDown?row:height-1-row)*stride+size_t(x)*channels;
            for(int column=0;column<rw;++column,out+=channels){out[0]=out[1]=out[2]=eye?0:255;if(channels==4)out[3]=255;}
        }
    }
    return true;
}
}
