// Stereo 3/6: the depth map at model resolution (0 far .. 1 near).
//  - normalise with the steadied range from StereoStats
//  - blend with the previous map where the picture is still (no shimmer) and follow it where
//    it moves; never at depth edges, so an outline does not trail behind a moving character
//  - start fresh at scene cuts
// No dilation: the splat's depth test keeps silhouettes whole.
Texture2D<float> luma : register(t0);
Texture2D<float> lumaPrev : register(t1);
Texture2D<float> depthPrev : register(t2);
RWStructuredBuffer<float> inv : register(u0);
RWStructuredBuffer<float> state : register(u1);
RWTexture2D<float> depthOut : register(u2);
cbuffer Constants : register(b0) {
    uint depthW; uint depthH; float stillBlend; float movingBlend;
    float motionLow; float motionHigh; uint pad0; uint pad1;
};
float nearAt(int2 p,float lo,float scale){
    p=clamp(p,int2(0,0),int2(depthW-1,depthH-1));
    return saturate((inv[p.y*depthW+p.x]-lo)*scale);
}
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID){
    if(id.x>=depthW||id.y>=depthH)return;
    const float lo=state[0],scale=1.0/(state[1]-state[0]);
    const int2 p=int2(id.xy);
    const float near=nearAt(p,lo,scale);
    float lowest=1,highest=0,motion=0;
    [unroll]for(int y=-1;y<=1;++y)[unroll]for(int x=-1;x<=1;++x){
        const float n=nearAt(p+int2(x,y),lo,scale);
        lowest=min(lowest,n);highest=max(highest,n);
        const int2 q=clamp(p+int2(x,y),int2(0,0),int2(depthW-1,depthH-1));
        motion=max(motion,abs(luma[q]-lumaPrev[q]));
    }
    const float edge=smoothstep(.04,.12,highest-lowest);
    const float keep=state[4]>.5?0.0:lerp(stillBlend,movingBlend,smoothstep(motionLow,motionHigh,motion))*(1.0-edge);
    depthOut[id.xy]=lerp(near,depthPrev[id.xy],keep);
}
