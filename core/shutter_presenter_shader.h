#pragma once
namespace parallaxrt {
inline constexpr const char* shutterShader=R"HLSL(
cbuffer Params:register(b0){float4 eyeLayout;float4 screen;float4 cursor;};
Texture2D image:register(t0);SamplerState linearSampler:register(s0);
struct Vertex{float4 p:SV_Position;float2 uv:TEXCOORD;};
Vertex vs(uint id:SV_VertexID){Vertex o;float2 uv=float2((id<<1)&2,id&2);o.uv=uv;o.p=float4(uv*float2(2,-2)+float2(-1,1),0,1);return o;}
float4 ps(Vertex v):SV_Target{
 if(v.p.x<screen.z && v.p.y>=screen.y-screen.z)return float4(screen.w*(1-eyeLayout.x),screen.w*(1-eyeLayout.x),screen.w*(1-eyeLayout.x),1);
 if(cursor.z>0){float2 d=abs(v.p.xy-cursor.xy);
  if((d.x<2&&d.y<10)||(d.y<2&&d.x<10))return float4(1,1,1,1);
  if((d.x<3&&d.y<11)||(d.y<3&&d.x<11))return float4(0,0,0,1);
 }
 float2 uv=(v.uv-0.5)/eyeLayout.zw+0.5;
 if(any(uv<0)||any(uv>1))return float4(0,0,0,1);
 if(cursor.w==0){float3 l=image.Sample(linearSampler,float2(uv.x*0.5,uv.y)).rgb;float3 r=image.Sample(linearSampler,float2(uv.x*0.5+0.5,uv.y)).rgb;return float4(l.r,r.g,r.b,1);}
 if(cursor.w==6)return image.Sample(linearSampler,float2(uv.x*0.5,uv.y));
 if(cursor.w==2)return image.Sample(linearSampler,uv);
 if(cursor.w==4){float e=uv.y>=0.5?1:0;return image.Sample(linearSampler,float2((uv.x+e)*0.5,frac(uv.y*2)));}
 if(eyeLayout.y>3)uv.y=(uv.y+eyeLayout.x)*0.5;else uv.x=(uv.x+eyeLayout.x)*0.5;
 return float4(image.Sample(linearSampler,uv).rgb,1);
})HLSL";
}
