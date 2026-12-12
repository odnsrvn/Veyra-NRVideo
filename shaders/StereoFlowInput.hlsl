// Stereo: the frame at half eye resolution in BGRA, the current input of the NVIDIA optical flow
// that moves StereoMemory's background along with the picture.
#include "HdrColor.hlsli"
Texture2D<float4> frame : register(t0);
RWTexture2D<unorm float4> flowIn : register(u0);   // B8G8R8A8_UNORM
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
    const float2 px=1.0/float2(w,h);
    const float2 uv=(float2(id.xy)+.5)*px;
    float3 c=0;   // 2x2 taps inside the footprint, so the downscale does not alias
    [unroll]for(int y=0;y<2;++y)[unroll]for(int x=0;x<2;++x)
        c+=frame.SampleLevel(linearClamp,uv+(float2(x,y)-.5)*.5*px,0).rgb;
    flowIn[id.xy]=float4(display(c*.25),1);
}
