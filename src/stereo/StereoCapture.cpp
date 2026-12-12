// Veyra 3D fork: live 2D -> stereo 3D for streaming. See StereoCapture.h and docs/STEREO_FORK.md.
#include "veyra/stereo/StereoCapture.h"
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/Log.h"
#include "veyra/ngx/NvOfSession.h"
#include "SunshineHost.h"
#include <DirectML.h>
#include <dml_provider_factory.h>
#include <onnxruntime_c_api.h>
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace veyra::stereo {
namespace {
using Microsoft::WRL::ComPtr;
using pipeline::ComputePass;

constexpr unsigned kSlots=3;   // frames in flight between the presenter and the stereo queue
constexpr unsigned kOut=3;     // shared output textures (Sunshine reads frame n from n % 3)
constexpr const wchar_t* kOutNames[kOut]={L"VeyraStereoFrame0",L"VeyraStereoFrame1",L"VeyraStereoFrame2"};
constexpr const wchar_t* kFenceName=L"VeyraStereoFence";
// Depth Anything 3 Mono Large (Apache-2.0), fp16, exported at its native 504x280 by
// tools/stereo/export_da3mono.py: inverse depth out, same interface as V2 Small before it.
constexpr const wchar_t* kModel=L"depth_anything_v3_mono_large_fp16_504x280.onnx";

std::filesystem::path exeDir(){
    wchar_t path[32768]{};GetModuleFileNameW(nullptr,path,32768);return std::filesystem::path(path).parent_path();
}
std::string narrow(const std::wstring& w){
    std::string s(size_t(WideCharToMultiByte(CP_UTF8,0,w.data(),int(w.size()),nullptr,0,nullptr,nullptr)),'\0');
    if(!s.empty())WideCharToMultiByte(CP_UTF8,0,w.data(),int(w.size()),s.data(),int(s.size()),nullptr,nullptr);
    return s;
}

// ONNX Runtime and DirectML, loaded once from beside the executable (same versions as RIFE).
struct Ort {
    const OrtApi* api=nullptr;
    const OrtDmlApi* dml=nullptr;
    OrtEnv* env=nullptr;
    HRESULT(WINAPI* createDml)(ID3D12Device*,DML_CREATE_DEVICE_FLAGS,REFIID,void**)=nullptr;
    std::string error;
    bool check(OrtStatus* s,const char* what){
        if(!s)return true;
        error=std::format("{}: {}",what,api->GetErrorMessage(s));api->ReleaseStatus(s);return false;
    }
    Ort(){
        const auto dir=exeDir();
        HMODULE dmlDll=LoadLibraryExW((dir/L"DirectML.dll").c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);
        HMODULE ortDll=LoadLibraryExW((dir/L"onnxruntime.dll").c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);
        if(!dmlDll||!ortDll){error="DirectML.dll or onnxruntime.dll is missing beside the executable";return;}
        createDml=reinterpret_cast<decltype(createDml)>(GetProcAddress(dmlDll,"DMLCreateDevice"));
        auto base=reinterpret_cast<const OrtApiBase*(ORT_API_CALL*)()>(GetProcAddress(ortDll,"OrtGetApiBase"));
        if(!createDml||!base||!(api=base()->GetApi(ORT_API_VERSION))){api=nullptr;error="DirectML or ONNX Runtime is too old";return;}
        if(!check(api->GetExecutionProviderApi("DML",ORT_API_VERSION,reinterpret_cast<const void**>(&dml)),"DML provider")||
           !check(api->CreateEnv(ORT_LOGGING_LEVEL_WARNING,"veyra-stereo",&env),"CreateEnv"))api=nullptr;
    }
    static Ort& get(){static Ort o;return o;}
};

ComPtr<ID3D12Resource> makeBuffer(ID3D12Device* d,uint64_t bytes){
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=(bytes+255)&~255ull;
    rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> r;
    d->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(&r));
    return r;
}
void bufferUav(ID3D12Device* d,ID3D12Resource* r,UINT floats,D3D12_CPU_DESCRIPTOR_HANDLE h){
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};u.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements=floats;u.Buffer.StructureByteStride=4;d->CreateUnorderedAccessView(r,nullptr,&u,h);
}

struct Slot {
    ComPtr<ID3D12Resource> color;           // copy of the presented frame
    ComPtr<ID3D12CommandAllocator> alloc;   // the stereo queue's commands for this frame
    DXGI_FORMAT format=DXGI_FORMAT_UNKNOWN;
    uint32_t width=0,height=0,hdrMode=0;
    std::atomic<int> stage{0};              // 0 free, 1 recorded, 2 queued, 3 on the GPU
    uint64_t done=0;                        // own-fence value that frees it
};
struct Job {unsigned slot;ComPtr<ID3D12Fence> fence;uint64_t value;};

