#pragma once
#include <cmath>
#ifdef __CUDACC__
#define PRT_HD __host__ __device__
#else
#define PRT_HD
#endif
namespace parallaxrt {
// Smooth covered background beside a disocclusion along the scanlines'
// vertical axis, without sampling across the foreground depth boundary.
PRT_HD inline bool softenDisocclusionFringe(const unsigned char* image,
 const float* depth,const float* coverage,int width,int height,int stride,
 int x,int y,unsigned char* out) {
 const int index=y*width+x;
 const float z=depth[index];
 if(z<0 || coverage[y*stride+x]<=0.0f)return false;
 int distance=0;
 for(int d=1;d<=6 && !distance;++d) {
  for(int side=-1;side<=1;side+=2) {
   const int nx=x+side*d;
   if(nx<0 || nx>=width || fabsf(depth[y*width+nx]-z)>0.035f)continue;
   if(coverage[y*stride+nx]<=0.0f) {
    // Require a nearer layer past the hole; reject frame-border gaps.
    for(int k=1;k<=12;++k) {
     const int farX=nx+side*k;
     if(farX<0 || farX>=width)break;
     if(coverage[y*stride+farX]>0.0f) {
      if(depth[y*width+farX]>z+0.065f)distance=d;
      break;
     }
    }
   }
  }
 }
 if(!distance)return false;
 float sum[3]={0,0,0},total=0;
 for(int dy=-4;dy<=4;++dy) {
  const int ny=y+dy;
  if(!dy || ny<0 || ny>=height || coverage[ny*stride+x]<=0.0f)continue;
  const int donor=ny*width+x;
  const float w=fmaxf(0.0f,1.0f-fabsf(depth[donor]-z)/0.035f)*(5-(dy<0?-dy:dy));
  for(int c=0;c<3;++c)sum[c]+=w*image[donor*3+c];
  total+=w;
 }
 if(total<3.0f)return false;
 const float blend=0.75f*(7-distance)/6.0f*fminf(1.0f,total/12.0f);
 for(int c=0;c<3;++c)
  out[c]=(unsigned char)floorf((1.0f-blend)*image[index*3+c]+blend*sum[c]/total+0.5f);
 return true;
}

PRT_HD inline int stereoPixelDistance(const unsigned char* a, const unsigned char* b) {
 int distance=0;
 for(int c=0;c<3;++c) {
  const int delta=int(a[c])-int(b[c]);
  distance+=delta<0?-delta:delta;
 }
 return distance;
}

// Two-dimensional, background-only donor reconstruction. Input/output must
// be separate: filled pixels never become donors in this pass.
PRT_HD inline bool fillBackgroundPixel2D(const unsigned char* image,const float* depth,
 const float* coverage,int width,int height,int weightStride,int x,int y,unsigned char* out) {
 const int index=y*width+x;const float z=depth[index];
 const float covered=coverage[y*weightStride+x];
 // A projected edge can leave a one-pixel color echo at the far seam.
 // Replace it only if a gap separates it from a nearer surface and the
 // next two pixels agree on the background color and depth.
 if(z>=0 && covered>=0.75f && x>=2 && x<width-2) {
  const float* row=coverage+y*weightStride;
  for(int side=-1;side<=1;side+=2) {
   if(row[x-side]>0.0f || row[x+side]<0.95f || row[x+2*side]<0.95f ||
      fabsf(depth[index+side]-z)>0.03f || fabsf(depth[index+2*side]-z)>0.03f)continue;
   const auto* clean=image+(index+side)*3;
   const int variation=stereoPixelDistance(clean,image+(index+2*side)*3);
   const int mismatch=stereoPixelDistance(image+index*3,clean);
   if(variation>24 || mismatch<=18+2*variation)continue;
   for(int d=2;d<=64;++d) {
    const int nearX=x-side*d;
    if(nearX<0 || nearX>=width)break;
    if(row[nearX]<0.80f)continue;
    if(depth[y*width+nearX]>z+0.055f) {
     const auto* nearColor=image+(y*width+nearX)*3;
     if(stereoPixelDistance(image+index*3,nearColor)+12<
        stereoPixelDistance(clean,nearColor)) {
      for(int c=0;c<3;++c)out[c]=clean[c];
      return true;
     }
    }
    break;
   }
  }
 }
 if(z<0 || covered>=0.75f)return false;
 // Find the original gap using coverage. A lone projected pixel inside
 // the gap is not a reliable boundary: require a short same-layer run.
 if(covered<0.55f) {
  const float* row=coverage+y*weightStride;
  const float* layer=depth+y*width;
  int left=x-1,right=x+1;
  while(left>=2 && x-left<=64) {
   if(row[left]>=0.80f && row[left-1]>=0.80f && row[left-2]>=0.80f &&
      fabsf(layer[left]-layer[left-2])<0.045f)break;
   --left;
  }
  while(right<width-2 && right-x<=64) {
   if(row[right]>=0.80f && row[right+1]>=0.80f && row[right+2]>=0.80f &&
      fabsf(layer[right]-layer[right+2])<0.045f)break;
   ++right;
  }
  if(left>=2 && right<width-2 && x-left<=64 && right-x<=64 &&
     right-left>=5 && fabsf(layer[left]-layer[right])>0.055f) {
   const int side=layer[left]<layer[right]?-1:1;
   const int edge=side<0?left:right;
   // Discard isolated low-coverage splats surrounded by gaps. Preserve
   // fractional coverage connected to the actual foreground contour.
   const bool isolated=covered<0.30f && row[x-1]<0.15f && row[x+1]<0.15f;
   if(covered>0.0f && !isolated && fabsf(z-layer[edge])>0.045f)return false;
   const int distance=side<0?x-edge:edge-x;
   const int donor=edge+side*(distance+1);
   if(donor>0 && donor<width-1 && y>0 && y+1<height) {
    float sum[3]={0,0,0},total=0;
    for(int dy=-1;dy<=1;++dy) {
     const int ny=y+dy;
     const int sample=ny*width+donor;
     if(coverage[ny*weightStride+donor]<0.92f ||
        coverage[ny*weightStride+donor+side]<0.85f ||
        fabsf(depth[sample]-layer[edge])>0.045f ||
        fabsf(depth[sample+side]-layer[edge])>0.045f)continue;
     const float weight=dy==0?2.0f:1.0f;
     for(int c=0;c<3;++c)sum[c]+=weight*image[sample*3+c];
     total+=weight;
    }
    if(total>=2.0f) {
     for(int c=0;c<3;++c)out[c]=(unsigned char)floorf(sum[c]/total+0.5f);
     return true;
    }
   }
  }
 }
 int seam=0;
 for(int side=-1;side<=1;side+=2) {
  const int nx=x+side;
  if(nx<0 || nx>=width)continue;
  if(coverage[y*weightStride+nx]>=0.90f && fabsf(depth[index+side]-z)<0.035f)
   seam=side;
 }
 // Only replace a partial splat when it is on the far side of a
 // disocclusion, between an actual hole and reliable same-layer coverage.
 if(covered>0.0f && (!seam || x-seam<0 || x-seam>=width ||
    coverage[y*weightStride+x-seam]>0.0f || fabsf(depth[index-seam]-z)>0.025f))
  return false;

 // Use a fixed translation for the texture, shared by adjacent scanlines
 // when their background support agrees. Copy each pixel at its original
 // vertical coordinate so horizontal details are not stretched or averaged.
 const int offsets[]={12,20,28,36};
 float remaining=1.0f;
 float patch[3]={0,0,0};
 for(int distance:offsets) {
  for(int side=-1;side<=1;side+=2) {
   if(seam && side!=seam)continue;
   const int nx=x+side*distance;
   if(nx<1 || nx>=width-1 || y<2 || y>=height-2)continue;
   float support=1.0f;
   for(int dy=-2;dy<=2 && support>0.0f;dy+=2) {
    for(int dx=-1;dx<=1;++dx) {
     const int donor=(y+dy)*width+nx+dx;
     const float geometry=fmaxf(0.0f,1.0f-fabsf(depth[donor]-z)/0.040f);
     const float visible=fminf(1.0f,fmaxf(0.0f,
         (coverage[(y+dy)*weightStride+nx+dx]-0.85f)/0.15f));
     support=fminf(support,geometry*visible);
    }
   }
   if(support<=0.0f)continue;
   const auto* sample=image+(y*width+nx)*3;
   const float weight=remaining*support;
   for(int c=0;c<3;++c)
    patch[c]+=weight*sample[c];
   remaining-=weight;
   if(remaining<=0.001f)break;
  }
  if(remaining<=0.001f)break;
 }
 if(covered>0.0f || remaining<=0.001f) {
  if(remaining>=1.0f)return false;
  const auto* original=image+index*3;
  const float blend=covered>0.0f?1.0f-covered:(seam?0.75f:1.0f);
  for(int c=0;c<3;++c)
   out[c]=(unsigned char)floorf(original[c]+blend*(patch[c]-(1.0f-remaining)*original[c])+0.5f);
  return true;
 }
 float sum[3]={0,0,0},total=0;int donors=0;
 for(int dy=-4;dy<=4;dy+=2)for(int dx=-16;dx<=16;dx+=2) {
  const int nx=x+dx,ny=y+dy;
  if(nx<1||nx>=width-1||ny<0||ny>=height||(dx==0&&dy==0))continue;
  const int candidate=ny*width+nx;
  const float coverageWeight=fminf(1.0f,fmaxf(0.0f,(coverage[ny*weightStride+nx]-0.90f)/0.10f));
  const float delta=fabsf(depth[candidate]-z);
  // Fade donors continuously; hard inclusion thresholds cause visible popping.
  const float layerWeight=fmaxf(0.0f,1.0f-delta/0.035f);
  if(coverageWeight<=0 || layerWeight<=0)continue;
  // A donor beside another layer is not a reliable background texture sample.
  if(fabsf(depth[candidate-1]-z)>0.035f || fabsf(depth[candidate+1]-z)>0.035f)continue;
  const float w=coverageWeight*layerWeight*layerWeight/(1.0f+dx*dx+4.0f*dy*dy);
  for(int c=0;c<3;++c)sum[c]+=w*image[candidate*3+c];
  total+=w;++donors;
 }
 if(donors<3 || total<=0) {
  if(remaining>=1.0f)return false;
  for(int c=0;c<3;++c)
   out[c]=(unsigned char)floorf(patch[c]+remaining*image[index*3+c]+0.5f);
  return true;
 }
 // Favor reliable background on adjacent scanlines to soften row artifacts.
 // Never use a previously filled hole as a donor or touch foreground coverage.
 const float donorTotal=total;
 for(int dy=-3;dy<=3;++dy) {
  const int ny=y+dy;
  if(dy==0 || ny<0 || ny>=height)continue;
  const int candidate=ny*width+x;
  const float coverageWeight=fminf(1.0f,fmaxf(0.0f,(coverage[ny*weightStride+x]-0.90f)/0.10f));
  const float gate=fmaxf(0.0f,1.0f-fabsf(depth[candidate]-z)/0.035f);
  const float w=donorTotal*0.35f*coverageWeight*gate/float(dy*dy);
  for(int c=0;c<3;++c)sum[c]+=w*image[candidate*3+c];
  total+=w;
 }
 for(int c=0;c<3;++c)out[c]=(unsigned char)floorf(patch[c]+remaining*sum[c]/total+0.5f);
 return true;
}

enum class StereoEdgeAnchor { None, Left, Right, Near };

PRT_HD inline StereoEdgeAnchor stereoEdgeAnchor(const unsigned char* pixel, int radius = 2) {
 const unsigned char* left = pixel - radius * 3;
 const unsigned char* right = pixel + radius * 3;
 const int leftDistance = stereoPixelDistance(pixel, left);
 const int rightDistance = stereoPixelDistance(pixel, right);
 if (leftDistance <= 42 && rightDistance >= leftDistance + 60) return StereoEdgeAnchor::Left;
 if (rightDistance <= 42 && leftDistance >= rightDistance + 60) return StereoEdgeAnchor::Right;
 // A dark ink contour can be unlike both surfaces. Keep it on the near layer
 // when the samples on both sides are substantially brighter.
 const int ink = pixel[0] + pixel[1] + pixel[2];
 const int leftLight = left[0] + left[1] + left[2];
 const int rightLight = right[0] + right[1] + right[2];
 if (ink <= 180 && leftLight >= ink + 90 && rightLight >= ink + 90)
  return StereoEdgeAnchor::Near;
 return StereoEdgeAnchor::None;
}

inline int stereoEdgeSearchRadius(int frameWidth, int depthWidth) {
 return static_cast<int>(fminf(8.0f, fmaxf(4.0f, ceilf(1.5f * frameWidth / depthWidth))));
}

PRT_HD inline float alignStereoEdgeDepth(float depth, float left, float right, float disparity,
                                         StereoEdgeAnchor anchor) {
 const float nearDepth = left > right ? left : right;
 const float farDepth = left < right ? left : right;
 const float span = nearDepth - farDepth;
 // Keep true surface gradients and thin structures whose depth is already
 // outside the transition between the two samples.
 if (span < 0.10f || span * disparity < 2.0f || depth < farDepth || depth > nearDepth)
  return depth;
 if (anchor == StereoEdgeAnchor::Left) return left;
 if (anchor == StereoEdgeAnchor::Right) return right;
 if (anchor == StereoEdgeAnchor::Near) return nearDepth;
 return depth;
}

// A steep, expanding depth ramp across an image edge is an uncertain
// transition between layers. Let background reconstruction handle that
// strip instead of splatting intermediate-depth copies of the contour.
PRT_HD inline bool isExpandingDepthTransition(const unsigned char* src,
 const float* shifts,const float* depths,int x,int width,float direction) {
 if(x<4 || x>=width-4 || direction*(shifts[x+1]-shifts[x-1])<0.65f)
  return false;
 const float low=fminf(depths[x-4],depths[x+4]);
 const float high=fmaxf(depths[x-4],depths[x+4]);
 const float margin=0.18f*(high-low);
 return direction*(shifts[x+4]-shifts[x-4])>3.0f &&
  high-low>0.08f && depths[x]>low+margin && depths[x]<high-margin &&
  stereoPixelDistance(src+(x-4)*3,src+(x+4)*3)>=96;
}

// Nearest-layer visibility and fractional pixel coverage are separate: a tiny
// foreground splat must not replace an entire background pixel.
PRT_HD inline void projectStereoRow(const unsigned char* src,const float* shifts,const float* depths,
 int width,bool positive,float* z,float* weights,float* colors,unsigned char* out,int fillOffset=0) {
 // weights has two width-sized planes: foreground and covered background.
 float* backWeights=weights+width;
 const float direction=positive?0.5f:-0.5f;
 for(int x=0;x<width;++x) {
  z[x]=-1;weights[x]=backWeights[x]=0;
  for(int c=0;c<3;++c) {colors[x*3+c]=0;out[x*3+c]=0;}
 }
 // Resolve visibility before accumulating colors, independent of traversal order.
 for(int x=0;x<width;++x) {
  if(isExpandingDepthTransition(src,shifts,depths,x,width,direction)) continue;
  const float target=x+direction*shifts[x];
  const int base=int(floorf(target));const float t=target-base;
  for(int k=0;k<2;++k) {
   const int dest=base+k;const float w=k?t:1-t;
   if(dest>=0 && dest<width && w>=0.00001f) z[dest]=fmaxf(z[dest],depths[x]);
  }
 }
 for(int x=0;x<width;++x) {
  if(isExpandingDepthTransition(src,shifts,depths,x,width,direction)) continue;
  const float target=x+direction*shifts[x];
  const int base=int(floorf(target));const float t=target-base;
  for(int k=0;k<2;++k) {
   const int dest=base+k;const float w=k?t:1-t;
   if(dest<0 || dest>=width || w<0.00001f) continue;
   float layer=fminf(1.0f,fmaxf(0.0f,(z[dest]-depths[x]-0.01f)/0.02f));
   layer=1.0f-layer*layer*(3.0f-2.0f*layer);
   const float front=w*layer,back=w-front;
   weights[dest]+=front;
   for(int c=0;c<3;++c) colors[dest*3+c]+=front*src[x*3+c];
   if(back>0.00001f) {
    const float previous=backWeights[dest],total=previous+back;
    for(int c=0;c<3;++c) out[dest*3+c]=(unsigned char)floorf(
        (previous*out[dest*3+c]+back*src[x*3+c])/total+0.5f);
    backWeights[dest]=total;
   }
  }
 }
 for(int x=0;x<width;++x) if(weights[x]>0) {
  const float coverage=backWeights[x]>0 ? fminf(1.0f,weights[x]) : 1.0f;
  for(int c=0;c<3;++c) out[x*3+c]=(unsigned char)fminf(255,fmaxf(0,floorf(
      coverage*colors[x*3+c]/weights[x]+(1-coverage)*out[x*3+c]+0.5f)));
 }
 for(int x=0;x<width;) {
  if(weights[x]>0) { ++x;continue; }
  const int first=x;while(x<width && weights[x]==0) ++x;
  const int left=first-1,right=x;
  const bool bothSides=left>=0 && right<width;
  const bool sameLayer=bothSides && fabsf(z[left]-z[right])<=0.015f;
  const int background=left<0 ? (right<width?right:-1) :
      (right>=width || z[left]<z[right] ? left : right);
  const int inward=background==left ? -1 : 1;
  const int foreground=background==left ? right : left;
  int patchStart=0, patchEnd=0;
  if(bothSides && !sameLayer) {
   const int refIdx=(background+inward>=0 && background+inward<width && weights[background+inward]>0)?background+inward:background;
   const float refZ=fminf(z[background],z[refIdx]);
   // The boundary pixel can contain ink from a slightly misaligned depth edge.
   for(int offset=1;offset<=12;++offset) {
    const int sample=background+inward*offset;
    if(sample<0 || sample>=width || weights[sample]<=0 ||
       fabsf(z[sample]-refZ)>0.035f) break;
    if(offset>3 && weights[sample]<0.99f) break;
    patchEnd=offset;
   }
   for(int offset=1;offset<=4 && offset+1<=patchEnd;++offset) {
    const auto* candidate=out+(background+inward*offset)*3;
    const auto* next=candidate+inward*3;
    const int localVariation=stereoPixelDistance(candidate,next);
    const int sample=background+inward*offset;
    const int mismatch=stereoPixelDistance(out+background*3,candidate);
    const bool foregroundSpill=z[foreground]-z[background]>0.05f &&
        mismatch>34+2*localVariation &&
        stereoPixelDistance(out+background*3,out+foreground*3)+26<
            stereoPixelDistance(candidate,out+foreground*3);
    if(weights[sample]>=0.99f && weights[sample+inward]>=0.99f &&
       localVariation<=36 && (mismatch>72+2*localVariation || foregroundSpill ||
       ((right-first>=2) && (weights[background]<0.99f || mismatch>28+2*localVariation)))) {
     patchStart=offset;
     break;
    }
   }
   for(int offset=patchStart+1;offset<=patchEnd;++offset) {
    if(weights[background+inward*offset]<0.99f) {
     patchEnd=offset-1;
     break;
    }
   }
  }
  // Move only the donor patch into depth-consistent visible background.
  // Never shift the foreground silhouette or cross a depth discontinuity.
  if(bothSides && !sameLayer && patchEnd>patchStart) {
   const int offset=fillOffset<0?0:(fillOffset>12?12:fillOffset);
   // Keep a real donor patch. Collapsing it to one column amplifies row-to-row
   // depth jitter and creates horizontal comb streaks during motion.
   const int available=patchEnd-patchStart;
   const int advance=offset<available-3?offset:(available>3?available-3:0);
   patchStart+=advance;
  }
  // Repair a narrow fringe on the background layer. Fully covered pixels
  // need extra evidence that their color was pulled toward the foreground.
  if(patchStart>0) {
   const int clean=background+inward*patchStart;
   for(int offset=0;offset<patchStart && offset<2;++offset) {
    const int sample=background+inward*offset;
    if(backWeights[sample]>0) continue;
    const int mismatch=stereoPixelDistance(out+sample*3,out+clean*3);
    const bool foregroundSpill=z[foreground]-z[sample]>0.05f && mismatch>34 &&
        stereoPixelDistance(out+sample*3,out+foreground*3)+26<
            stereoPixelDistance(out+clean*3,out+foreground*3);
    if(!foregroundSpill && (weights[sample]>=0.99f || mismatch<=72)) continue;
    for(int c=0;c<3;++c) out[sample*3+c]=out[clean*3+c];
   }
  }
  for(int q=first;q<right;++q) {
   if(sameLayer) {
    // Only interpolate within the same background layer; never bridge a hand
    // silhouette to its background or duplicate that silhouette into the hole.
    const float t=float(q-left)/(right-left);
    for(int c=0;c<3;++c) out[q*3+c]=(unsigned char)floorf(
        (1-t)*out[left*3+c]+t*out[right*3+c]+0.5f);
    z[q]=fminf(z[left],z[right]);continue;
   }
   int fill=background;
   if(patchEnd>patchStart && (patchStart>0 || right-first>=2)) {
    // Reflect the short background patch so wide holes do not repeat one column.
    const int span=patchEnd-patchStart;
    const int distance=background==left ? q-first : right-1-q;
    // Continuous donor coordinates avoid the reflected texture direction
    // flipping whenever the visible patch changes by one pixel.
    const float t=float(distance+1)/float(right-first+1);
    const int sampleOffset=patchStart+int(t*span);
    fill=background+inward*sampleOffset;
   }
   for(int c=0;c<3;++c) out[q*3+c]=fill>=0?out[fill*3+c]:src[q*3+c];
   z[q]=fill>=0?z[fill]:-1;
  }
 }
 // A fractional splat can cover every pixel while still leaving a displaced
 // strip on the far side. Check that strip even when the hole loop skipped it.
 for(int x=2;x<width-2;++x) {
  if(weights[x]<=0 || weights[x]>=0.98f || backWeights[x]>0) continue;
  for(int direction=-1;direction<=1;direction+=2) {
   const int foreground=x+direction;
   const int background=x-direction;
   const int support=x-2*direction;
   if(weights[foreground]<=0 || z[foreground]-z[x]<=0.05f ||
      weights[background]<0.99f || weights[support]<0.99f ||
      fabsf(z[background]-z[x])>0.025f || fabsf(z[support]-z[x])>0.025f) continue;
   const auto* clean=out+background*3;
   const auto* nearColor=out+foreground*3;
   auto* fringe=out+x*3;
   const int variation=stereoPixelDistance(clean,out+support*3);
   if(variation>24 || stereoPixelDistance(fringe,clean)<=34+2*variation ||
      stereoPixelDistance(fringe,nearColor)+26>=stereoPixelDistance(clean,nearColor)) continue;
   for(int c=0;c<3;++c) fringe[c]=clean[c];
   break;
  }
 }
 // At a newly exposed contour, the adjacent hole already contains background.
 // Restore fractional coverage there too, rather than turning on a full pixel.
 for(int x=0;x<width;++x) if(weights[x]>0 && weights[x]<0.99999f && backWeights[x]==0) {
  int back=-1;
  if(x>0 && z[x-1]>=0 && z[x-1]<z[x]-0.03f) back=x-1;
  if(x+1<width && z[x+1]>=0 && z[x+1]<z[x]-0.03f && (back<0 || z[x+1]<z[back])) back=x+1;
  if(back>=0) for(int c=0;c<3;++c) out[x*3+c]=(unsigned char)floorf(
      weights[x]*out[x*3+c]+(1-weights[x])*out[back*3+c]+0.5f);
 }
}
}
#undef PRT_HD
