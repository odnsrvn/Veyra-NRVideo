// Stereo 4/4: synthesise both eyes and pack them full side-by-side into the shared output.
// Each eye is a backward warp by half the disparity: near things get crossed disparity
// (in front of the screen), far things uncrossed (behind it), the median depth sits on it.
// The source position is found by fixed-point iteration (x_src = x + side*shift(depth(x_src))),
// which keeps edges where the depth map puts them. Flat regions (HUD, minimap) get zero
// disparity with a soft edge, so they stay on the screen plane.
#include "HdrColor.hlsli"
Texture2D<float4> frame : register(t0);
Texture2D<float> depth : register(t1);
RWTexture2D<unorm float4> sbs : register(u0);
RWStructuredBuffer<float> state : register(u1);
SamplerState linearClamp : register(s1);
cbuffer Constants : register(b0) {
    uint eyeW; uint eyeH; uint hdrMode; uint swapEyes;
    float strength;      // total disparity range as a fraction of eye width (0.02 = 2%)
    float convergence;   // added to the scene median: + brings the scene forward
    float feather;       // soft edge of flat regions, in normalised units
    uint flatCount;
    float4 flat[4];      // normalised x, y, w, h
};
float3 srgb(float3 c){return select(c<=.0031308,12.92*c,1.055*pow(max(c,0),1.0/2.4)-.055);}
float3 display(float3 c){
    if(hdrMode){if(hdrMode==2)c=HdrDecodePq(c);c=srgb(HdrProxy(c));}
    return saturate(c);
}
float flatness(float2 uv){
    float m=0;
    for(uint i=0;i<flatCount;++i){
        const float2 d=max(flat[i].xy-uv,uv-(flat[i].xy+flat[i].zw)); // > 0 outside
        m=max(m,1.0-smoothstep(0.0,feather,max(d.x,d.y)));
    }
    return m;
}
float shiftAt(float x,float v,float side,float maxShift,float screen){
    const float2 uv=float2((x+.5)/eyeW,v);
    const float d=lerp(depth.SampleLevel(linearClamp,uv,0),screen,flatness(uv));
    return side*maxShift*(d-screen);
}
[numthreads(16,8,1)]
void main(uint3 id : SV_DispatchThreadID){
    if(id.x>=2*eyeW||id.y>=eyeH)return;
    const bool right=id.x>=eyeW;
    const float x=float(id.x-(right?eyeW:0)),v=(id.y+.5)/eyeH;
    const float side=(right!=(swapEyes!=0))?1.0:-1.0;
    const float maxShift=strength*eyeW*.5,screen=saturate(state[2]+convergence);
    float xs=x+shiftAt(x,v,side,maxShift,screen);
    [unroll]for(int i=0;i<4;++i)xs=x+shiftAt(xs,v,side,maxShift,screen);
    sbs[id.xy]=float4(display(frame.SampleLevel(linearClamp,float2((xs+.5)/eyeW,v),0).rgb),1);
}
