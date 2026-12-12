// Stereo 1/6: the finished frame -> depth model input (NCHW, ImageNet-normalised RGB),
// a small luma image for motion and scene-cut detection, and the same small picture in colour
// (the guide StereoUpsample snaps depth edges to). One thread per depth pixel;
// each averages a 4x4 grid over its footprint so the downscale does not alias.
#include "HdrColor.hlsli"
Texture2D<float4> frame : register(t0);
RWStructuredBuffer<float> tensor : register(u0); // 3 planes of depthW*depthH
RWTexture2D<float> luma : register(u1);
RWTexture2D<unorm float4> guide : register(u2);
SamplerState linearClamp : register(s1);
cbuffer Constants : register(b0) {
    uint depthW; uint depthH; uint hdrMode; uint pad0;
    uint pad1; uint pad2; uint pad3; uint pad4;
};
float3 srgb(float3 c){return select(c<=.0031308,12.92*c,1.055*pow(max(c,0),1.0/2.4)-.055);}
// Same display encoding as the virtual camera: SDR as is, HDR through the 203-nit proxy.
float3 display(float3 c){
    if(hdrMode){if(hdrMode==2)c=HdrDecodePq(c);c=srgb(HdrProxy(c));}
    return saturate(c);
}
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID){
    if(id.x>=depthW||id.y>=depthH)return;
    const float2 cell=1.0/float2(depthW,depthH);
    float3 c=0;
    [unroll]for(int y=0;y<4;++y)[unroll]for(int x=0;x<4;++x)
        c+=frame.SampleLevel(linearClamp,(float2(id.xy)+(float2(x,y)+.5)/4.0)*cell,0).rgb;
    c=display(c/16.0);
    const uint plane=depthW*depthH,i=id.y*depthW+id.x;
    tensor[i]=(c.r-.485)/.229;
    tensor[plane+i]=(c.g-.456)/.224;
    tensor[2*plane+i]=(c.b-.406)/.225;
    luma[id.xy]=dot(c,float3(.2126,.7152,.0722));
    guide[id.xy]=float4(c,1);
}
