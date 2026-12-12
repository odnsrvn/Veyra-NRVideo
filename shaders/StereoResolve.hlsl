// Stereo 6/6: the colour of each eye pixel, packed full side-by-side.
// Covered pixels sample the picture at their winning shift (bilinear, so sub-pixel shifts
// stay smooth). Uncovered pixels are background the character hid: they continue the
// background beside the gap, taken from whichever neighbour is farther and mirrored into the
// gap, so the gap is never filled with the character's own edge.
#include "HdrColor.hlsli"
Texture2D<float4> frame : register(t0);
RWTexture2D<uint> zbuf : register(u0);
RWTexture2D<unorm float4> sbs : register(u1);
SamplerState linearClamp : register(s1);
cbuffer Constants : register(b0) {
    uint eyeW; uint eyeH; uint hdrMode; uint radius; // radius: widest possible gap, in pixels
    uint pad0; uint pad1; uint pad2; uint pad3;
};
float3 srgb(float3 c){return select(c<=.0031308,12.92*c,1.055*pow(max(c,0),1.0/2.4)-.055);}
float3 display(float3 c){
    if(hdrMode){if(hdrMode==2)c=HdrDecodePq(c);c=srgb(HdrProxy(c));}
    return saturate(c);
}
float shiftOf(uint v){return (float(v&0xffffu)-32768.0)/64.0;}
[numthreads(16,8,1)]
void main(uint3 id : SV_DispatchThreadID){
    if(id.x>=2*eyeW||id.y>=eyeH)return;
    const bool right=id.x>=eyeW;
    const int x=int(id.x-(right?eyeW:0));const uint base=right?eyeW:0;
    float xs=float(x);
    const uint v=zbuf[id.xy];
    if(v)xs+=shiftOf(v);
    else{
        uint l=0,r=0;int kl=0,kr=0;
        for(int k=1;k<=int(radius)&&(l==0||r==0);++k){
            if(l==0&&x-k>=0){l=zbuf[uint2(base+uint(x-k),id.y)];kl=k;}
            if(r==0&&x+k<int(eyeW)){r=zbuf[uint2(base+uint(x+k),id.y)];kr=k;}
        }
        // The farther side (lower priority) is the background; mirror it into the gap.
        const bool useLeft=l!=0&&(r==0||(l>>16)<(r>>16));
        if(useLeft)xs=float(x-kl)+shiftOf(l)-float(kl);
        else if(r!=0)xs=float(x+kr)+shiftOf(r)+float(kr);
    }
    const float2 uv=float2((xs+.5)/float(eyeW),(float(id.y)+.5)/float(eyeH));
    sbs[id.xy]=float4(display(frame.SampleLevel(linearClamp,uv,0).rgb),1);
}
