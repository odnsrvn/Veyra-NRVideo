// Stereo: background memory in picture space at eye resolution. Each frame the previous memory
// moves with the background (StereoMotion), then every pixel where the picture shows the same
// depth or farther overwrites it; where something nearer now stands in front, the remembered
// background behind it is kept (and ages). StereoResolve fills uncovered gaps from this with
// real background seen earlier instead of inventing it.
#include "HdrColor.hlsli"
Texture2D<float4> frame : register(t0);
Texture2D<float> depthFull : register(t1);    // eye resolution, 0 far .. 1 near
Texture2D<float2> bgFlow : register(t2);      // grid resolution, eye pixels, current -> previous
Texture2D<float4> memColorPrev : register(t3);
Texture2D<float2> memDepthPrev : register(t4); // x depth, y age in frames
RWTexture2D<unorm float4> memColor : register(u0);
RWTexture2D<float2> memDepth : register(u1);
RWStructuredBuffer<float> state : register(u2);
SamplerState linearClamp : register(s1);
cbuffer Constants : register(b0) {
    uint eyeW; uint eyeH; uint hdrMode; uint reset;
    float maxAge; uint pad0; uint pad1; uint pad2;
};
float3 srgb(float3 c){return select(c<=.0031308,12.92*c,1.055*pow(max(c,0),1.0/2.4)-.055);}
float3 display(float3 c){
    if(hdrMode){if(hdrMode==2)c=HdrDecodePq(c);c=srgb(HdrProxy(c));}
    return saturate(c);
}
[numthreads(16,8,1)]
void main(uint3 id : SV_DispatchThreadID){
    if(id.x>=eyeW||id.y>=eyeH)return;
    const float2 size=float2(eyeW,eyeH),uv=(float2(id.xy)+.5)/size;
    const float3 c=display(frame.SampleLevel(linearClamp,uv,0).rgb);
    const float d=depthFull[id.xy];
    const float2 q=uv+bgFlow.SampleLevel(linearClamp,uv,0)/size;   // where it was last frame
    const bool fresh=reset||state[4]>.5||any(q<0)||any(q>1);
    if(!fresh){
        const float2 m=memDepthPrev.SampleLevel(linearClamp,q,0);
        // Something nearer now stands where remembered background was: keep remembering it.
        if(d>m.x+.05&&m.y+1<maxAge){
            memColor[id.xy]=memColorPrev.SampleLevel(linearClamp,q,0);
            memDepth[id.xy]=float2(m.x,m.y+1);
            return;
        }
    }
    memColor[id.xy]=float4(c,1);
    memDepth[id.xy]=float2(d,0);
}