// Everything on the stereo queue; built and used by the worker thread only.
struct Gpu {
    // First member, so it is destroyed last: NVOF must outlive the textures registered with it.
    std::unique_ptr<ngx::NvOfSession> nvof;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> shared;
    std::array<ComPtr<ID3D12Resource>,kOut> out;
    std::array<HANDLE,kOut+1> handles{};
    ComPtr<ID3D12Resource> tensorIn,tensorOut,state,luma,lumaPrev,guide,depth,depthPrev,depthFull,zbuf,sbs;
    ComPtr<ID3D12QueryHeap> timer;ComPtr<ID3D12Resource> timerRead;double tickMs=0;
    ComputePass prep,stats,depthPass,upsample,splat,resolve,flowInput,motion,memory,flat;
    bool mode2d=false;   // the picture passes straight through (no depth model, flow or warp)
    // Background memory (fills uncovered gaps with background seen earlier): our own NVIDIA
    // optical flow between the frames this stage processes, at half eye resolution.
    ComPtr<ID3D12Resource> flowA,flowB,flowRaw,flowCost,bgFlow;
    std::array<ComPtr<ID3D12Resource>,2> memColor,memDepth;
    ComPtr<ID3D12Fence> flowInFence,flowOutFence;uint64_t flowInValue=0,flowFrames=0;
    uint32_t flowW=0,flowH=0,gridW=0,gridH=0;
    bool flowOn=false;
    pipeline::StateTracker states;
    ComPtr<IDMLDevice> dml;
    OrtSession* session=nullptr;OrtIoBinding* binding=nullptr;OrtRunOptions* run=nullptr;OrtMemoryInfo* mem=nullptr;
    OrtValue* in=nullptr;OrtValue* outValue=nullptr;void* inAlloc=nullptr;void* outAlloc=nullptr;
    uint32_t eyeW=0,eyeH=0,depthW=0,depthH=0;
    uint64_t frame=0;
    ~Gpu(){
        if(nvof&&nvof->initialized()){Status st=Status::Ok;nvof->unregisterAll(st);} // before the textures go
        auto& o=Ort::get();if(!o.api)return;
        if(binding)o.api->ReleaseIoBinding(binding);
        if(in)o.api->ReleaseValue(in);
        if(outValue)o.api->ReleaseValue(outValue);
        if(inAlloc)o.dml->FreeGPUAllocation(inAlloc);
        if(outAlloc)o.dml->FreeGPUAllocation(outAlloc);
        if(session)o.api->ReleaseSession(session);
        if(run)o.api->ReleaseRunOptions(run);
        if(mem)o.api->ReleaseMemoryInfo(mem);
        for(HANDLE h:handles)if(h)CloseHandle(h);
    }
};
} // namespace

struct StereoCapture::State {
    std::mutex control;
    StereoSettings settings;
    std::atomic<bool> armed{false},failed{false};
    std::atomic<uint64_t> frames{0},dropped{0};
    std::atomic<double> gpuMs{0};
    mutable std::mutex textMutex;std::wstring error;
    SunshineHost sunshine;
    // Engine thread (record/submitted/discarded).
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> own;  // signalled by the stereo queue as frames finish
    std::array<Slot,kSlots> slots;
    int pending=-1;
    std::atomic<uint32_t> periodUs{0};             // minimum time between accepted frames (0 = every frame)
    std::chrono::steady_clock::time_point lastAccepted{};
    // Hand-off to the worker.
    std::mutex jobMutex;std::condition_variable jobWake;std::deque<Job> jobs;bool shutdown=false;
    std::thread worker;
    std::unique_ptr<Gpu> gpu;uint64_t ownValue=0; // worker only

    void fail(const std::wstring& why,const std::string& detail){
        {std::lock_guard lock(textMutex);error=why;}
        if(!failed.exchange(true))log::error("stereo",detail);
        armed=false;
    }
    bool slotFree(Slot& s){
        if(s.stage==0)return true;
        if(s.stage==3&&own->GetCompletedValue()>=s.done){s.stage=0;return true;}
        return false;
    }
    bool build(Gpu& g,const StereoSettings& cfg);
    bool process(Gpu& g,const Job& job,const StereoSettings& cfg);
    void runWorker();
};

