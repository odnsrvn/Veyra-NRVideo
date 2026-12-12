// Stereo: how the BACKGROUND moved since the previous frame, at optical-flow grid resolution,
// in eye pixels, pointing current -> previous. Behind a character the flow measures the
// character, not what is hidden behind it, so wherever something stands in front of its
// surroundings the flow is replaced by the nearest background flow around it.
Texture2D<int2> flow : register(t0);       // NVOF SHORT2, S10.5, flow-input pixels, current -> previous
Texture2D<float> depth : register(t1);     // model resolution, 0 far .. 1 near
RWTexture2D<float2> bgFlow : register(u0); // grid resolution, eye pixels
SamplerState linearClamp : register(s1);
cbuffer Constants : register(b0) {
    uint gridW; uint gridH; float scale; float pad0;  // scale: flow-input pixels -> eye pixels
    uint depthW; uint depthH; uint pad1; uint pad2;
};
float depthAt(int2 g){
    return depth.SampleLevel(linearClamp,(float2(clamp(g,int2(0,0),int2(gridW-1,gridH-1)))+.5)/float2(gridW,gridH),0);
}
// In front of its surroundings: nearer than the farthest thing within ~6% of the width.
bool foreground(int2 g){
    const float d=depthAt(g);
    float far=d;
    const int r=max(1,int(gridW)/32);
    [unroll]for(int y=-2;y<=2;++y)[unroll]for(int x=-2;x<=2;++x)far=min(far,depthAt(g+int2(x,y)*r));
    return d-far>.08;
}
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID){
    if(id.x>=gridW||id.y>=gridH)return;
    const int2 g=int2(id.xy);
    if(!foreground(g)){bgFlow[id.xy]=float2(flow[g])/32.0*scale;return;}
    // Nearest background ring around this point: rings of growing radius, eight directions.
    static const float radii[8]={1,2,3,5,8,12,18,27};
    static const int2 dirs[8]={int2(1,0),int2(-1,0),int2(0,1),int2(0,-1),int2(1,1),int2(-1,1),int2(1,-1),int2(-1,-1)};
    float2 sum=0;float n=0;
    for(uint k=0;k<8&&n==0;++k)for(uint j=0;j<8;++j){
        const int2 q=clamp(g+int2(dirs[j]*radii[k]*max(1.0,float(gridW)/160.0)),int2(0,0),int2(gridW-1,gridH-1));
        if(!foreground(q)){sum+=float2(flow[q]);n+=1;}
    }
    bgFlow[id.xy]=n>0?sum/n/32.0*scale:float2(flow[g])/32.0*scale;
}
