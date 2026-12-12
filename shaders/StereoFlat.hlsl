// Stereo, 2D mode: the finished picture as it is, in the shared output's format and size
// (display-encoded RGBA8), for flat streaming without depth or the eye warp.
#include "HdrColor.hlsli"
Texture2D<float4> frame : register(t0);
RWTexture2D<unorm float4> outFrame : register(u0);
SamplerState linearClamp : register(s1);
cbuffer Constants : register(b0) {
    uint w; uint h; uint hdrMode; uint pad0;
    uint pad1; uint pad2; uint pad3; uint pad4;
};
float3 srgb(float3 c){return select(c<=.0031308,12.92*c,1.055*pow(max(c,0),1.0/2.4)-.055);}
float3 display(float3 c){
    if(hdrMode){if(hdrMode==2)c=HdrDecodePq(c);c=srgb(HdrProxy(c));}
    return saturate(c);
}
[numthreads(16,8,1)]
void main(uint3 id : SV_DispatchThreadID){
    if(id.x>=w||id.y>=h)return;
    outFrame[id.xy]=float4(display(frame.SampleLevel(linearClamp,(float2(id.xy)+.5)/float2(w,h),0).rgb),1);
}