bool StereoCapture::State::build(Gpu& g,const StereoSettings& cfg){
    auto& o=Ort::get();
    if(!o.api){fail(L"3D: ONNX Runtime/DirectML not found",o.error);return false;}
    ID3D12Device* d=device.Get();
    g.eyeW=cfg.eyeWidth;g.eyeH=cfg.eyeHeight;g.depthW=cfg.depthWidth/14*14;g.depthH=cfg.depthHeight/14*14;
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if(FAILED(d->CreateCommandQueue(&qd,IID_PPV_ARGS(&g.queue)))||
       FAILED(d->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,slots[0].alloc.Get(),nullptr,IID_PPV_ARGS(&g.list)))){
        fail(L"3D: GPU queue could not be created","queue/list creation failed");return false;
    }
    g.list->Close();
    // Outputs Sunshine opens by name. Sunshine is stopped first: it holds the old names open.
    sunshine.stop();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};td.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;td.Width=(cfg.mode2d?1:2)*g.eyeW;td.Height=g.eyeH;
    td.DepthOrArraySize=1;td.MipLevels=1;td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;td.SampleDesc.Count=1;
    // Render-target only: D3D11 (Sunshine) will not open shared textures that are UAV-capable on
    // some drivers (AMD), so the last pass writes a private texture that is then copied in.
    td.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    bool ok=SUCCEEDED(d->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&g.shared)))&&
            SUCCEEDED(d->CreateSharedHandle(g.shared.Get(),nullptr,GENERIC_ALL,kFenceName,&g.handles[kOut]));
    for(unsigned i=0;ok&&i<kOut;++i)
        ok=SUCCEEDED(d->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_SHARED,&td,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&g.out[i])))&&
           SUCCEEDED(d->CreateSharedHandle(g.out[i].Get(),nullptr,GENERIC_ALL,kOutNames[i],&g.handles[i]));
    if(!ok){fail(L"3D: shared output could not be created (another Veyra running?)","shared textures/fence failed");return false;}
    // GPU time of each frame's work.
    auto makeTimer=[&]{
        D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,2*kSlots};
        uint64_t freq=0;
        if(SUCCEEDED(d->CreateQueryHeap(&qh,IID_PPV_ARGS(&g.timer)))&&SUCCEEDED(g.queue->GetTimestampFrequency(&freq))&&freq){
            D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
            D3D12_RESOURCE_DESC bd{};bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;bd.Width=16*kSlots;bd.Height=1;
            bd.DepthOrArraySize=1;bd.MipLevels=1;bd.SampleDesc.Count=1;bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            d->CreateCommittedResource(&rb,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&g.timerRead));
            g.tickMs=1000.0/double(freq);
        }
    };
    // 2D: one pass from the picture into the output's format; nothing else is needed.
    if(cfg.mode2d){
        g.mode2d=true;
        g.sbs=pipeline::makeTexture(d,g.eyeW,g.eyeH,DXGI_FORMAT_R8G8B8A8_UNORM,true);
        std::vector<uint8_t> cs;
        if(!g.sbs||!g.flat.loadShader("StereoFlat.dxil",cs)||!g.flat.create(d,cs,kSlots*2,1,1,8,0,true)){
            fail(L"2D: shader or texture missing","StereoFlat.dxil or output texture failed");return false;
        }
        makeTimer();
        std::wstring why;
        if(!sunshine.start(why))log::warn("stereo",narrow(why));
        log::info("stereo",std::format("ready (2D): out {}x{} on own queue; shared {}",g.eyeW,g.eyeH,narrow(kFenceName)));
        return true;
    }
    // Working textures and buffers.
    const uint32_t plane=g.depthW*g.depthH;
    g.tensorIn=makeBuffer(d,uint64_t(plane)*12);g.tensorOut=makeBuffer(d,uint64_t(plane)*4);g.state=makeBuffer(d,256);
    g.luma=pipeline::makeTexture(d,g.depthW,g.depthH,DXGI_FORMAT_R16_FLOAT,true);
    g.lumaPrev=pipeline::makeTexture(d,g.depthW,g.depthH,DXGI_FORMAT_R16_FLOAT,true);
    g.depth=pipeline::makeTexture(d,g.depthW,g.depthH,DXGI_FORMAT_R16_FLOAT,true);
    g.depthPrev=pipeline::makeTexture(d,g.depthW,g.depthH,DXGI_FORMAT_R16_FLOAT,true);
    g.guide=pipeline::makeTexture(d,g.depthW,g.depthH,DXGI_FORMAT_R8G8B8A8_UNORM,true);
    g.depthFull=pipeline::makeTexture(d,g.eyeW,g.eyeH,DXGI_FORMAT_R16_FLOAT,true);
    g.zbuf=pipeline::makeTexture(d,2*g.eyeW,g.eyeH,DXGI_FORMAT_R32_UINT,true);
    g.sbs=pipeline::makeTexture(d,2*g.eyeW,g.eyeH,DXGI_FORMAT_R8G8B8A8_UNORM,true);
    for(auto* r:{g.tensorIn.Get(),g.tensorOut.Get(),g.state.Get()})g.states.set(r,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // Shaders: per slot one block of descriptors (SRVs then UAVs).
    std::vector<uint8_t> cs;
    auto pass=[&](ComputePass& p,const char* file,UINT srv,UINT uav,UINT constants){
        return p.loadShader(file,cs)&&p.create(d,cs,kSlots*(srv+uav),srv,uav,constants,0,true);
    };
    if(!pass(g.prep,"StereoPrep.dxil",1,3,8)||!pass(g.stats,"StereoStats.dxil",1,2,8)||
       !pass(g.depthPass,"StereoDepth.dxil",3,3,8)||!pass(g.upsample,"StereoUpsample.dxil",3,2,8)||
       !pass(g.splat,"StereoSplat.dxil",1,2,24)||!pass(g.resolve,"StereoResolve.dxil",3,2,8)||
       !pass(g.flowInput,"StereoFlowInput.dxil",1,1,8)||!pass(g.motion,"StereoMotion.dxil",2,1,8)||
       !pass(g.memory,"StereoMemory.dxil",5,3,8)){
        fail(L"3D: shaders missing",std::format("stereo shaders failed to load from {}",narrow(runtime::shaderDirectory().wstring())));return false;
    }
    // Background memory. Without NVIDIA optical flow, gaps keep the mirrored fill.
    g.flowW=g.eyeW/2&~1u;g.flowH=g.eyeH/2&~1u;
    for(auto& t:g.memColor)t=pipeline::makeTexture(d,g.eyeW,g.eyeH,DXGI_FORMAT_R8G8B8A8_UNORM,true);
    for(auto& t:g.memDepth)t=pipeline::makeTexture(d,g.eyeW,g.eyeH,DXGI_FORMAT_R16G16_FLOAT,true);
    {
        Status st=Status::Ok;
        g.nvof=std::make_unique<ngx::NvOfSession>();
        g.flowA=pipeline::makeTexture(d,g.flowW,g.flowH,DXGI_FORMAT_B8G8R8A8_UNORM,true);
        g.flowB=pipeline::makeTexture(d,g.flowW,g.flowH,DXGI_FORMAT_B8G8R8A8_UNORM,true);
        if(g.nvof->prepare(d,g.flowW,g.flowH,4,st,true)){
            g.gridW=g.nvof->gridWidth();g.gridH=g.nvof->gridHeight();
            g.flowRaw=pipeline::makeTexture(d,g.gridW,g.gridH,DXGI_FORMAT_R16G16_SINT,false);
            g.flowCost=pipeline::makeTexture(d,g.gridW,g.gridH,DXGI_FORMAT_R8_UINT,false);
            g.bgFlow=pipeline::makeTexture(d,g.gridW,g.gridH,DXGI_FORMAT_R16G16_FLOAT,true);
            ngx::NvOfSession::Desc nd{};nd.width=g.flowW;nd.height=g.flowH;nd.quality=1;nd.gridSize=g.nvof->caps().selectedGrid;
            g.flowOn=SUCCEEDED(d->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&g.flowInFence)))&&
                     SUCCEEDED(d->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&g.flowOutFence)))&&
                     (nd.inFence=g.flowInFence.Get(),nd.outFence=g.flowOutFence.Get(),
                      g.nvof->initialize(d,g.flowA.Get(),g.flowB.Get(),g.flowRaw.Get(),g.flowCost.Get(),nd,st));
        }
        if(!g.flowOn)log::warn("stereo","NVIDIA optical flow unavailable: gaps use the mirrored fill only");
    }
    makeTimer();
    // Depth Anything V2 Small on DirectML, on this queue, reading and writing our buffers directly.
    const auto model=exeDir()/L"models"/kModel;
    OrtSessionOptions* opts=nullptr;
    ok=SUCCEEDED(o.createDml(d,DML_CREATE_DEVICE_FLAG_NONE,IID_PPV_ARGS(&g.dml)))&&
       o.check(o.api->CreateSessionOptions(&opts),"CreateSessionOptions")&&
       o.check(o.api->DisableMemPattern(opts),"DisableMemPattern")&&
       o.check(o.api->SetSessionExecutionMode(opts,ORT_SEQUENTIAL),"SetSessionExecutionMode")&&
       o.check(o.api->SetSessionGraphOptimizationLevel(opts,ORT_ENABLE_ALL),"SetSessionGraphOptimizationLevel")&&
       o.check(o.api->AddFreeDimensionOverrideByName(opts,"batch_size",1),"batch_size")&&
       o.check(o.api->AddFreeDimensionOverrideByName(opts,"height",g.depthH),"height")&&
       o.check(o.api->AddFreeDimensionOverrideByName(opts,"width",g.depthW),"width")&&
       o.check(o.dml->SessionOptionsAppendExecutionProvider_DML1(opts,g.dml.Get(),g.queue.Get()),"DML1")&&
       o.check(o.api->CreateSession(o.env,model.c_str(),opts,&g.session),"CreateSession");
    if(opts)o.api->ReleaseSessionOptions(opts);
    const int64_t inShape[4]={1,3,g.depthH,g.depthW},outShape[3]={1,g.depthH,g.depthW};
    ok=ok&&o.check(o.api->CreateMemoryInfo("DML",OrtDeviceAllocator,0,OrtMemTypeDefault,&g.mem),"CreateMemoryInfo")&&
       o.check(o.dml->CreateGPUAllocationFromD3DResource(g.tensorIn.Get(),&g.inAlloc),"input allocation")&&
       o.check(o.dml->CreateGPUAllocationFromD3DResource(g.tensorOut.Get(),&g.outAlloc),"output allocation")&&
       o.check(o.api->CreateTensorWithDataAsOrtValue(g.mem,g.inAlloc,size_t(plane)*12,inShape,4,ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,&g.in),"input tensor")&&
       o.check(o.api->CreateTensorWithDataAsOrtValue(g.mem,g.outAlloc,size_t(plane)*4,outShape,3,ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,&g.outValue),"output tensor")&&
       o.check(o.api->CreateIoBinding(g.session,&g.binding),"CreateIoBinding")&&
       o.check(o.api->BindInput(g.binding,"pixel_values",g.in),"BindInput")&&
       o.check(o.api->BindOutput(g.binding,"predicted_depth",g.outValue),"BindOutput")&&
       o.check(o.api->CreateRunOptions(&g.run),"CreateRunOptions");
    if(!ok){fail(L"3D: depth model could not start",std::format("{} (model {})",o.error,narrow(model.wstring())));return false;}
    std::wstring why;
    if(!sunshine.start(why))log::warn("stereo",narrow(why));
    log::info("stereo",std::format("ready: out {}x{} depth {}x{} on own queue; shared {}; background memory {} (flow {}x{} grid {}x{})",
        2*g.eyeW,g.eyeH,g.depthW,g.depthH,narrow(kFenceName),g.flowOn?"on":"off",g.flowW,g.flowH,g.gridW,g.gridH));
    return true;
}

