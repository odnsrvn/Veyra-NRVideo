// Stereo: the colour of each eye pixel, packed full side-by-side.
// Covered pixels sample the picture at their winning shift (bilinear, so sub-pixel shifts
// stay smooth). Uncovered pixels are background the character hid. Where StereoMemory saw that
// background in an earlier frame, it is used as is (real pixels); otherwise the background
// beside the gap, from whichever neighbour is farther, is mirrored into the gap, so the gap is
// never filled with the character's own edge.
#include "HdrColor.hlsli"
Texture2D<float4> frame : register(t0);
Texture2D<float4> memColor : register(t1);   // display-encoded
Texture2D<float2> memDepth : register(t2);   // x depth, y age
RWTexture2D<uint> zbuf : register(u0);
RWTexture2D<unorm float4> sbs : register(u1);
SamplerState linearClamp : register(s1);
cbuffer Constants : register(b0) {
    uint eyeW; uint eyeH; uint hdrMode; uint radius; // radius: widest possible gap, in pixels
    uint useMemory; float maxAge; uint pad2; uint pad3;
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
        // The farther side (lower priority) is the background.
        const bool useLeft=l!=0&&(r==0||(l>>16)<(r>>16));
        const uint bg=useLeft?l:r;
        if(useMemory&&bg!=0){
            // The background continues at its own shift: remembered there, and still background?
            const float bgDepth=(float(bg>>16)-1.0)/65000.0;
            const float2 uv=float2((float(x)+shiftOf(bg)+.5)/float(eyeW),(float(id.y)+.5)/float(eyeH));
            const float2 m=memDepth.SampleLevel(linearClamp,uv,0);
            if(m.x<=bgDepth+.05&&m.y<maxAge&&all(uv>=0)&&all(uv<=1)){
                // Only if it still looks like the background beside the gap now: a fade, flash
                // or lighting change since it was seen makes it stale (white outlines in fades).
                const int kb=useLeft?-kl:kr;
                const float2 ub=float2((float(x+kb)+shiftOf(bg)+.5)/float(eyeW),uv.y);
                const float3 now=display(frame.SampleLevel(linearClamp,ub,0).rgb);
                const float3 mem=memColor.SampleLevel(linearClamp,uv,0).rgb;
                if(max(max(abs(mem.r-now.r),abs(mem.g-now.g)),abs(mem.b-now.b))<.12){sbs[id.xy]=float4(mem,1);return;}
            }
        }
        // Not seen before (or no longer matching): mirror the background beside the gap into it.
        if(useLeft)xs=float(x-kl)+shiftOf(l)-float(kl);
        else if(r!=0)xs=float(x+kr)+shiftOf(r)+float(kr);
    }
    const float2 uv=float2((xs+.5)/float(eyeW),(float(id.y)+.5)/float(eyeH));
    sbs[id.xy]=float4(display(frame.SampleLevel(linearClamp,uv,0).rgb),1);
}
