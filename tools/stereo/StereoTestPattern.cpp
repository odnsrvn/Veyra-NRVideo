// Phase 0 bench for the Veyra 3D fork: publishes a full side-by-side test pattern through the
// same shared textures and fence as StereoCapture, so Sunshine (capture = veyra), the virtual
// display and the headset can be checked without Veyra or a capture card.
//
// In the headset you should see: "L" in the left eye only and "R" in the right eye only, a
// grid on the screen plane, a running frame counter, a NEAR square floating in front of the
// screen and a FAR square behind it. If NEAR is behind, the eyes are swapped.
//
// usage: veyra_stereo_testpattern [eye_width eye_height [fps]]   (default 2560 1440 60)
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
constexpr const wchar_t* kNames[3]={L"VeyraStereoFrame0",L"VeyraStereoFrame1",L"VeyraStereoFrame2"};
constexpr const wchar_t* kFence=L"VeyraStereoFence";

// 5x7 glyphs, one row per byte (low 5 bits, MSB on the left).
const uint8_t* glyph(char c){
    static const uint8_t digits[10][7]={
        {14,17,19,21,25,17,14},{4,12,4,4,4,4,14},{14,17,1,2,4,8,31},{31,2,4,2,1,17,14},{2,6,10,18,31,2,2},
        {31,16,30,1,1,17,14},{6,8,16,30,17,17,14},{31,1,2,4,8,8,8},{14,17,17,14,17,17,14},{14,17,17,15,1,2,12}};
    static const uint8_t L[7]={16,16,16,16,16,16,31},R[7]={30,17,17,30,20,18,17},N[7]={17,25,21,19,17,17,17},
        E[7]={31,16,16,30,16,16,31},A[7]={14,17,17,31,17,17,17},F[7]={31,16,16,30,16,16,16},blank[7]{};
    if(c>='0'&&c<='9')return digits[c-'0'];
    switch(c){case 'L':return L;case 'R':return R;case 'N':return N;case 'E':return E;case 'A':return A;case 'F':return F;default:return blank;}
}

struct Canvas {
    uint32_t w,h;std::vector<uint32_t> px; // RGBA8, little-endian 0xAABBGGRR
    void fill(int x,int y,int fw,int fh,uint32_t c){
        for(int j=std::max(y,0);j<std::min<int>(y+fh,int(h));++j)for(int i=std::max(x,0);i<std::min<int>(x+fw,int(w));++i)px[size_t(j)*w+i]=c;
    }
    void text(int x,int y,const std::string& s,int scale,uint32_t c){
        for(char ch:s){const uint8_t* g=glyph(ch);
            for(int r=0;r<7;++r)for(int b=0;b<5;++b)if(g[r]&(16>>b))fill(x+b*scale,y+r*scale,scale,scale,c);
            x+=6*scale;}
    }
};

// One eye. side = -1 left, +1 right. Crossed disparity (near) moves the left eye's copy right.
void drawEye(Canvas& c,int x0,int eyeW,int eyeH,int side){
    const uint32_t bg=side<0?0xFF301818u:0xFF181830u;      // dark red tint left, dark blue right
    c.fill(x0,0,eyeW,eyeH,bg);
    for(int x=0;x<eyeW;x+=eyeW/16)c.fill(x0+x,0,2,eyeH,0xFF606060u);   // grid on the screen plane
    for(int y=0;y<eyeH;y+=eyeH/9)c.fill(x0,y,eyeW,2,0xFF606060u);
    const int s=eyeH/60;
    c.text(x0+eyeW/2-3*s*2,eyeH/12,side<0?"L":"R",s*2,0xFFFFFFFFu);
    const int d=eyeW/100;                                   // 1% of width per eye: clearly visible
    const int sq=eyeH/5;
    c.fill(x0+eyeW/3-sq/2-side*d,eyeH/2-sq/2,sq,sq,0xFF20E0E0u);   // NEAR: crossed
    c.text(x0+eyeW/3-sq/2-side*d+s,eyeH/2+sq/2+s,"NEAR",s,0xFF20E0E0u);
    c.fill(x0+2*eyeW/3-sq/2+side*d,eyeH/2-sq/2,sq,sq,0xFFE08020u); // FAR: uncrossed
    c.text(x0+2*eyeW/3-sq/2+side*d+s,eyeH/2+sq/2+s,"FAR",s,0xFFE08020u);
}
}

