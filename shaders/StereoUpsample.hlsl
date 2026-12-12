// Stereo 4/6: the depth map at eye resolution, its edges snapped to the picture by joint
// bilateral upsampling (Kopf et al. 2007). Each model-resolution depth value around a pixel
// counts by distance and by how close the picture's colour there is to this pixel's colour,
// so depth stops where a face or hair stops instead of along the model's coarse grid.
// Also clears the z-buffer that StereoSplat fills next.
#include "HdrColor.hlsli"
Texture2D<float4> frame : register(t0);
Texture2D<float> depth : register(t1);    // model resolution, 0 far .. 1 near
Texture2D<float4> guide : register(t2);   // the picture at model resolution (StereoPrep)
RWTexture2D<float> depthFull : register(u0);
RWTexture2D<uint> zbuf : register(u1);    // 2 x eye width: both eyes
SamplerState linearClamp : register(s1);
cbuffer Constants : register(b0) {
    uint eyeW; uint eyeH; uint depthW; uint depthH;
    uint hdrMode; uint pad0; uint pad1; uint pad2;
};
float3 srgb(float3 c){return select(c<=.0031308,12.92*c,1.055*pow(max(c,0),1.0/2.4)-.055);}
float3 display(float3 c){
    if(hdrMode){if(hdrMode==2)c=HdrDecodePq(c);c=srgb(HdrProxy(c));}
    return saturate(c);
}
[numthreads(16,8,1)]
void main(uint3 id : SV_DispatchThreadID){
    if(id.x>=eyeW||id.y>=eyeH)return;
    zbuf[id.xy]=0;zbuf[uint2(id.x+eyeW,id.y)]=0;
    const float2 uv=(float2(id.xy)+.5)/float2(eyeW,eyeH);
    const float3 c=display(frame.SampleLevel(linearClamp,uv,0).rgb);
    const float2 q=uv*float2(depthW,depthH)-.5;
    const int2 b=int2(floor(q));
    float sum=0,weight=0;
    [unroll]for(int y=-1;y<=2;++y)[unroll]for(int x=-1;x<=2;++x){
        const int2 n=b+int2(x,y);
        const int2 p=clamp(n,int2(0,0),int2(depthW-1,depthH-1));
        const float2 dd=q-float2(n);
        const float3 dc=guide[p].rgb-c;
        const float ws=exp(-dot(dd,dd)*0.78);        // distance, sigma 0.8 model texel
        const float w=ws*(exp(-dot(dc,dc)*78.0)+1e-4); // colour, sigma 0.08; never all zero
        sum+=w*depth[p];weight+=w;
    }
    depthFull[id.xy]=sum/weight;
}
