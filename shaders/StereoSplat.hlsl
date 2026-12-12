// Stereo 5/6: forward warp with a depth test. Each source pixel goes to where it lands in
// each eye; where several land on one pixel the nearest wins (InterlockedMax on
// depth << 16 | shift), so a character always covers the background cleanly. Pixels nothing
// lands on stay 0: background the character hid, filled by StereoResolve.
// Shift convention (source = eye pixel + shift): near things get crossed disparity (in front
// of the screen), far things uncrossed (behind it), the median depth sits on the screen.
// Flat regions (HUD, minimap) get zero shift and win over everything, so they stay on top.
#include "HdrColor.hlsli"
Texture2D<float> depthFull : register(t0);
Texture2D<float4> frame : register(t1);
RWTexture2D<uint> zbuf : register(u0);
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
float3 colorAt(uint2 p){
    float3 c=frame.SampleLevel(linearClamp,(float2(p)+.5)/float2(eyeW,eyeH),0).rgb; // the frame may be larger than an eye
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
[numthreads(16,8,1)]
void main(uint3 id : SV_DispatchThreadID){
    if(id.x>=2*eyeW||id.y>=eyeH)return;
    const bool right=id.x>=eyeW;
    const uint x=id.x-(right?eyeW:0),base=right?eyeW:0;
    const float side=(right!=(swapEyes!=0))?1.0:-1.0;
    const float2 uv=(float2(x,id.y)+.5)/float2(eyeW,eyeH);
    const float screen=saturate(state[2]+convergence),flat=flatness(uv);
    // On a steep depth edge, take the near or the far side's depth, never one in between:
    // in-between pixels would land in the uncovered gap as specks ("flying pixels"). The side
    // is the one whose colour this pixel matches, so skin stays with the face.
    float raw=depthFull[uint2(x,id.y)];
    const uint2 pa=uint2(max(int(x)-3,0),id.y),pb=uint2(min(x+3,eyeW-1),id.y);
    const float a=depthFull[pa],b=depthFull[pb];
    // The background's first pixels beside the edge still carry the character's soft edge
    // colour: leave them out, so the gap fill continues cleaner background from further out
    // instead of leaving a faint outline floating in the background.
    if(abs(a-b)>.06){
        const float3 c=colorAt(uint2(x,id.y)),ca=colorAt(pa)-c,cb=colorAt(pb)-c;
        const float ea=dot(ca,ca),eb=dot(cb,cb);
        raw=abs(ea-eb)>.002?(ea<eb?a:b):(abs(raw-a)<abs(raw-b)?a:b); // colour first, depth if unsure
        if(raw==min(a,b)&&flat<.5)return; // HUD regions keep every pixel
    }
    const float d=lerp(raw,screen,flat);
    const float shift=side*strength*eyeW*.5*(d-screen);
    const uint priority=flat>.5?65535u:1u+uint(saturate(d)*65000.0);
    const uint packed=(priority<<16)|uint(clamp(round(shift*64.0)+32768.0,0.0,65535.0));
    // Cover both pixels around the landing point, so stretched surfaces leave no cracks.
    const int x0=int(floor(float(x)-shift));
    [unroll]for(int k=0;k<2;++k){
        const int t=x0+k;
        if(t>=0&&t<int(eyeW))InterlockedMax(zbuf[uint2(base+uint(t),id.y)],packed);
    }
}