int main(int argc,char** argv){
    const uint32_t eyeW=argc>2?uint32_t(atoi(argv[1])):2560,eyeH=argc>2?uint32_t(atoi(argv[2])):1440;
    const uint32_t fps=argc>3?uint32_t(atoi(argv[3])):60;
    ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> context;
    if(FAILED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context))){
        std::puts("no D3D11 device");return 1;
    }
    ComPtr<ID3D11Device5> device5;ComPtr<ID3D11DeviceContext4> context4;
    device.As(&device5);context.As(&context4);
    ComPtr<ID3D11Fence> fence;HANDLE fenceHandle=nullptr;
    if(!device5||!context4||FAILED(device5->CreateFence(0,D3D11_FENCE_FLAG_SHARED,IID_PPV_ARGS(&fence)))||
       FAILED(fence->CreateSharedHandle(nullptr,GENERIC_ALL,kFence,&fenceHandle))){
        std::puts("cannot create the shared fence (is Veyra's 3D output already running?)");return 1;
    }
    D3D11_TEXTURE2D_DESC td{};td.Width=2*eyeW;td.Height=eyeH;td.MipLevels=1;td.ArraySize=1;td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count=1;td.Usage=D3D11_USAGE_DEFAULT;td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags=D3D11_RESOURCE_MISC_SHARED|D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    std::array<ComPtr<ID3D11Texture2D>,3> frames;std::array<HANDLE,3> handles{};
    for(int i=0;i<3;++i){
        ComPtr<IDXGIResource1> r;
        if(FAILED(device->CreateTexture2D(&td,nullptr,&frames[i]))||FAILED(frames[i].As(&r))||
           FAILED(r->CreateSharedHandle(nullptr,DXGI_SHARED_RESOURCE_READ|DXGI_SHARED_RESOURCE_WRITE,kNames[i],&handles[i]))){
            std::puts("cannot create the shared textures");return 1;
        }
    }
    Canvas base{2*eyeW,eyeH,std::vector<uint32_t>(size_t(2*eyeW)*eyeH)};
    drawEye(base,0,int(eyeW),int(eyeH),-1);
    drawEye(base,int(eyeW),int(eyeW),int(eyeH),+1);
    std::printf("publishing %ux%u full SBS at %u fps; Ctrl+C to stop\n",2*eyeW,eyeH,fps);

    HANDLE timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS);
    LARGE_INTEGER freq,start,now;QueryPerformanceFrequency(&freq);QueryPerformanceCounter(&start);
    Canvas frame=base;const int s=int(eyeH)/60;
    for(uint64_t n=1;;++n){
        // Counter at the same place in both eyes: zero disparity, on the screen plane.
        const std::string count=std::to_string(n);
        for(uint32_t eye=0;eye<2;++eye){
            const int x=int(eye*eyeW+eyeW/2)-int(count.size())*3*s,y=int(eyeH)-12*s;
            frame.fill(x-s,y-s,int(count.size())*6*s+2*s,9*s,0xFF000000u);
            frame.text(x,y,count,s,0xFFFFFFFFu);
        }
        context->UpdateSubresource(frames[n%3].Get(),0,nullptr,frame.px.data(),2*eyeW*4,0);
        context4->Signal(fence.Get(),n);
        context->Flush();
        // Pace to fps from the start time, so drift never accumulates.
        QueryPerformanceCounter(&now);
        const double due=double(n)/fps,elapsed=double(now.QuadPart-start.QuadPart)/double(freq.QuadPart);
        if(due>elapsed){LARGE_INTEGER t;t.QuadPart=-LONGLONG((due-elapsed)*1e7);SetWaitableTimer(timer,&t,0,nullptr,nullptr,FALSE);WaitForSingleObject(timer,1000);}
        if(n%(fps*10)==0)std::printf("frame %llu\n",(unsigned long long)n);
    }
}