bool StereoCapture::State::process(Gpu& g,const Job& job,const StereoSettings& cfg){
    auto& o=Ort::get();
    Slot& s=slots[job.slot];
    ID3D12Device* d=device.Get();auto& L=g.list;auto& st=g.states;
    // This slot's previous frame has finished on the GPU (it was free): read its time, reuse its commands.
    if(g.timerRead&&s.done){
        uint64_t* t=nullptr;const D3D12_RANGE r{16*job.slot,16*job.slot+16};
        if(SUCCEEDED(g.timerRead->Map(0,&r,reinterpret_cast<void**>(&t)))){
            const double ms=double(t[2*job.slot+1]-t[2*job.slot])*g.tickMs;const D3D12_RANGE none{};g.timerRead->Unmap(0,&none);
            if(ms>0&&ms<1000)gpuMs=gpuMs.load()*.95+ms*.05;
        }
    }
    s.alloc->Reset();
    const UINT block=job.slot;
    auto srv=[&](ComputePass& p,UINT per,UINT i){return pipeline::cpuHandleOf(p,block*per+i);};
    auto table=[&](ComputePass& p,UINT per,UINT i){return pipeline::gpuHandleOf(p,block*per+i).ptr;};
    const uint32_t plane=g.depthW*g.depthH;
    const auto groups=[](uint32_t n,uint32_t g2){return (n+g2-1)/g2;};
    auto f=[](auto v){return std::bit_cast<float>(v);};
    if(g.mode2d){
        // 2D: the picture into the output's format, then into the shared texture Sunshine reads.
        L->Reset(s.alloc.Get(),nullptr);
        if(g.timer)L->EndQuery(g.timer.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2*job.slot);
        pipeline::makeSrv(d,s.color.Get(),s.format,srv(g.flat,2,0));
        pipeline::makeUav(d,g.sbs.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,srv(g.flat,2,1));
        st.transition(L.Get(),s.color.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        st.transition(L.Get(),g.sbs.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        {const float c[8]={f(g.eyeW),f(g.eyeH),f(s.hdrMode),0,0,0,0,0};
         g.flat.bind(L.Get(),c,table(g.flat,2,0),table(g.flat,2,1));L->Dispatch(groups(g.eyeW,16),groups(g.eyeH,8),1);}
        const uint64_t n=++g.frame;
        ID3D12Resource* target=g.out[n%kOut].Get();
        st.transition(L.Get(),g.sbs.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE);
        st.transition(L.Get(),target,D3D12_RESOURCE_STATE_COPY_DEST);
        L->CopyResource(target,g.sbs.Get());
        st.transition(L.Get(),target,D3D12_RESOURCE_STATE_COMMON);
        st.transition(L.Get(),s.color.Get(),D3D12_RESOURCE_STATE_COMMON);
        if(g.timer){
            L->EndQuery(g.timer.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2*job.slot+1);
            L->ResolveQueryData(g.timer.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2*job.slot,2,g.timerRead.Get(),16*job.slot);
        }
        if(FAILED(L->Close())){fail(L"2D: GPU command error","flat list close failed");return false;}
        g.queue->Wait(job.fence.Get(),job.value); // the presenter's copy into this slot
        ID3D12CommandList* flatLists[]={L.Get()};g.queue->ExecuteCommandLists(1,flatLists);
        g.queue->Signal(g.shared.Get(),n);   // Sunshine: frame n is ready in texture n % 3
        s.done=++ownValue;s.stage=3;
        g.queue->Signal(own.Get(),s.done);
        if(++frames%600==0)
            log::info("stereo",std::format("frames={} dropped={} gpuMs={:.2f} (2D)",frames.load(),dropped.load(),gpuMs.load()));
        return true;
    }

    // List 1: the frame -> model input and luma.
    L->Reset(s.alloc.Get(),nullptr);
    if(g.timer)L->EndQuery(g.timer.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2*job.slot);
    pipeline::makeSrv(d,s.color.Get(),s.format,srv(g.prep,4,0));
    bufferUav(d,g.tensorIn.Get(),3*plane,srv(g.prep,4,1));
    pipeline::makeUav(d,g.luma.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.prep,4,2));
    pipeline::makeUav(d,g.guide.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,srv(g.prep,4,3));
    st.transition(L.Get(),s.color.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    st.transition(L.Get(),g.luma.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    st.transition(L.Get(),g.guide.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {const float c[8]={f(g.depthW),f(g.depthH),f(s.hdrMode),0,0,0,0,0};
     g.prep.bind(L.Get(),c,table(g.prep,4,0),table(g.prep,4,1));L->Dispatch(groups(g.depthW,8),groups(g.depthH,8),1);}
    // This frame at half size for the optical flow, into whichever input holds the older frame.
    const bool flowWritesA=(g.flowFrames&1)!=0;
    if(g.flowOn){
        ID3D12Resource* in=flowWritesA?g.flowA.Get():g.flowB.Get();
        pipeline::makeSrv(d,s.color.Get(),s.format,srv(g.flowInput,2,0));
        pipeline::makeUav(d,in,DXGI_FORMAT_B8G8R8A8_UNORM,srv(g.flowInput,2,1));
        st.transition(L.Get(),in,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const float c[8]={f(g.flowW),f(g.flowH),f(s.hdrMode),0,0,0,0,0};
        g.flowInput.bind(L.Get(),c,table(g.flowInput,2,0),table(g.flowInput,2,1));L->Dispatch(groups(g.flowW,16),groups(g.flowH,8),1);
        st.transition(L.Get(),in,D3D12_RESOURCE_STATE_COMMON);
    }
    st.transition(L.Get(),s.color.Get(),D3D12_RESOURCE_STATE_COMMON);
    L->Close();
    g.queue->Wait(job.fence.Get(),job.value); // the presenter's copy into this slot
    ID3D12CommandList* lists[]={L.Get()};g.queue->ExecuteCommandLists(1,lists);
    // Flow from the previous frame to this one, on the optical-flow engine while the depth model runs.
    bool haveFlow=false;
    if(g.flowOn){
        g.queue->Signal(g.flowInFence.Get(),++g.flowInValue);
        Status fs=Status::Ok;
        haveFlow=g.flowFrames>0&&g.nvof->execute(g.flowInValue,fs,flowWritesA); // swap: A holds this frame
        ++g.flowFrames;
    }

    // Depth, on the same queue.
    if(!o.check(o.api->RunWithBinding(g.session,g.run,g.binding),"RunWithBinding")){fail(L"3D: depth model failed",o.error);return false;}

    // List 2: range, depth map, background memory, both eyes.
    if(haveFlow)g.queue->Wait(g.flowOutFence.Get(),g.nvof->nextOutValue()-1);
    L->Reset(s.alloc.Get(),nullptr);
    const uint64_t n=++g.frame;
    ID3D12Resource* target=g.out[n%kOut].Get();
    pipeline::makeSrv(d,g.luma.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.stats,3,0));
    bufferUav(d,g.tensorOut.Get(),plane,srv(g.stats,3,1));
    bufferUav(d,g.state.Get(),64,srv(g.stats,3,2));
    pipeline::makeSrv(d,g.luma.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.depthPass,6,0));
    pipeline::makeSrv(d,g.lumaPrev.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.depthPass,6,1));
    pipeline::makeSrv(d,g.depthPrev.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.depthPass,6,2));
    bufferUav(d,g.tensorOut.Get(),plane,srv(g.depthPass,6,3));
    bufferUav(d,g.state.Get(),64,srv(g.depthPass,6,4));
    pipeline::makeUav(d,g.depth.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.depthPass,6,5));
    pipeline::makeSrv(d,s.color.Get(),s.format,srv(g.upsample,5,0));
    pipeline::makeSrv(d,g.depth.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.upsample,5,1));
    pipeline::makeSrv(d,g.guide.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,srv(g.upsample,5,2));
    pipeline::makeUav(d,g.depthFull.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.upsample,5,3));
    pipeline::makeUav(d,g.zbuf.Get(),DXGI_FORMAT_R32_UINT,srv(g.upsample,5,4));
    pipeline::makeSrv(d,g.depthFull.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.splat,3,0));
    pipeline::makeUav(d,g.zbuf.Get(),DXGI_FORMAT_R32_UINT,srv(g.splat,3,1));
    bufferUav(d,g.state.Get(),64,srv(g.splat,3,2));
    const unsigned mem=unsigned(n&1),memPrev=mem^1u;
    pipeline::makeSrv(d,s.color.Get(),s.format,srv(g.resolve,5,0));
    pipeline::makeSrv(d,g.memColor[mem].Get(),DXGI_FORMAT_R8G8B8A8_UNORM,srv(g.resolve,5,1));
    pipeline::makeSrv(d,g.memDepth[mem].Get(),DXGI_FORMAT_R16G16_FLOAT,srv(g.resolve,5,2));
    pipeline::makeUav(d,g.zbuf.Get(),DXGI_FORMAT_R32_UINT,srv(g.resolve,5,3));
    pipeline::makeUav(d,g.sbs.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,srv(g.resolve,5,4));
    if(g.flowOn){
        pipeline::makeSrv(d,g.flowRaw.Get(),DXGI_FORMAT_R16G16_SINT,srv(g.motion,3,0));
        pipeline::makeSrv(d,g.depth.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.motion,3,1));
        pipeline::makeUav(d,g.bgFlow.Get(),DXGI_FORMAT_R16G16_FLOAT,srv(g.motion,3,2));
        pipeline::makeSrv(d,s.color.Get(),s.format,srv(g.memory,8,0));
        pipeline::makeSrv(d,g.depthFull.Get(),DXGI_FORMAT_R16_FLOAT,srv(g.memory,8,1));
        pipeline::makeSrv(d,g.bgFlow.Get(),DXGI_FORMAT_R16G16_FLOAT,srv(g.memory,8,2));
        pipeline::makeSrv(d,g.memColor[memPrev].Get(),DXGI_FORMAT_R8G8B8A8_UNORM,srv(g.memory,8,3));
        pipeline::makeSrv(d,g.memDepth[memPrev].Get(),DXGI_FORMAT_R16G16_FLOAT,srv(g.memory,8,4));
        pipeline::makeUav(d,g.memColor[mem].Get(),DXGI_FORMAT_R8G8B8A8_UNORM,srv(g.memory,8,5));
        pipeline::makeUav(d,g.memDepth[mem].Get(),DXGI_FORMAT_R16G16_FLOAT,srv(g.memory,8,6));
        bufferUav(d,g.state.Get(),64,srv(g.memory,8,7));
    }
    constexpr float kMemoryFrames=45; // remembered background is trusted for 1.5 s at 30 fps

    st.transition(L.Get(),g.luma.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    {const float c[8]={f(g.depthW),f(g.depthH),.12f,.05f,.12f,0,0,0}; // range ease, median ease, cut luma step
     g.stats.bind(L.Get(),c,table(g.stats,3,0),table(g.stats,3,1));L->Dispatch(1,1,1);}
    st.uavBarrier(L.Get(),g.state.Get());
    st.transition(L.Get(),g.lumaPrev.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    st.transition(L.Get(),g.depthPrev.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    st.transition(L.Get(),g.depth.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {const float c[8]={f(g.depthW),f(g.depthH),.85f,.2f,.01f,.06f,0,0}; // still keep, moving keep, motion range
     g.depthPass.bind(L.Get(),c,table(g.depthPass,6,0),table(g.depthPass,6,3));L->Dispatch(groups(g.depthW,8),groups(g.depthH,8),1);}
    // Depth at eye resolution, snapped to the picture's edges; clears the z-buffer.
    st.transition(L.Get(),g.depth.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    st.transition(L.Get(),g.guide.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    st.transition(L.Get(),s.color.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    st.transition(L.Get(),g.depthFull.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    st.transition(L.Get(),g.zbuf.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {const float c[8]={f(g.eyeW),f(g.eyeH),f(g.depthW),f(g.depthH),f(s.hdrMode),0,0,0};
     g.upsample.bind(L.Get(),c,table(g.upsample,5,0),table(g.upsample,5,3));L->Dispatch(groups(g.eyeW,16),groups(g.eyeH,8),1);}
    st.transition(L.Get(),g.depthFull.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    st.uavBarrier(L.Get(),g.zbuf.Get());
    // Background memory: how the background moved, then remember what is behind things.
    if(g.flowOn){
        if(haveFlow){
            st.transition(L.Get(),g.flowRaw.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            st.transition(L.Get(),g.bgFlow.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const float c[8]={f(g.gridW),f(g.gridH),float(g.eyeW)/float(g.flowW),0,f(g.depthW),f(g.depthH),0,0};
            g.motion.bind(L.Get(),c,table(g.motion,3,0),table(g.motion,3,2));L->Dispatch(groups(g.gridW,8),groups(g.gridH,8),1);
            st.transition(L.Get(),g.flowRaw.Get(),D3D12_RESOURCE_STATE_COMMON);
        }
        st.transition(L.Get(),g.bgFlow.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        st.transition(L.Get(),g.memColor[memPrev].Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        st.transition(L.Get(),g.memDepth[memPrev].Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        st.transition(L.Get(),g.memColor[mem].Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        st.transition(L.Get(),g.memDepth[mem].Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const float c[8]={f(g.eyeW),f(g.eyeH),f(s.hdrMode),f(uint32_t(!haveFlow)),kMemoryFrames,0,0,0};
        g.memory.bind(L.Get(),c,table(g.memory,8,0),table(g.memory,8,5));L->Dispatch(groups(g.eyeW,16),groups(g.eyeH,8),1);
        st.transition(L.Get(),g.memColor[mem].Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        st.transition(L.Get(),g.memDepth[mem].Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    // Both eyes: forward warp with a depth test, then colour and background gap fill.
    {float c[24]={f(g.eyeW),f(g.eyeH),f(s.hdrMode),f(uint32_t(cfg.swapEyes)),cfg.strength,cfg.convergence,.01f,f(std::min(cfg.flatCount,4u))};
     for(unsigned i=0;i<4;++i)for(unsigned k=0;k<4;++k)c[8+4*i+k]=cfg.flat[i][k];
     g.splat.bind(L.Get(),c,table(g.splat,3,0),table(g.splat,3,1));L->Dispatch(groups(2*g.eyeW,16),groups(g.eyeH,8),1);}
    st.uavBarrier(L.Get(),g.zbuf.Get());
    st.transition(L.Get(),g.sbs.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {const uint32_t radius=uint32_t(cfg.strength*float(g.eyeW))+2; // widest gap: the full disparity range
     const float c[8]={f(g.eyeW),f(g.eyeH),f(s.hdrMode),f(radius),f(uint32_t(g.flowOn)),kMemoryFrames,0,0};
     g.resolve.bind(L.Get(),c,table(g.resolve,5,0),table(g.resolve,5,3));L->Dispatch(groups(2*g.eyeW,16),groups(g.eyeH,8),1);}
    st.transition(L.Get(),g.sbs.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE);
    st.transition(L.Get(),target,D3D12_RESOURCE_STATE_COPY_DEST);
    L->CopyResource(target,g.sbs.Get());
    st.transition(L.Get(),target,D3D12_RESOURCE_STATE_COMMON);
    st.transition(L.Get(),s.color.Get(),D3D12_RESOURCE_STATE_COMMON);
    // This frame becomes the previous one.
    st.transition(L.Get(),g.depth.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE);st.transition(L.Get(),g.depthPrev.Get(),D3D12_RESOURCE_STATE_COPY_DEST);
    st.transition(L.Get(),g.luma.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE);st.transition(L.Get(),g.lumaPrev.Get(),D3D12_RESOURCE_STATE_COPY_DEST);
    L->CopyResource(g.depthPrev.Get(),g.depth.Get());L->CopyResource(g.lumaPrev.Get(),g.luma.Get());
    if(g.timer){
        L->EndQuery(g.timer.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2*job.slot+1);
        L->ResolveQueryData(g.timer.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2*job.slot,2,g.timerRead.Get(),16*job.slot);
    }
    if(FAILED(L->Close())){fail(L"3D: GPU command error","stereo list close failed");return false;}
    g.queue->ExecuteCommandLists(1,lists);
    g.queue->Signal(g.shared.Get(),n);   // Sunshine: frame n is ready in texture n % 3
    s.done=++ownValue;s.stage=3;
    g.queue->Signal(own.Get(),s.done);
    if(++frames%600==0)
        log::info("stereo",std::format("frames={} dropped={} gpuMs={:.2f}",frames.load(),dropped.load(),gpuMs.load()));
    return true;
}

void StereoCapture::State::runWorker(){
    for(;;){
        Job job;
        {
            std::unique_lock lock(jobMutex);
            jobWake.wait(lock,[&]{return shutdown||!jobs.empty();});
            if(shutdown)break;
            job=std::move(jobs.front());jobs.pop_front();
        }
        StereoSettings cfg;{std::lock_guard lock(control);cfg=settings;}
        if(!gpu||gpu->eyeW!=cfg.eyeWidth||gpu->eyeH!=cfg.eyeHeight||gpu->depthW!=cfg.depthWidth/14*14||gpu->depthH!=cfg.depthHeight/14*14){
            if(gpu)own->SetEventOnCompletion(ownValue,nullptr); // finish in-flight work before replacing it
            gpu.reset();
            auto next=std::make_unique<Gpu>();
            if(!build(*next,cfg)){slots[job.slot].stage=0;continue;}
            gpu=std::move(next);
        }
        if(!armed||failed||!process(*gpu,job,cfg)){slots[job.slot].stage=0;++dropped;}
    }
    if(gpu&&own)own->SetEventOnCompletion(ownValue,nullptr);
    gpu.reset();
}

StereoCapture::StereoCapture():state_(std::make_shared<State>()){}
StereoCapture::~StereoCapture(){
    {std::lock_guard lock(state_->jobMutex);state_->shutdown=true;}
    state_->jobWake.notify_all();
    if(state_->worker.joinable())state_->worker.join();
}
void StereoCapture::start(const StereoSettings& settings){
    auto& s=*state_;
    {std::lock_guard lock(s.control);s.settings=settings;}
    {std::lock_guard lock(s.textMutex);s.error.clear();}
    s.periodUs=settings.fps?1000000u/settings.fps:0u;
    s.failed=false;s.armed=true;
    if(!s.worker.joinable())s.worker=std::thread([state=state_]{state->runWorker();});
    log::info("stereo",std::format("enabled strength={:.3f} convergence={:.3f} eye={}x{} depth={}x{} fps={} flat={}",
        settings.strength,settings.convergence,settings.eyeWidth,settings.eyeHeight,settings.depthWidth,settings.depthHeight,settings.fps,settings.flatCount));
}
void StereoCapture::stop(){state_->armed=false;}
StereoStatus StereoCapture::status()const{
    auto& s=*state_;StereoStatus out;
    out.active=s.armed;out.failed=s.failed;out.frames=s.frames;out.dropped=s.dropped;out.gpuMs=s.gpuMs;
    std::lock_guard lock(s.textMutex);out.error=s.error;return out;
}

bool StereoCapture::record(ID3D12GraphicsCommandList* list,const Frame& frame){
    auto& s=*state_;
    if(!s.armed||s.failed||!list||!frame.texture||s.pending>=0)return false;
    // Rate cap: take the first frame after each period (newest available, so no added latency);
    // 10% slack keeps a 30 fps cap from beating against a 60 fps source.
    const auto now=std::chrono::steady_clock::now();
    if(const uint32_t period=s.periodUs;period&&now-s.lastAccepted<std::chrono::microseconds(period*9/10))return false;
    ComPtr<ID3D12Device> device;
    if(FAILED(frame.texture->GetDevice(IID_PPV_ARGS(&device))))return false;
    if(s.device&&s.device!=device){
        s.fail(L"3D: the GPU device changed; restart Veyra to resume 3D","presenter device changed");return false;
    }
    if(!s.device){
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&s.own)))){s.fail(L"3D: GPU fence failed","own fence");return false;}
        for(auto& slot:s.slots)
            if(FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&slot.alloc)))){s.fail(L"3D: GPU allocator failed","allocator");return false;}
        s.device=device;
    }
    // A free slot, (re)sized to this frame.
    int index=-1;
    for(unsigned i=0;i<kSlots&&index<0;++i)if(s.slotFree(s.slots[i]))index=int(i);
    if(index<0){++s.dropped;return false;}
    Slot& slot=s.slots[size_t(index)];
    if(!slot.color||slot.width!=frame.width||slot.height!=frame.height||slot.format!=frame.format){
        slot.color=pipeline::makeTexture(device.Get(),frame.width,frame.height,frame.format,false);
        if(!slot.color){++s.dropped;return false;}
        slot.width=frame.width;slot.height=frame.height;slot.format=frame.format;
    }
    slot.hdrMode=frame.hdrMode;slot.stage=1;s.lastAccepted=now;
    D3D12_RESOURCE_BARRIER b[2]{};
    for(auto& x:b){x.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;x.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;}
    b[0].Transition={frame.texture,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[1].Transition={slot.color.Get(),D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(2,b);
    list->CopyResource(slot.color.Get(),frame.texture);
    for(auto& x:b)std::swap(x.Transition.StateBefore,x.Transition.StateAfter);
    list->ResourceBarrier(2,b); // the graph texture back to COMMON, as the interface requires
    s.pending=index;
    return true;
}
void StereoCapture::submitted(ID3D12Fence* fence,uint64_t value){
    auto& s=*state_;if(s.pending<0)return;
    const unsigned slot=unsigned(s.pending);s.pending=-1;
    s.slots[slot].stage=2;
    {std::lock_guard lock(s.jobMutex);s.jobs.push_back({slot,fence,value});}
    s.jobWake.notify_one();
}
void StereoCapture::discarded(){
    auto& s=*state_;if(s.pending<0)return;
    s.slots[size_t(s.pending)].stage=0;s.pending=-1;
}

StereoSettings StereoSettings::load(){
    StereoSettings out;
    std::vector<std::filesystem::path> files{exeDir()/L"stereo.ini"};
    if(const wchar_t* local=_wgetenv(L"LOCALAPPDATA"))files.push_back(std::filesystem::path(local)/L"Veyra"/L"stereo.ini");
    for(const auto& path:files){
        std::ifstream in(path);if(!in)continue;
        std::string line;
        while(std::getline(in,line)){
            const auto eq=line.find('=');if(eq==std::string::npos||line[0]=='#'||line[0]==';')continue;
            std::string key=line.substr(0,eq);key.erase(key.find_last_not_of(" \t")+1);
            std::istringstream v(line.substr(eq+1));
            if(key=="strength")v>>out.strength;
            else if(key=="convergence")v>>out.convergence;
            else if(key=="eye_width")v>>out.eyeWidth;
            else if(key=="eye_height")v>>out.eyeHeight;
            else if(key=="depth_width")v>>out.depthWidth;
            else if(key=="depth_height")v>>out.depthHeight;
            else if(key=="swap_eyes")v>>out.swapEyes;
            else if(key=="fps")v>>out.fps;
            else if(key=="flat"&&out.flatCount<4){
                auto& r=out.flat[out.flatCount];char comma;
                if(v>>r[0]>>comma>>r[1]>>comma>>r[2]>>comma>>r[3])++out.flatCount;
            }
        }
        log::info("stereo",std::format("settings from {}",narrow(path.wstring())));
        break;
    }
    // --veyra2d=<fps>: flat 4K passthrough at that rate, whatever stereo.ini says about 3D.
    if(wchar_t buf[16]{};GetEnvironmentVariableW(L"VEYRA_STEREO_2D",buf,16)>0){
        out.mode2d=true;out.eyeWidth=3840;out.eyeHeight=2160;
        out.fps=std::clamp(uint32_t(_wtoi(buf)),1u,240u);
        log::info("stereo",std::format("2D mode: {}x{} at {} fps",out.eyeWidth,out.eyeHeight,out.fps));
    }
    out.strength=std::clamp(out.strength,0.0f,0.06f);
    out.depthWidth=std::clamp(out.depthWidth,140u,1918u);out.depthHeight=std::clamp(out.depthHeight,140u,1078u);
    return out;
}

} // namespace veyra::stereo
