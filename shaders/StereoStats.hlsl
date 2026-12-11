// Stereo 2/4: robust range of the model's relative inverse depth, steadied over time.
// One group. Percentiles (2nd, 50th, 98th) instead of min/max so a few outliers cannot
// flatten the scene; the range eases between frames (no "breathing"), except at scene cuts.
// state: [0] near-range low  [1] high  [2] median (0..1)  [3] mean luma  [4] cut  [5] valid
Texture2D<float> luma : register(t0);
RWStructuredBuffer<float> inv : register(u0);
RWStructuredBuffer<float> state : register(u1);
cbuffer Constants : register(b0) {
    uint depthW; uint depthH; float rangeEase; float medianEase;
    float cutLuma; uint pad0; uint pad1; uint pad2;
};
groupshared float gMin[1024],gMax[1024],gSum[1024];
groupshared uint hist[256];
[numthreads(1024,1,1)]
void main(uint gi : SV_GroupIndex){
    const uint n=depthW*depthH;
    float mn=1e30,mx=-1e30,sum=0;
    for(uint i=gi;i<n;i+=1024){const float v=inv[i];mn=min(mn,v);mx=max(mx,v);sum+=luma[uint2(i%depthW,i/depthW)];}
    gMin[gi]=mn;gMax[gi]=mx;gSum[gi]=sum;
    if(gi<256)hist[gi]=0;
    GroupMemoryBarrierWithGroupSync();
    for(uint s=512;s>0;s>>=1){
        if(gi<s){gMin[gi]=min(gMin[gi],gMin[gi+s]);gMax[gi]=max(gMax[gi],gMax[gi+s]);gSum[gi]+=gSum[gi+s];}
        GroupMemoryBarrierWithGroupSync();
    }
    mn=gMin[0];mx=gMax[0];
    const float span=max(mx-mn,1e-6);
    for(uint j=gi;j<n;j+=1024)InterlockedAdd(hist[min(uint((inv[j]-mn)/span*256.0),255u)],1);
    GroupMemoryBarrierWithGroupSync();
    if(gi!=0)return;
    const uint want[3]={n*2/100,n/2,n*98/100};
    float pct[3]={mn,mn,mx};uint seen=0,k=0;
    for(uint b=0;b<256&&k<3;++b){seen+=hist[b];while(k<3&&seen>want[k]){pct[k]=mn+(b+.5)/256.0*span;++k;}}
    const float meanLuma=gSum[0]/float(n);
    const bool cut=state[5]<.5||abs(meanLuma-state[3])>cutLuma;
    const float a=cut?1.0:rangeEase;
    const float lo=lerp(state[0],pct[0],a),hi=max(lerp(state[1],pct[2],a),lo+1e-4);
    state[0]=lo;state[1]=hi;
    state[2]=lerp(state[2],saturate((pct[1]-lo)/(hi-lo)),cut?1.0:medianEase);
    state[3]=meanLuma;state[4]=cut?1:0;state[5]=1;
}
