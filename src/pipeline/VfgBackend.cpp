#include "veyra/pipeline/VfgBackend.h"
#include "veyra/pipeline/VfgAmpereCompat.h"
#include "veyra/pipeline/TestVfgBackend.h"
#include "veyra/pipeline/FrameBatch.h"
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/pipeline/PushGpuPath.h"
#include "veyra/pipeline/PushPredict.h"
#include "veyra/core/SceneCadenceAnalyzer.h"
#include "veyra/engine/EnhancementSettings.h"
#include "veyra/gfx/D3D12DeviceContext.h"
#include "veyra/Log.h"
#include <Windows.h>
#include <array>
#include <algorithm>
#include <utility>
#include <chrono>
#include <cmath>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <mutex>
#include <thread>
#include <vector>
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
#include <cuda.h>
#endif

namespace veyra::pipeline {
namespace {
namespace fs=std::filesystem;
constexpr unsigned kOutputs=2*(FrameBatch::Capacity-1);
constexpr unsigned kShotChangeConstants=16;  // VfgShotChange.hlsl cbuffer (stream "s14-present": +4, the flash rule)
constexpr UINT64 kShotChangeBytes=256+4*2304;   // flags, scores, counts; the flash rule's ring of 4 samples (VfgShotChange.hlsl)
void transition(D3D12_RESOURCE_BARRIER& barrier,ID3D12Resource* resource,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to){
    barrier={};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;barrier.Transition={resource,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,from,to};
}
constexpr DWORD kDllFlags=LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32|LOAD_LIBRARY_SEARCH_USER_DIRS;
bool regularFile(const fs::path& path){std::error_code error;return fs::is_regular_file(path,error);}
HMODULE load(const fs::path& path){
    const auto dll=LoadLibraryExW(path.c_str(),nullptr,kDllFlags);
    if(!dll){const auto error=GetLastError();const auto bytes=path.u8string();
        log::error("vfg",std::format("LoadLibrary failed path={} win32={}",std::string(reinterpret_cast<const char*>(bytes.data()),bytes.size()),error));}
    return dll;
}
template<class T> bool bind(HMODULE dll,const char* name,T& fn){
    fn=reinterpret_cast<T>(GetProcAddress(dll,name));
    if(!fn)log::error("vfg",std::format("missing API {} win32={}",name,GetLastError()));
    return fn!=nullptr;
}
bool hr(HRESULT value,const char* operation){
    if(SUCCEEDED(value))return true;
    log::error("vfg",std::format("{} HRESULT=0x{:08X}",operation,unsigned(value)));return false;
}
}

std::wstring VfgBackend::runtimeDirectory(const std::wstring& root){
    std::array<wchar_t,32768> overridePath{};
    const auto size=GetEnvironmentVariableW(L"VEYRA_VFG_RUNTIME",overridePath.data(),DWORD(overridePath.size()));
    if(size){
        if(size>=overridePath.size()||!fs::path(overridePath.data()).is_absolute())return {};
        return fs::path(overridePath.data()).lexically_normal().wstring();
    }
    if(!fs::path(root).is_absolute())return {};
    const std::array<fs::path,3> choices={fs::path(root)/L"vfg",fs::path(root).parent_path()/L"nvidia-vfg",fs::path(root)};
    for(const auto& directory:choices)if(regularFile(directory/L"NVVideoEffects.dll"))return directory.lexically_normal().wstring();
    return choices[0].lexically_normal().wstring();
}
bool VfgBackend::runtimeAvailable(const std::wstring& root){
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    const auto directory=runtimeDirectory(root);
    return !directory.empty()&&regularFile(fs::path(directory)/L"NVVideoEffects.dll")&&
        regularFile(fs::path(directory)/L"NVCVImage.dll")&&
        regularFile(fs::path(directory)/L"nvVFXVideoFrameGeneration.dll");
#else
    return false;
#endif
}

struct VfgBackend::Impl {
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    // Only function signatures from the public C API. NVCV owns its opaque
    // image descriptors; format conversion and the tested RGB10A2/P32 mapping
    // do not duplicate proprietary image struct definitions.
    int (__cdecl* create)(const char*,void**)=nullptr;
    void (__cdecl* destroy)(void*)=nullptr;
    int (__cdecl* setU32)(void*,const char*,unsigned)=nullptr;
    int (__cdecl* setF32)(void*,const char*,float)=nullptr;   // Package 16: optional (explicit Timestep mode)
    int (__cdecl* setImage)(void*,const char*,void*)=nullptr;
    int (__cdecl* setStream)(void*,const char*,CUstream)=nullptr;
    int (__cdecl* loadEffect)(void*)=nullptr;
    int (__cdecl* run)(void*,int)=nullptr;
    int (__cdecl* getVersion)(unsigned*)=nullptr;
    int (__cdecl* imageCreate)(unsigned,unsigned,int,int,unsigned,unsigned,unsigned,void**)=nullptr;
    void (__cdecl* imageDealloc)(void*)=nullptr;
    void (__cdecl* imageDestroy)(void*)=nullptr;
    int (__cdecl* imageInit)(void*,unsigned,unsigned,int,void*,int,int,unsigned,unsigned)=nullptr;
    int (__cdecl* fromD3D)(DXGI_FORMAT,int*,int*,unsigned char*)=nullptr;
    const char* (__cdecl* errorString)(int)=nullptr;
#define CU_FN(name) decltype(&name) name##Fn=nullptr
    CU_FN(cuInit);CU_FN(cuDeviceGetCount);CU_FN(cuDeviceGet);CU_FN(cuDeviceGetLuid);CU_FN(cuDeviceGetAttribute);
    CU_FN(cuDevicePrimaryCtxRetain);CU_FN(cuDevicePrimaryCtxRelease);CU_FN(cuCtxPushCurrent);CU_FN(cuCtxPopCurrent);
    CU_FN(cuStreamCreate);CU_FN(cuStreamDestroy);CU_FN(cuStreamSynchronize);
    CU_FN(cuImportExternalMemory);CU_FN(cuExternalMemoryGetMappedBuffer);CU_FN(cuDestroyExternalMemory);CU_FN(cuMemFree);
    CU_FN(cuImportExternalSemaphore);CU_FN(cuDestroyExternalSemaphore);CU_FN(cuWaitExternalSemaphoresAsync);CU_FN(cuSignalExternalSemaphoresAsync);
    CU_FN(cuGetErrorName);CU_FN(cuGetErrorString);
    CU_FN(cuEventCreate);CU_FN(cuEventRecord);CU_FN(cuEventQuery);CU_FN(cuEventElapsedTime);CU_FN(cuEventDestroy);
#undef CU_FN
    struct Buffer {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        CUexternalMemory memory=nullptr;
        CUdeviceptr pointer=0;
        void* image=nullptr;
    };
    std::array<Buffer,2> inputs;
    std::array<Buffer,kOutputs> outputs;
    Buffer alignedInput;   // stream "s13-turn": a pair's aligned second input (only when asked for)
    int nvPixelFormat=0,nvComponentType=0;unsigned nvLayout=0;   // Package 20: the buffers' NvCV description, for a later aligned input
    bool alignedFailed=false;
    // Package 20 round 3 (review 1 D3): made on Turn assist's build thread (prepareAlignedInput), taken on the engine thread
    // (adoptAlignedInput); nothing else reads them.
    Buffer alignedPending;
    Microsoft::WRL::ComPtr<ID3D12Resource> cutReadbackPending;
    const uint32_t* cutCountsPending=nullptr;
    gfx::D3D12DeviceContext* context=nullptr;
    Microsoft::WRL::ComPtr<ID3D12Fence> producer,completion;
    CUexternalSemaphore inputSemaphore=nullptr,outputSemaphore=nullptr;
    CUcontext cudaContext=nullptr;CUstream stream=nullptr;CUdevice device=0;
    bool retained=false;
    // [0] runs every subframe, or only the middle one of a mixed tier; [1]
    // (mixed tiers only) the others. Both share the stream, so their CUDA work
    // stays serial and the producer/completion fences are unchanged.
    struct Effect {void* handle=nullptr;unsigned mode=1;uint64_t boundPair=0;unsigned boundMultiplier=0;};
    std::array<Effect,2> effects{};
    bool mixed=false;
    std::vector<HMODULE> libraries;
    VfgAmpereCompat ampereCompat;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint64_t bytes=0,signalValue=0;
    unsigned width=0,height=0,maxMultiplier=2;
    DXGI_FORMAT format=DXGI_FORMAT_UNKNOWN;
    bool ready=false;
    // pairSerial advances when a new A/B pair starts; each effect rebinds its
    // inputs once per pair (boundPair), whichever subframe reaches it first.
    uint64_t inputRevision=0,pairSerial=0,lastRevision=0;
    unsigned lastParity=2;
    bool lastReset=false;
    // GPU shot-change test (shaders/VfgShotChange.hlsl) instead of the SDK's
    // AutomaticShotChangeDetection; VEYRA_TEST_VFG_AUTO_SHOT_CHANGE=1 restores
    // the SDK detection (and skips this test) for same-EXE A/B runs.
    bool gpuShotChange=false;
    bool cutCountWanted=false;   // stream "s13-turn": the cut count is read back only with Turn assist on
    Microsoft::WRL::ComPtr<ID3D12RootSignature> cutRoot;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> cutPso;
    Microsoft::WRL::ComPtr<ID3D12Resource> cutResults;
    D3D12_RESOURCE_STATES cutState=D3D12_RESOURCE_STATE_COMMON;
    // Evidence: the test's running cut count (results offset 48) copied after every test into one of four read-back
    // slots; gpuShotChangeCuts() reads the largest without waiting.
    Microsoft::WRL::ComPtr<ID3D12Resource> cutReadback;
    const uint32_t* cutCounts=nullptr;unsigned cutSlot=0;
    // value: the completion value this job signals (and, unless chained, the producer value it waits for);
    // wait: the producer value its CUDA work waits for (PushGpuPath.h pushVfgChainedWait).
    // alone: Package 15's one-predicted pair asks for FrameIndex 2 without FrameIndex 1 (never run on a GPU before). Its
    // failure raises predictRefused, not failed: frame generation goes on; the graph stops asking for the session.
    struct Job {unsigned parity,sub,multiplier;bool reset;uint64_t revision,value;bool fast;uint64_t wait;bool alone;bool aligned;};
    std::array<std::atomic<SubmissionState>,kOutputs> states{};
    std::atomic<bool> failed=false;
    std::mutex jobsMutex,profileMutex;
    std::condition_variable jobsChanged;
    std::deque<Job> jobs;
    std::thread worker;
    bool asynchronous=false,stopping=false;
    unsigned outstanding=0;
    unsigned rejectRun=0,runCount=0; // process-local deterministic failure test
    bool rejectAlone=false;          // VEYRA_TEST_VFG_REJECT_ALONE=1: every "alone" job is refused (test of the graceful path)
    bool rejectAloneDirect=false;    // VEYRA_TEST_VFG_REJECT_ALONE=direct: only the direct FrameIndex-2 request (Package 16's fallbacks run)
    // Package 16, item 5 (PushPredict.h PushVfgAloneLadder): direct, then Timestep, then FrameIndex 1 + 2; worker thread only.
    PushVfgAloneLadder aloneLadder;
    bool aloneReported=false;
    std::atomic<bool> resetLadder=false;                                        // review 1 SHOULD 6
    std::atomic<std::uint8_t> aloneNow=static_cast<std::uint8_t>(PushVfgAloneMode::Direct);   // review 1 SHOULD 7
    // runAlone: defined after cpuCall (its return type is deduced), just before cudaJob.

    std::atomic<bool> predictRefused=false;
    double testRunDelayMs=0; // VEYRA_TEST_VFG_DELAY_MS: a slower GPU, on this worker only
    bool profileCpu=false;
    std::array<double,13> cpuSum{},cpuMax{};
    std::array<unsigned,13> cpuSamples{};
    std::chrono::steady_clock::time_point nextCpuLog{};
    template<class F> auto cpuCall(unsigned stage,F&& operation){
        if(!profileCpu)return operation();
        const auto start=std::chrono::steady_clock::now();const auto result=operation();
        const double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
        std::lock_guard lock(profileMutex);
        cpuSum[stage]+=ms;cpuMax[stage]=std::max(cpuMax[stage],ms);++cpuSamples[stage];return result;
    }
    void logCpu(){
        if(!profileCpu)return;
        std::lock_guard lock(profileMutex);
        if(std::chrono::steady_clock::now()<nextCpuLog)return;
        static constexpr std::array<const char*,13> names={"push","producer","cudaWait","src0","src1","dst","shot","multiplier","index","run","cudaSignal","queueWait","pop"};
        std::string message;
        for(unsigned i=0;i<names.size();++i)message+=std::format(" {}MeanMs={:.4f} {}MaxMs={:.4f} {}Calls={}",names[i],cpuSamples[i]?cpuSum[i]/cpuSamples[i]:0,names[i],cpuMax[i],names[i],cpuSamples[i]);
        log::info("vfg-cpu",message);cpuSum={};cpuMax={};cpuSamples={};nextCpuLog=std::chrono::steady_clock::now()+std::chrono::seconds(1);
    }
    // Test-only GPU split (VEYRA_TEST_VFG_GPU_PROFILE): CUDA events on the SDK
    // stream around each Run. "handoff" is the stream idle time between two
    // subframes of one pair (D3D copy/signal round trip); "pair" is the idle
    // time before a pair's first Run, which includes the rest of the graph.
    bool profileGpu=false,profileGap=true;
    // Ring of per-job event pairs ([2*i] after the producer wait, [2*i+1]
    // after Run), resolved in order whenever ready and never synchronized.
    // One slot stays free so the previous job's end event survives until the
    // next one resolves; a full ring skips profiling and marks a gap.
    static constexpr unsigned kProfileJobs=32;
    std::array<CUevent,2*kProfileJobs> events{};
    std::array<unsigned,kProfileJobs> profiledSub{};std::array<bool,kProfileJobs> profiledAfterGap{},profiledSecond{};
    uint64_t profileHead=0,profileTail=0;
    std::array<double,4> gpuSum{},gpuMax{};std::array<unsigned,4> gpuSamples{};
    std::chrono::steady_clock::time_point nextGpuLog{};
    void resolveGpu(){
        while(profileTail<profileHead){
            const unsigned slot=unsigned(profileTail%kProfileJobs);
            if(cuEventQueryFn(events[2*slot+1])!=CUDA_SUCCESS)return;
            float ms=0;
            if(cuEventElapsedTimeFn(&ms,events[2*slot],events[2*slot+1])==CUDA_SUCCESS)gpuSample(profiledSecond[slot]?3:0,ms);
            if(!profiledAfterGap[slot]){
                const unsigned previous=unsigned((profileTail-1)%kProfileJobs);
                if(cuEventElapsedTimeFn(&ms,events[2*previous+1],events[2*slot])==CUDA_SUCCESS)gpuSample(profiledSub[slot]>1?1:2,ms);
            }
            ++profileTail;
        }
    }
    void gpuSample(unsigned index,double ms){
        if(!std::isfinite(ms)||ms<0)return;
        gpuSum[index]+=ms;gpuMax[index]=std::max(gpuMax[index],ms);++gpuSamples[index];
    }
    void logGpu(){
        if(!profileGpu||std::chrono::steady_clock::now()<nextGpuLog)return;
        // "run": the first (or only) model; "runSecond": a mixed tier's second model.
        static constexpr std::array<const char*,4> names={"run","handoffIdle","pairIdle","runSecond"};
        std::string message;
        for(unsigned i=0;i<names.size();++i)message+=std::format(" {}MeanMs={:.4f} {}MaxMs={:.4f} {}Calls={}",names[i],gpuSamples[i]?gpuSum[i]/gpuSamples[i]:0,names[i],gpuMax[i],names[i],gpuSamples[i]);
        log::info("vfg-gpu",message+" (CUDA events on the SDK stream; test profile)");
        gpuSum={};gpuMax={};gpuSamples={};nextGpuLog=std::chrono::steady_clock::now()+std::chrono::seconds(1);
    }
    bool cv(int code,const char* name){
        if(code==0)return true;
        log::error("vfg",std::format("{} status={} detail={}",name,code,errorString?errorString(code):"unavailable"));return false;
    }
    bool cu(CUresult code,const char* name){
        if(code==CUDA_SUCCESS)return true;
        const char* label=nullptr;const char* detail=nullptr;
        if(cuGetErrorNameFn)cuGetErrorNameFn(code,&label);
        if(cuGetErrorStringFn)cuGetErrorStringFn(code,&detail);
        log::error("vfg-cuda",std::format("{} result={} name={} detail={}",name,unsigned(code),label?label:"?",detail?detail:"?"));return false;
    }
    struct Current {
        Impl& owner;bool active=false;
        explicit Current(Impl& p):owner(p){active=p.cu(p.cpuCall(0,[&]{return p.cuCtxPushCurrentFn(p.cudaContext);}),"cuCtxPushCurrent");}
        ~Current(){if(active){CUcontext previous=nullptr;owner.cu(owner.cpuCall(12,[&]{return owner.cuCtxPopCurrentFn(&previous);}),"cuCtxPopCurrent");}}
    };
    bool importFence(ID3D12Fence* fence,CUexternalSemaphore& semaphore){
        HANDLE handle=nullptr;
        if(!hr(context->device()->CreateSharedHandle(fence,nullptr,GENERIC_ALL,nullptr,&handle),"CreateSharedHandle fence"))return false;
        CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC desc{};desc.type=CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE;desc.handle.win32.handle=handle;
        const auto code=cuImportExternalSemaphoreFn(&semaphore,&desc);CloseHandle(handle);
        return cu(code,"cuImportExternalSemaphore");
    }
    bool makeBuffer(Buffer& buffer,int pixelFormat,int componentType,unsigned layout,bool unorderedAccess=false){
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=bytes;desc.Height=1;
        desc.DepthOrArraySize=1;desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if(unorderedAccess)desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;   // written by a compute pass (the aligned input)
        if(!hr(context->device()->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_SHARED,&desc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&buffer.resource)),"Create shared buffer"))return false;
        HANDLE handle=nullptr;
        if(!hr(context->device()->CreateSharedHandle(buffer.resource.Get(),nullptr,GENERIC_ALL,nullptr,&handle),"CreateSharedHandle buffer"))return false;
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC imported{};
        imported.type=CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE;imported.handle.win32.handle=handle;
        imported.size=context->device()->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;imported.flags=CUDA_EXTERNAL_MEMORY_DEDICATED;
        const auto code=cuImportExternalMemoryFn(&buffer.memory,&imported);CloseHandle(handle);
        if(!cu(code,"cuImportExternalMemory"))return false;
        CUDA_EXTERNAL_MEMORY_BUFFER_DESC mapped{};mapped.size=bytes;
        if(!cu(cuExternalMemoryGetMappedBufferFn(&buffer.pointer,buffer.memory,&mapped),"cuExternalMemoryGetMappedBuffer"))return false;
        // Allocate descriptor storage through the SDK and release its tiny owned
        // pixel allocation before binding the borrowed CUDA mapping. Init does
        // not transfer ownership of external pixels to NvCVImage_Destroy.
        if(!cv(imageCreate(1,1,pixelFormat,componentType,layout,0,1,&buffer.image),"NvCVImage_Create"))return false;
        imageDealloc(buffer.image);
        if(!cv(imageInit(buffer.image,width,height,int(footprint.Footprint.RowPitch),reinterpret_cast<void*>(buffer.pointer),pixelFormat,componentType,layout,1),"NvCVImage_Init"))return false;
        return true;
    }
    // Root signature: 12 constants (b0), the previous/current input buffers as
    // raw root SRVs (t0/t1) and the result buffer as a raw root UAV (u0). The
    // shared inputs are plain byte buffers, so no descriptor heap is involved.
    bool createShotChangeTest(){
        std::vector<uint8_t> cs;if(!loadShaderBytes("VfgShotChange.dxil",cs))return false;
        D3D12_ROOT_PARAMETER1 parameters[4]{};
        parameters[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;parameters[0].Constants.Num32BitValues=kShotChangeConstants;
        parameters[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;parameters[1].Descriptor.ShaderRegister=0;
        parameters[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;parameters[2].Descriptor.ShaderRegister=1;
        parameters[3].ParameterType=D3D12_ROOT_PARAMETER_TYPE_UAV;parameters[3].Descriptor.ShaderRegister=0;
        for(auto& parameter:parameters)parameter.ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};desc.Version=D3D_ROOT_SIGNATURE_VERSION_1_1;
        desc.Desc_1_1.NumParameters=4;desc.Desc_1_1.pParameters=parameters;
        Microsoft::WRL::ComPtr<ID3DBlob> blob,error;
        if(!hr(D3D12SerializeVersionedRootSignature(&desc,&blob,&error),"serialize shot-change root signature")||
           !hr(context->device()->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&cutRoot)),"CreateRootSignature shot change"))return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};pipeline.pRootSignature=cutRoot.Get();pipeline.CS={cs.data(),cs.size()};
        if(!hr(context->device()->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&cutPso)),"CreateComputePipelineState shot change"))return false;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC buffer{};buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=kShotChangeBytes;buffer.Height=1;
        buffer.DepthOrArraySize=1;buffer.MipLevels=1;buffer.SampleDesc.Count=1;buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        buffer.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if(!hr(context->device()->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&cutResults)),
               "Create shot-change results"))return false;
        // The read-back of the cut count is evidence only, made only with Turn assist on (review 1 S2: with the switch off
        // the test runs exactly as in Package 17).
        if(cutCountWanted)makeCutReadback();
        cutState=D3D12_RESOURCE_STATE_COMMON;return true;
    }
    // The cut count's four read-back slots (evidence; never waited for). Also made later, on the engine thread that records
    // the test, when Turn assist is switched on while running (Package 20 stream "gpu", round 2).
    void makeCutReadback(){makeCutReadbackInto(cutReadback,cutCounts);}
    void makeCutReadbackInto(Microsoft::WRL::ComPtr<ID3D12Resource>& readback,const uint32_t*& counts){
        D3D12_HEAP_PROPERTIES readHeap{};readHeap.Type=D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC readDesc{};readDesc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;readDesc.Width=16;readDesc.Height=1;
        readDesc.DepthOrArraySize=1;readDesc.MipLevels=1;readDesc.SampleDesc.Count=1;readDesc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if(SUCCEEDED(context->device()->CreateCommittedResource(&readHeap,D3D12_HEAP_FLAG_NONE,&readDesc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)))){
            void* mapped=nullptr;
            if(SUCCEEDED(readback->Map(0,nullptr,&mapped))&&mapped)counts=static_cast<const uint32_t*>(mapped);
            else{readback.Reset();counts=nullptr;}
        }
    }
    // Runs after the pair's current input was copied (COPY_DEST); leaves both
    // inputs in COMMON for CUDA and the result in PREDICATION for copyOutput().
    void recordShotChangeTest(ID3D12GraphicsCommandList* list,unsigned parity,bool compare,unsigned sceneFlags){
        auto* current=inputs[parity].resource.Get();auto* previous=inputs[1-parity].resource.Get();
        std::array<D3D12_RESOURCE_BARRIER,3> barriers{};
        transition(barriers[0],current,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(barriers[1],previous,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(barriers[2],cutResults.Get(),cutState,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(UINT(barriers.size()),barriers.data());
        // Same thresholds as the CPU scene analysis (core::SceneCadenceAnalyzer).
        const core::SceneCadenceAnalyzer::Config scene{};
        const std::array<float,6> thresholds={float(scene.sceneCutSadThreshold),float(scene.sceneCutHistogramThreshold),
            float(scene.replacementSadThreshold),float(scene.replacementHistogramThreshold),float(scene.flashSadThreshold),float(scene.flashHistogramThreshold)};
        std::array<uint32_t,kShotChangeConstants> constants={width,height,footprint.Footprint.RowPitch,format==DXGI_FORMAT_R10G10B10A2_UNORM?1u:0u,parity,compare?1u:0u};
        std::memcpy(constants.data()+6,thresholds.data(),sizeof(thresholds));
        // Stream "s14-present" (T8): the flash rule's switch and constants (core/SceneFlash.h, as the CPU analyser).
        const core::SceneFlashConfig flashRule{};
        const std::array<float,3> flashValues={float(flashRule.returnRatio),float(flashRule.structureRankSad),float(flashRule.flatSpread)};
        constants[12]=sceneFlags;std::memcpy(constants.data()+13,flashValues.data(),sizeof(flashValues));
        list->SetComputeRootSignature(cutRoot.Get());list->SetPipelineState(cutPso.Get());
        list->SetComputeRoot32BitConstants(0,kShotChangeConstants,constants.data(),0);
        list->SetComputeRootShaderResourceView(1,previous->GetGPUVirtualAddress());
        list->SetComputeRootShaderResourceView(2,current->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(3,cutResults->GetGPUVirtualAddress());
        list->Dispatch(1,1,1);
        transition(barriers[0],current,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        transition(barriers[1],previous,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        if(cutReadback){
            // Evidence: the running cut count into the next read-back slot (4 bytes; never waited for).
            transition(barriers[2],cutResults.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(UINT(barriers.size()),barriers.data());
            list->CopyBufferRegion(cutReadback.Get(),UINT64(cutSlot)*4,cutResults.Get(),48,4);cutSlot=(cutSlot+1)%4;
            transition(barriers[2],cutResults.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PREDICATION);
            list->ResourceBarrier(1,&barriers[2]);
        }else{
            transition(barriers[2],cutResults.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_PREDICATION);
            list->ResourceBarrier(UINT(barriers.size()),barriers.data());
        }
        cutState=D3D12_RESOURCE_STATE_PREDICATION;
    }
    void releaseBuffer(Buffer& buffer){
        if(buffer.image){imageDestroy(buffer.image);buffer.image=nullptr;}
        if(buffer.pointer){cu(cuMemFreeFn(buffer.pointer),"cuMemFree external mapping");buffer.pointer=0;}
        if(buffer.memory){cu(cuDestroyExternalMemoryFn(buffer.memory),"cuDestroyExternalMemory");buffer.memory=nullptr;}
        buffer.resource.Reset();
    }
    bool runAlone(Effect& e,PushVfgAloneMode mode,unsigned parity,unsigned sub,unsigned multiplier){
        const auto dst=[&](unsigned s){return cv(cpuCall(5,[&]{return setImage(e.handle,"DstImage0",outputs[parity+2*(s-1)].image);}),"SetImage output");};
        const auto index=[&](unsigned s){return cv(cpuCall(8,[&]{return setU32(e.handle,"FrameIndex",s);}),"SetU32 FrameIndex");};
        const auto runOnce=[&]{return cv(cpuCall(9,[&]{return run(e.handle,1);}),"NvVFX_Run async");};
        switch(mode){
        case PushVfgAloneMode::Direct:return dst(sub)&&index(sub)&&runOnce();
        case PushVfgAloneMode::Timestep:{
            if(!setF32)return false;
            e.boundMultiplier=0;   // FrameMultiplier 0 below: the next ordinary request sets the multiplier again
            return cv(cpuCall(7,[&]{return setU32(e.handle,"FrameMultiplier",0u);}),"SetU32 FrameMultiplier 0 (Timestep mode)")&&
                   cv(setF32(e.handle,"Timestep",pushVfgTimestep(sub,multiplier)),"SetF32 Timestep")&&dst(sub)&&runOnce();
        }
        case PushVfgAloneMode::IndexOneThenTwo:{
            if(e.boundMultiplier!=multiplier){
                if(!cv(cpuCall(7,[&]{return setU32(e.handle,"FrameMultiplier",multiplier);}),"SetU32 FrameMultiplier"))return false;
                e.boundMultiplier=multiplier;
            }
            // FrameIndex 1 into the output this pair leaves unused (discarded), then the frame asked for.
            return dst(1)&&index(1)&&runOnce()&&dst(sub)&&index(sub)&&runOnce();
        }
        case PushVfgAloneMode::Refused:break;
        }
        return false;
    }
    bool cudaJob(const Job& job){
        const auto [parity,sub,multiplier,reset,revision,value,fast,producerValue,alone,aligned]=job;
        Current current(*this);if(!current.active)return false;
        CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wait{};wait.params.fence.value=producerValue;
        bool ok=cu(cpuCall(2,[&]{return cuWaitExternalSemaphoresAsyncFn(&inputSemaphore,&wait,1,stream);}),"cuWaitExternalSemaphoresAsync")&&!failed.load();
        bool profiling=false;const unsigned profileSlot=unsigned(profileHead%kProfileJobs);
        if(profileGpu){
            resolveGpu();logGpu();
            if(profileHead-profileTail<kProfileJobs-1)profiling=ok&&cu(cuEventRecordFn(events[2*profileSlot],stream),"profile cuEventRecord");
            if(!profiling)profileGap=true;
        }
        // NVIDIA MIT sample, commit 52011f89c1741d06b40ea312af1f20be8be9ec62,
        // VideoFrameGenerationEffectApp: both input images must be rebound for
        // each NEW pair, even when their pointers are unchanged. Rebinding for
        // every subframe instead starts a new pair inside the SDK. Keep the
        // same pair bound while selecting its remaining intermediate frames.
        // capture() revisions also handle callers that start at another index.
        if(sub==1||revision!=lastRevision||parity!=lastParity||reset!=lastReset){
            ++pairSerial;lastRevision=revision;lastParity=parity;lastReset=reset;
        }
        const bool second=(mixed&&sub!=engine::vfgPrimarySubframe(multiplier))||(fast&&effects[1].handle);
        auto& e=effects[second?1:0];
        if(ok&&e.boundPair!=pairSerial){
            ok=cv(cpuCall(3,[&]{return setImage(e.handle,"SrcImage0",inputs[reset?parity:1-parity].image);}),"SetImage previous")&&
                // Stream "s13-turn": an assisted pair's second input is the aligned copy of B (never on a reset).
                cv(cpuCall(4,[&]{return setImage(e.handle,"SrcImage1",aligned&&!reset&&alignedInput.image?alignedInput.image:inputs[parity].image);}),"SetImage current")&&
                cv(cpuCall(6,[&]{return setU32(e.handle,"ShotChange",reset?1u:0u);}),"SetU32 ShotChange");
            if(ok)e.boundPair=pairSerial;
        }
        if(ok&&e.boundMultiplier!=multiplier){
            ok=cv(cpuCall(7,[&]{return setU32(e.handle,"FrameMultiplier",multiplier);}),"SetU32 FrameMultiplier");
            if(ok)e.boundMultiplier=multiplier;
        }
        if(!alone)ok=ok&&cv(cpuCall(5,[&]{return setImage(e.handle,"DstImage0",outputs[parity+2*(sub-1)].image);}),"SetImage output")&&
            cv(cpuCall(8,[&]{return setU32(e.handle,"FrameIndex",sub);}),"SetU32 FrameIndex");
        if(ok&&testRunDelayMs>0){
            const auto until=std::chrono::steady_clock::now()+std::chrono::duration<double,std::milli>(testRunDelayMs*(second?.3:1));
            while(std::chrono::steady_clock::now()<until)std::this_thread::yield();
        }
        if(ok&&alone){
            // Package 16, item 5: the FrameIndex-2-only request through the fallback order; the SDK's status code of a
            // refused call is in the [vfg] error line cv() writes. Only an "alone" failure is the experiment's (below).
            ok=false;
            if(resetLadder.exchange(false)){aloneLadder=PushVfgAloneLadder(setF32!=nullptr);aloneReported=false;log::info("vfg","FrameIndex-2-only ladder starts over (the row was switched on again, or a refusal right after a rebuild)");}
            for(auto mode=aloneLadder.current();mode!=PushVfgAloneMode::Refused;){
                const bool injected=rejectAlone||(rejectAloneDirect&&mode==PushVfgAloneMode::Direct);
                if(injected)log::warn("vfg",std::format("injected rejection of a FrameIndex-2-only request, mode {} (VEYRA_TEST_VFG_REJECT_ALONE)",pushVfgAloneModeName(mode)));
                const bool done=!injected&&runAlone(e,mode,parity,sub,multiplier);
                const bool wasSettled=aloneLadder.settled();
                const auto next=aloneLadder.outcome(done);
                if(!done||(!wasSettled&&!aloneReported)){
                    if(done)aloneReported=true;
                    log::info("vfg",std::format("FrameIndex-2-only request: mode={} accepted={} next={} (Lower delay; order direct, timestep, index1-then-2; a refused call's SDK status is in the error line above)",
                        pushVfgAloneModeName(mode),done,pushVfgAloneModeName(next)));
                }
                if(done){ok=true;break;}
                mode=next;
            }
            aloneNow.store(static_cast<std::uint8_t>(aloneLadder.current()));
        }else if(ok){
            if(rejectRun&&++runCount==rejectRun){log::warn("vfg","injected VFG Run rejection (test hook)");ok=false;}
            else ok=cv(cpuCall(9,[&]{return run(e.handle,1);}),"NvVFX_Run async");
        }
        if(profiling){
            if(ok&&cu(cuEventRecordFn(events[2*profileSlot+1],stream),"profile cuEventRecord")){
                profiledSub[profileSlot]=sub;profiledSecond[profileSlot]=second;profiledAfterGap[profileSlot]=profileGap;profileGap=false;++profileHead;
            }else profileGap=true;
        }
        // Publish rejection before releasing the consumer. Its GPU copy still
        // drains, but resolveFrame must never present that slot as a success.
        // An "alone" request's rejection is the experiment's, not the backend's.
        if(!ok){if(alone)predictRefused.store(true);else failed.store(true);}
        CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS signal{};signal.params.fence.value=value;
        if(!cu(cpuCall(10,[&]{return cuSignalExternalSemaphoresAsyncFn(&outputSemaphore,&signal,1,stream);}),"cuSignalExternalSemaphoresAsync")){
            failed.store(true);
            // Exceptional recovery only: drain any earlier CUDA writes before
            // releasing a prequeued D3D wait. Normal frames never synchronize.
            cu(cuStreamSynchronizeFn(stream),"failed handoff cuStreamSynchronize");
            hr(completion->Signal(value),"release rejected VFG completion");
            ok=false;
        }
        return ok;
    }
    void work(){
        for(;;){
            Job job{};
            {std::unique_lock lock(jobsMutex);jobsChanged.wait(lock,[&]{return stopping||!jobs.empty();});
                if(jobs.empty())return;job=jobs.front();jobs.pop_front();}
            bool ok=false;
            try{ok=cudaJob(job);}catch(...){log::error("vfg",job.alone?"SDK worker exception on a FrameIndex-2-only request; Lower delay stops asking":"SDK worker exception; disabling VFG");}
            if(!ok){
                if(job.alone)predictRefused.store(true);else failed.store(true);
                // A context push failure/exception must also release its wait.
                // cudaJob normally signals on the CUDA stream, so only force a
                // CPU signal after draining it in the same primary context.
                Current current(*this);
                if(current.active&&stream)cu(cuStreamSynchronizeFn(stream),"rejected job drain");
                hr(completion->Signal(job.value),"release failed VFG job");
            }
            states[job.parity+2*(job.sub-1)].store(ok?SubmissionState::Succeeded:SubmissionState::Failed);
            logCpu();
            {std::lock_guard lock(jobsMutex);--outstanding;}
        }
    }
    // Stream "gpupath" experiment VEYRA_EXP_RP_VFG_BACK_TO_BACK=1 (off by default): a later subframe of a pair waits
    // for the pair's first producer value instead of a new one signalled after the previous subframe's copy back, so
    // CUDA runs it straight after the previous Run (PushGpuPath.h pushVfgChainedWait for why that is safe and why it
    // stays off: the copy back of the first generated frame may then share the GPU with the second Run).
    bool backToBack=false;
    uint64_t pairProducerValue=0,pairProducerRevision=0;
    // Signals the producer when this job needs a new value; returns the value its CUDA work waits for, 0 on failure.
    uint64_t producerFor(unsigned sub,bool reset,uint64_t value){
        const uint64_t chained=pushVfgChainedWait(backToBack,sub,reset,pairProducerValue,pairProducerRevision,inputRevision);
        if(chained)return chained;
        if(!hr(cpuCall(1,[&]{return context->directQueue()->Signal(producer.Get(),value);}),"signal VFG producer"))return 0;
        pairProducerValue=sub==1?value:0;pairProducerRevision=inputRevision;
        return value;
    }
    bool handoff(unsigned parity,unsigned sub,unsigned multiplier,bool reset,bool fast,bool alone,bool aligned){
        const unsigned slot=parity+2*(sub-1);
        if(!asynchronous){
            const uint64_t value=++signalValue;
            const uint64_t waitValue=producerFor(sub,reset,value);
            if(!waitValue)return false;
            const bool ok=cudaJob({parity,sub,multiplier,reset,inputRevision,value,fast,waitValue,alone,aligned});
            if(!ok){
                if(alone)predictRefused.store(true);else failed.store(true);
                Current current(*this);
                if(current.active&&stream)cu(cuStreamSynchronizeFn(stream),"rejected synchronous job drain");
                hr(completion->Signal(value),"release failed synchronous VFG job");
            }
            states[slot].store(ok?SubmissionState::Succeeded:SubmissionState::Failed);
            if(!hr(cpuCall(11,[&]{return context->directQueue()->Wait(completion.Get(),value);}),"queue wait VFG completion"))return false;
            logCpu();return ok;
        }
        std::lock_guard lock(jobsMutex);
        if(stopping||failed.load()||outstanding>=kOutputs){
            log::error("vfg","bounded VFG submission rejected; no GPU wait queued");return false;
        }
        const uint64_t value=++signalValue;
        const uint64_t waitValue=producerFor(sub,reset,value);
        if(!waitValue)return false;
        // Allocate the queue entry before adding a GPU dependency. Even a host
        // allocation exception cannot leave a wait with no job to signal it.
        jobs.push_back({parity,sub,multiplier,reset,inputRevision,value,fast,waitValue,alone,aligned});
        if(!hr(cpuCall(11,[&]{return context->directQueue()->Wait(completion.Get(),value);}),"queue wait VFG completion")){
            jobs.pop_back();return false;
        }
        states[slot].store(SubmissionState::Pending);++outstanding;jobsChanged.notify_one();return true;
    }
    void stopWorker(){
        {std::lock_guard lock(jobsMutex);stopping=true;}
        jobsChanged.notify_one();if(worker.joinable())worker.join();
    }
#endif
};
VfgBackend::VfgBackend():impl_(std::make_unique<Impl>()){}
VfgBackend::~VfgBackend(){shutdown();}

bool VfgBackend::initialize(gfx::D3D12DeviceContext& context,const std::wstring& root,unsigned width,unsigned height,DXGI_FORMAT format,unsigned multiplier,unsigned quality,bool asynchronousSubmission,bool fastFallback,bool alignedInput){
    shutdown();
    // TEST ONLY (stream "e2e"): VEYRA_TEST_FAKE_VFG=1 puts TestVfgBackend behind this class (CI's software renderer has no
    // CUDA). Every public method below forwards to it first; without the switch nothing changes.
    if(TestVfgBackend::requested()){test_=std::make_unique<TestVfgBackend>();return test_->initialize(context,width,height,format,multiplier,quality,asynchronousSubmission,alignedInput);}
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    auto& p=*impl_;
    if(context.adapter().vendorId!=0x10DE||!runtimeAvailable(root)||!width||!height||multiplier<2||multiplier>FrameBatch::Capacity||quality>=engine::kVfgQualityCount||
       (format!=DXGI_FORMAT_R8G8B8A8_UNORM&&format!=DXGI_FORMAT_R10G10B10A2_UNORM)){
        log::error("vfg","unsupported adapter/runtime/dimensions/multiplier/quality/encoding");return false;
    }
    p.context=&context;p.width=width;p.height=height;p.format=format;p.maxMultiplier=multiplier;
    p.mixed=engine::vfgMixedQuality(quality);
    p.effects[0].mode=engine::vfgPrimaryMode(quality);p.effects[1].mode=engine::vfgSecondaryMode(quality);
    p.gpuShotChange=GetEnvironmentVariableW(L"VEYRA_TEST_VFG_AUTO_SHOT_CHANGE",nullptr,0)==0;
    p.profileCpu=GetEnvironmentVariableW(L"VEYRA_TEST_VFG_CPU_PROFILE",nullptr,0)>0;
    {wchar_t delay[16]{};if(GetEnvironmentVariableW(L"VEYRA_TEST_VFG_DELAY_MS",delay,16))p.testRunDelayMs=std::clamp(_wtof(delay),0.0,40.0);}
    wchar_t reject[16]{};
    const auto rejectLength=GetEnvironmentVariableW(L"VEYRA_TEST_VFG_REJECT_RUN",reject,16);
    if(rejectLength&&rejectLength<16)p.rejectRun=unsigned(std::clamp(_wtoi(reject),0,1000000));
    {wchar_t value[16]{};const DWORD n=GetEnvironmentVariableW(L"VEYRA_TEST_VFG_REJECT_ALONE",value,16);
     p.rejectAloneDirect=n==6&&std::wstring_view(value,n)==L"direct";p.rejectAlone=n>0&&!p.rejectAloneDirect;}
    std::array<wchar_t,32768> system{};const auto n=GetSystemDirectoryW(system.data(),UINT(system.size()));if(!n||n>=system.size())return false;
    HMODULE driver=load(fs::path(system.data())/L"nvcuda.dll");if(!driver)return false;p.libraries.push_back(driver);
#define BIND_CU(name,exported) if(!bind(driver,exported,p.name##Fn))return false
    BIND_CU(cuInit,"cuInit");BIND_CU(cuDeviceGetCount,"cuDeviceGetCount");BIND_CU(cuDeviceGet,"cuDeviceGet");BIND_CU(cuDeviceGetLuid,"cuDeviceGetLuid");BIND_CU(cuDeviceGetAttribute,"cuDeviceGetAttribute");
    BIND_CU(cuDevicePrimaryCtxRetain,"cuDevicePrimaryCtxRetain");BIND_CU(cuDevicePrimaryCtxRelease,"cuDevicePrimaryCtxRelease_v2");
    BIND_CU(cuCtxPushCurrent,"cuCtxPushCurrent_v2");BIND_CU(cuCtxPopCurrent,"cuCtxPopCurrent_v2");
    BIND_CU(cuStreamCreate,"cuStreamCreate");BIND_CU(cuStreamDestroy,"cuStreamDestroy_v2");BIND_CU(cuStreamSynchronize,"cuStreamSynchronize");
    BIND_CU(cuImportExternalMemory,"cuImportExternalMemory");BIND_CU(cuExternalMemoryGetMappedBuffer,"cuExternalMemoryGetMappedBuffer");
    BIND_CU(cuDestroyExternalMemory,"cuDestroyExternalMemory");BIND_CU(cuMemFree,"cuMemFree_v2");
    BIND_CU(cuImportExternalSemaphore,"cuImportExternalSemaphore");BIND_CU(cuDestroyExternalSemaphore,"cuDestroyExternalSemaphore");
    BIND_CU(cuWaitExternalSemaphoresAsync,"cuWaitExternalSemaphoresAsync");BIND_CU(cuSignalExternalSemaphoresAsync,"cuSignalExternalSemaphoresAsync");
    BIND_CU(cuGetErrorName,"cuGetErrorName");BIND_CU(cuGetErrorString,"cuGetErrorString");
    p.profileGpu=GetEnvironmentVariableW(L"VEYRA_TEST_VFG_GPU_PROFILE",nullptr,0)>0;
    {wchar_t chain[4]{};p.backToBack=GetEnvironmentVariableW(L"VEYRA_EXP_RP_VFG_BACK_TO_BACK",chain,4)==1&&chain[0]==L'1';}
    if(p.backToBack)log::info("vfg","experiment VEYRA_EXP_RP_VFG_BACK_TO_BACK=1: later subframes of a pair wait for its first producer value (CUDA runs them back to back; off by default)");
    if(p.profileGpu){
        BIND_CU(cuEventCreate,"cuEventCreate");BIND_CU(cuEventRecord,"cuEventRecord");BIND_CU(cuEventQuery,"cuEventQuery");
        BIND_CU(cuEventElapsedTime,"cuEventElapsedTime");BIND_CU(cuEventDestroy,"cuEventDestroy_v2");
    }
#undef BIND_CU
    if(!p.cu(p.cuInitFn(0),"cuInit"))return false;
    int count=0;if(!p.cu(p.cuDeviceGetCountFn(&count),"cuDeviceGetCount"))return false;
    bool matched=false;
    for(int i=0;i<count;++i){CUdevice device=0;uint64_t luid=0;unsigned node=0;
        if(!p.cu(p.cuDeviceGetFn(&device,i),"cuDeviceGet")||!p.cu(p.cuDeviceGetLuidFn(reinterpret_cast<char*>(&luid),&node,device),"cuDeviceGetLuid"))return false;
        if(luid==context.adapter().luid&&node){p.device=device;matched=true;break;}
    }
    if(!matched){log::error("vfg","CUDA/D3D12 adapter LUID mismatch");return false;}
    int major=0,minor=0;
    if(!p.cu(p.cuDeviceGetAttributeFn(&major,CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR,p.device),"compute major")||
       !p.cu(p.cuDeviceGetAttributeFn(&minor,CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR,p.device),"compute minor"))return false;
    if(VfgAmpereCompat::restoreUncertain()){log::error("vfg","VFG import restoration uncertain; restart before using VFG");return false;}
    const bool ampere=vfgAmpereArchitecture(major,minor);
    if(!ampere&&!vfgNativeArchitecture(major,minor)){log::error("vfg",std::format("Windows VFG requires SM86 (experimental), Ada or Blackwell; compute={}.{}",major,minor));return false;}
    if(!p.cu(p.cuDevicePrimaryCtxRetainFn(&p.cudaContext,p.device),"cuDevicePrimaryCtxRetain"))return false;p.retained=true;
    Impl::Current current(p);if(!current.active)return false;
    if(!p.cu(p.cuStreamCreateFn(&p.stream,CU_STREAM_NON_BLOCKING),"cuStreamCreate"))return false;
    if(p.profileGpu)for(auto& event:p.events)if(!p.cu(p.cuEventCreateFn(&event,CU_EVENT_DEFAULT),"cuEventCreate profile"))return false;
    const fs::path runtime=runtimeDirectory(root);
    // VFG consumes our encoded shared CUDA buffers directly. Create/Init wrap
    // these pixels without NvCVImage_Transfer or other NPP conversion effects.
    // Keep the original core/plugin/CUDA bytes; unrelated SDK image-processing
    // DLLs are not dependencies of this path (native 8/10-bit tests cover it).
    const std::array<const wchar_t*,5> dependencies={L"cudart64_12.dll",L"NVCVImage.dll",L"nvngxruntime.dll",L"NVVideoEffects.dll",L"nvVFXVideoFrameGeneration.dll"};
    HMODULE core=nullptr,image=nullptr,vfg=nullptr;
    for(auto name:dependencies){auto dll=load(runtime/name);if(!dll)return false;p.libraries.push_back(dll);
        if(std::wstring_view(name)==L"NVVideoEffects.dll")core=dll;if(std::wstring_view(name)==L"NVCVImage.dll")image=dll;
        if(std::wstring_view(name)==L"nvVFXVideoFrameGeneration.dll")vfg=dll;}
    if(ampere){
        std::string why;
        if(!p.ampereCompat.install(vfg,driver,p.device,why)){log::error("vfg-ampere",why);return false;}
    }
    log::info("vfg",std::format("compatibility={} compute={}.{}",ampere?"SM86-experimental":"native-no-patches",major,minor));
#define BIND_VFX(member,name) if(!bind(core,name,p.member))return false
    BIND_VFX(create,"NvVFX_CreateEffect");BIND_VFX(destroy,"NvVFX_DestroyEffect");BIND_VFX(setU32,"NvVFX_SetU32");BIND_VFX(setImage,"NvVFX_SetImage");
    // Package 16, item 5: optional (explicit Timestep mode); absent, that fallback step is skipped.
    p.setF32=reinterpret_cast<decltype(p.setF32)>(GetProcAddress(core,"NvVFX_SetF32"));p.aloneLadder=PushVfgAloneLadder(p.setF32!=nullptr);
    BIND_VFX(setStream,"NvVFX_SetCudaStream");BIND_VFX(loadEffect,"NvVFX_Load");BIND_VFX(run,"NvVFX_Run");BIND_VFX(getVersion,"NvVFX_GetVersion");
#undef BIND_VFX
#define BIND_IMAGE(member,name) if(!bind(image,name,p.member))return false
    BIND_IMAGE(imageCreate,"NvCVImage_Create");BIND_IMAGE(imageDealloc,"NvCVImage_Dealloc");BIND_IMAGE(imageDestroy,"NvCVImage_Destroy");
    BIND_IMAGE(imageInit,"NvCVImage_Init");BIND_IMAGE(fromD3D,"NvCVImage_FromD3DFormat");BIND_IMAGE(errorString,"NvCV_GetErrorStringFromCode");
#undef BIND_IMAGE
    unsigned version=0;if(!p.cv(p.getVersion(&version),"NvVFX_GetVersion"))return false;
    log::info("vfg",std::format("SDK version=0x{:08X} LUID={} compute={}.{} size={}x{} multiplier={} quality={} models={}{} shotChange={} async=1",
        version,context.adapter().luidString,major,minor,width,height,multiplier,quality,p.effects[0].mode,
        p.mixed?std::format("+{} (middle subframe {} / others {})",p.effects[1].mode,p.effects[0].mode,p.effects[1].mode):std::string(),
        p.gpuShotChange?"gpu-pair-test":"sdk-automatic"));
    D3D12_RESOURCE_DESC texture{};texture.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;texture.Width=width;texture.Height=height;texture.DepthOrArraySize=1;texture.MipLevels=1;texture.Format=format;texture.SampleDesc.Count=1;
    UINT rows=0;uint64_t rowBytes=0,total=0;context.device()->GetCopyableFootprints(&texture,0,1,0,&p.footprint,&rows,&rowBytes,&total);
    p.bytes=uint64_t(p.footprint.Footprint.RowPitch)*height;
    int pixelFormat=0,componentType=0;unsigned char layout=0;
    if(format==DXGI_FORMAT_R10G10B10A2_UNORM){
        // SDK 1.3's older FromD3DFormat helper rejects this DXGI format. The
        // packed NvCV API uses the appended RGB10A2=13 and P32=11 (interleaved).
        // NvCVImage_Create/Init and Load admit this pair; the GPU identity test
        // additionally verifies the actual R10/G10/B10/A2 bit layout.
        pixelFormat=13;componentType=11;layout=0;
    }else if(!p.cv(p.fromD3D(format,&pixelFormat,&componentType,&layout),"NvCVImage_FromD3DFormat"))return false;
    log::info("vfg",std::format("encoded format={} NvCV pixel={} component={} layout={} pitch={} sharedBytes={}",unsigned(format),pixelFormat,componentType,layout,p.footprint.Footprint.RowPitch,p.bytes*(2+2*(multiplier-1))));
    p.nvPixelFormat=pixelFormat;p.nvComponentType=componentType;p.nvLayout=layout;p.alignedFailed=false;
    for(auto& buffer:p.inputs)if(!p.makeBuffer(buffer,pixelFormat,componentType,layout))return false;
    for(unsigned i=0;i<2*(multiplier-1);++i)if(!p.makeBuffer(p.outputs[i],pixelFormat,componentType,layout))return false;
    // Stream "s13-turn": the aligned second input, only when asked for. Not having it costs nothing else: the graph
    // then never asks for an aligned pair (alignedBuffer() is null).
    if(alignedInput){
        if(p.makeBuffer(p.alignedInput,pixelFormat,componentType,layout,true))log::info("vfg",std::format("aligned input buffer created (turn assist): {} bytes, shared with CUDA, UAV-capable",p.bytes));
        else{p.releaseBuffer(p.alignedInput);log::warn("vfg","aligned input buffer could not be created or shared with CUDA: turn assist stays off for this run");}
    }
    if(!hr(context.device()->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&p.producer)),"CreateFence producer")||
       !hr(context.device()->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&p.completion)),"CreateFence completion")||
       !p.importFence(p.producer.Get(),p.inputSemaphore)||!p.importFence(p.completion.Get(),p.outputSemaphore))return false;
    // With the GPU pair test the SDK's own detection is off: it made every
    // NvVFX_Run wait on the GPU (measured 2026-10-11: host 3.5 ms -> 0.13 ms per
    // 4K Run) and repeated per subframe (+0.2 ms GPU each).
    const unsigned automaticShotChange=p.gpuShotChange?0u:1u;
    const auto createEffect=[&](Impl::Effect& e,const char* loadName){
        if(!p.cv(p.create("VideoFrameGeneration",&e.handle),"NvVFX_CreateEffect")||
           !p.cv(p.setStream(e.handle,"CudaStream",p.stream),"SetCudaStream")||
           !p.cv(p.setU32(e.handle,"InputWidth",width),"InputWidth")||!p.cv(p.setU32(e.handle,"InputHeight",height),"InputHeight")||
           !p.cv(p.setU32(e.handle,"Mode",e.mode),"Mode")||!p.cv(p.setU32(e.handle,"AutomaticShotChangeDetectionEnabled",automaticShotChange),"AutomaticShotChangeDetectionEnabled")||
           !p.cv(p.setImage(e.handle,"SrcImage0",p.inputs[0].image),"initial previous")||!p.cv(p.setImage(e.handle,"SrcImage1",p.inputs[1].image),"initial current")||
           !p.cv(p.loadEffect(e.handle),loadName)||!p.cv(p.setImage(e.handle,"DstImage0",p.outputs[0].image),"initial output")||
           !p.cv(p.setU32(e.handle,"FrameMultiplier",multiplier),"initial multiplier"))return false;
        e.boundMultiplier=multiplier;return true;
    };
    for(unsigned i=0;i<(p.mixed?2u:1u);++i)if(!createEffect(p.effects[i],i?"NvVFX_Load second model":"NvVFX_Load"))return false;
    // Live 2X: the next faster model, for the pairs the engine picks (LivePresentationTiming.h).
    // Without it the chosen model runs every pair, so a failure here costs nothing else.
    // It takes about 1.9 GB at 4K, as much again as the chosen model, which D3D's usage
    // may not count (RTX 5070, 2026-11-01), so 4.3 GB of the budget must be free.
    uint64_t memoryBudget=0,memoryUsage=0;
    const bool fastFits=context.videoMemoryInfo(memoryBudget,memoryUsage)&&memoryBudget>memoryUsage+(uint64_t(4300)<<20);
    if(fastFallback&&!p.mixed&&quality>0&&!fastFits)log::info("vfg",std::format("fast model not loaded: budgetMB={} usageMB={}",memoryBudget>>20,memoryUsage>>20));
    if(fastFallback&&!p.mixed&&quality>0&&fastFits){
        auto& e=p.effects[1];e.mode=quality-1;
        const auto start=std::chrono::steady_clock::now();
        if(createEffect(e,"NvVFX_Load fast model"))log::info("vfg",std::format("fast model mode={} loadMs={:.0f}",e.mode,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()));
        else{
            if(e.handle){p.destroy(e.handle);e.handle=nullptr;}
            log::warn("vfg","fast model unavailable; the chosen model runs every pair");
        }
    }
    p.cutCountWanted=alignedInput;
    if(p.gpuShotChange&&!p.createShotChangeTest())return false;
    p.asynchronous=asynchronousSubmission;
    if(p.asynchronous){
        try{p.worker=std::thread([&p]{p.work();});}
        catch(...){log::error("vfg","VFG worker creation failed");return false;}
    }
    log::info("vfg",std::format("SDK submission={} capacity={} (CUDA work remains serial)",p.asynchronous?"bounded worker":"graph owner",kOutputs));
    p.ready=true;log::info("vfg","native VFG initialized; GPU-only D3D12 buffer/fence bridge");return true;
#else
    (void)context;(void)root;(void)width;(void)height;(void)format;(void)multiplier;(void)quality;(void)asynchronousSubmission;(void)fastFallback;
    log::error("vfg","VFG unavailable: configure VEYRA_CUDA_DRIVER_INCLUDE_DIR");return false;
#endif
}
bool VfgBackend::created()const{
    if(test_)return test_->created();   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return impl_->ready;
#else
    return false;
#endif
}
bool VfgBackend::capture(ID3D12GraphicsCommandList* list,ID3D12Resource* texture,unsigned parity,bool comparePrevious,unsigned sceneFlags,PassMark mark){
    if(test_)return test_->capture(list,texture,parity,comparePrevious,sceneFlags,mark);   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    auto& p=*impl_;if(!p.ready||p.failed.load()||!list||!texture||parity>1)return false;
    const auto desc=texture->GetDesc();if(desc.Width!=p.width||desc.Height!=p.height||desc.Format!=p.format)return false;
    auto* buffer=p.inputs[parity].resource.Get();
    D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;barrier.Transition={buffer,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1,&barrier);
    D3D12_TEXTURE_COPY_LOCATION src{};src.pResource=texture;src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION dst{};dst.pResource=buffer;dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;dst.PlacedFootprint=p.footprint;
    list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    if(p.gpuShotChange){mark(list,false);p.recordShotChangeTest(list,parity,comparePrevious,sceneFlags);mark(list,true);}
    else{std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);list->ResourceBarrier(1,&barrier);}
    ++p.inputRevision;return true;
#else
    (void)list;(void)texture;(void)parity;(void)comparePrevious;(void)sceneFlags;(void)mark;return false;
#endif
}
bool VfgBackend::fastReady()const{
    if(test_)return false;   // TEST ONLY: one model
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return impl_->ready&&impl_->effects[1].handle;
#else
    return false;
#endif
}
bool VfgBackend::generate(unsigned parity,unsigned sub,unsigned multiplier,bool reset,bool fast,bool alone,bool aligned){
    if(test_)return test_->generate(parity,sub,multiplier,reset,fast,alone,aligned);   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    auto& p=*impl_;if(!p.ready||p.failed.load()||parity>1||multiplier<2||multiplier>p.maxMultiplier||sub<1||sub>=multiplier)return false;
    return p.handoff(parity,sub,multiplier,reset,fast,alone,aligned);
#else
    (void)parity;(void)sub;(void)multiplier;(void)reset;(void)fast;(void)alone;(void)aligned;return false;
#endif
}
void VfgBackend::resetAloneLadder(){
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    impl_->resetLadder.store(true);
    impl_->aloneNow.store(static_cast<std::uint8_t>(PushVfgAloneMode::Direct));
#endif
}
PushVfgAloneMode VfgBackend::aloneMode() const{
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return static_cast<PushVfgAloneMode>(impl_->aloneNow.load());
#else
    return PushVfgAloneMode::Refused;
#endif
}
bool VfgBackend::takePredictRefused(){
    if(test_)return test_->takePredictRefused();   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return impl_->predictRefused.exchange(false);
#else
    return false;
#endif
}
VfgBackend::SubmissionState VfgBackend::submissionState(unsigned slot)const{
    if(test_)return test_->submissionState(slot);   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return slot<kOutputs?impl_->states[slot].load():SubmissionState::Failed;
#else
    (void)slot;return SubmissionState::Failed;
#endif
}
bool VfgBackend::copyOutput(ID3D12GraphicsCommandList* list,ID3D12Resource* texture,unsigned slot,VfgOutputWriter* writer,ID3D12Resource* source){
    if(test_)return test_->copyOutput(list,texture,slot,writer,source);   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    auto& p=*impl_;if(!p.ready||!list||!texture||slot>=2*(p.maxMultiplier-1))return false;
    const auto desc=texture->GetDesc();if(desc.Width!=p.width||desc.Height!=p.height||desc.Format!=p.format)return false;
    auto* buffer=source?source:p.outputs[slot].resource.Get();
    D3D12_TEXTURE_COPY_LOCATION src{};src.pResource=buffer;src.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;src.PlacedFootprint=p.footprint;
    D3D12_TEXTURE_COPY_LOCATION dst{};dst.pResource=texture;dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    if(!p.gpuShotChange){
        // The SDK's own detection (a test switch): a writer is never used with it (the graph does not offer one).
        D3D12_RESOURCE_BARRIER barrier{};transition(barrier,buffer,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1,&barrier);
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);list->ResourceBarrier(1,&barrier);return !writer;   // review 1 M1: never ignored
    }
    // On a cut every subframe of the pair shows the current input B, as the
    // SDK's own detection did. The GPU picks the copy source by predication on
    // the pair test result: no readback, no CPU wait, no extra pass.
    auto* current=p.inputs[slot%2].resource.Get();
    // With a writer both buffers are also read by its compute pass (read states combine).
    const D3D12_RESOURCE_STATES readState=writer?D3D12_RESOURCE_STATE_COPY_SOURCE|D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE:D3D12_RESOURCE_STATE_COPY_SOURCE;
    std::array<D3D12_RESOURCE_BARRIER,3> barriers{};UINT count=2;
    transition(barriers[0],buffer,D3D12_RESOURCE_STATE_COMMON,readState);
    transition(barriers[1],current,D3D12_RESOURCE_STATE_COMMON,readState);
    if(p.cutState!=D3D12_RESOURCE_STATE_PREDICATION){
        transition(barriers[2],p.cutResults.Get(),p.cutState,D3D12_RESOURCE_STATE_PREDICATION);count=3;p.cutState=D3D12_RESOURCE_STATE_PREDICATION;
    }
    list->ResourceBarrier(count,barriers.data());
    const UINT64 flag=(slot%2)*8;
    list->SetPredication(p.cutResults.Get(),flag,D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);   // skipped on a cut
    list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    // Stream "s13-turn": the writer's pass after the plain copy. It is predicated on its own flag (the pair is
    // assisted), so an unassisted pair keeps the copy; on a cut the copy of B below overwrites whatever it wrote.
    // Review 1 M1: a refused put-back would leave an aligned-space frame: fail frame generation loudly instead.
    const bool written=!writer||writer->write(list,texture,slot,buffer,current);
    src.pResource=current;
    list->SetPredication(p.cutResults.Get(),flag,D3D12_PREDICATION_OP_EQUAL_ZERO);       // skipped unless a cut
    list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    list->SetPredication(nullptr,0,D3D12_PREDICATION_OP_EQUAL_ZERO);
    transition(barriers[0],buffer,readState,D3D12_RESOURCE_STATE_COMMON);
    transition(barriers[1],current,readState,D3D12_RESOURCE_STATE_COMMON);
    list->ResourceBarrier(2,barriers.data());return written;
#else
    (void)list;(void)texture;(void)slot;(void)writer;(void)source;return false;
#endif
}
ID3D12Resource* VfgBackend::outputBuffer(unsigned slot)const{
    if(test_)return test_->outputBuffer(slot);   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return impl_->ready&&slot<2*(impl_->maxMultiplier-1)?impl_->outputs[slot].resource.Get():nullptr;
#else
    (void)slot;return nullptr;
#endif
}
bool VfgBackend::ensureAlignedInput(){
    if(test_)return test_->ensureAlignedInput();   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    auto& p=*impl_;
    if(!p.ready)return false;
    if(p.alignedInput.resource)return true;
    if(p.alignedFailed)return false;
    // No pair has asked for an aligned input yet: the worker reads alignedInput only for a job that asks for it, queued
    // (under jobsMutex) after this returns. CUDA's driver API is thread-safe; the context is pushed here as in initialize.
    Impl::Current current(p);if(!current.active)return false;
    if(p.makeBuffer(p.alignedInput,p.nvPixelFormat,p.nvComponentType,p.nvLayout,true)){
        // The cut count's read-back, as initialize makes it with Turn assist on (evidence: its first 10-s window may count
        // the cuts since the start).
        if(p.gpuShotChange&&!p.cutReadback)p.makeCutReadback();
        log::info("vfg",std::format("aligned input buffer created while running (turn assist switched on): {} bytes, shared with CUDA, UAV-capable",p.bytes));
        return true;
    }
    p.releaseBuffer(p.alignedInput);p.alignedFailed=true;
    log::warn("vfg","aligned input buffer could not be created or shared with CUDA: turn assist stays off with this graph");
    return false;
#else
    return false;
#endif
}
bool VfgBackend::prepareAlignedInput(){
    if(test_)return test_->prepareAlignedInput();   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    auto& p=*impl_;
    if(!p.ready||p.alignedPending.resource)return p.alignedPending.resource!=nullptr;
    // Only the pending buffer and read-back are written here (the engine thread reads neither until adoptAlignedInput, after
    // this thread's work was handed over by its future). CUDA's driver API is thread-safe; the context is pushed here.
    Impl::Current current(p);if(!current.active)return false;
    if(!p.makeBuffer(p.alignedPending,p.nvPixelFormat,p.nvComponentType,p.nvLayout,true)){p.releaseBuffer(p.alignedPending);return false;}
    if(p.gpuShotChange)p.makeCutReadbackInto(p.cutReadbackPending,p.cutCountsPending);
    return true;
#else
    return false;
#endif
}
bool VfgBackend::adoptAlignedInput(){
    if(test_)return test_->adoptAlignedInput();   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    auto& p=*impl_;
    if(!p.ready)return false;
    if(p.alignedInput.resource)return true;
    if(!p.alignedPending.resource)return false;
    std::swap(p.alignedInput,p.alignedPending);   // the worker reads it only for a pair queued after this
    if(!p.cutReadback&&p.cutReadbackPending){p.cutReadback=std::move(p.cutReadbackPending);p.cutCounts=p.cutCountsPending;}
    p.cutReadbackPending.Reset();p.cutCountsPending=nullptr;
    log::info("vfg",std::format("aligned input buffer taken (made beside the engine when turn assist was switched on): {} bytes, shared with CUDA, UAV-capable",p.bytes));
    return true;
#else
    return false;
#endif
}
ID3D12Resource* VfgBackend::alignedBuffer()const{
    if(test_)return test_->alignedBuffer();   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return impl_->ready?impl_->alignedInput.resource.Get():nullptr;
#else
    return nullptr;
#endif
}
bool VfgBackend::gpuShotChange()const{
    if(test_)return test_->shotChangeResults()!=nullptr;   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return impl_->ready&&impl_->gpuShotChange;
#else
    return false;
#endif
}
uint64_t VfgBackend::gpuShotChangeCuts()const{
    if(test_)return test_->gpuShotChangeCuts();   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    const auto* counts=impl_->cutCounts;if(!counts)return 0;
    // Four slots written in turn by the GPU; the count only grows, so the largest is the newest finished copy.
    return std::max(std::max(counts[0],counts[1]),std::max(counts[2],counts[3]));
#else
    return 0;
#endif
}
bool VfgBackend::copyInput(ID3D12GraphicsCommandList* list,ID3D12Resource* texture,unsigned parity,bool onlyOnCut){
    if(test_)return test_->copyInput(list,texture,parity,onlyOnCut);   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    auto& p=*impl_;if(!p.ready||!list||!texture||parity>=2)return false;
    const auto desc=texture->GetDesc();if(desc.Width!=p.width||desc.Height!=p.height||desc.Format!=p.format)return false;
    if(onlyOnCut&&!p.gpuShotChange)return true;   // the SDK's own detection: no GPU result to predicate on
    auto* current=p.inputs[parity].resource.Get();
    D3D12_TEXTURE_COPY_LOCATION src{};src.pResource=current;src.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;src.PlacedFootprint=p.footprint;
    D3D12_TEXTURE_COPY_LOCATION dst{};dst.pResource=texture;dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    // B's buffer is read here without an explicit barrier: earlier in the same list the predicted-frame pass read it as
    // a root SRV, which promoted it from COMMON to a read state; an explicit COMMON -> COPY_SOURCE barrier would name
    // the wrong state (review 2). Buffers promote implicitly to COPY_SOURCE and read states accumulate.
    if(onlyOnCut&&p.cutState!=D3D12_RESOURCE_STATE_PREDICATION){
        D3D12_RESOURCE_BARRIER barrier{};transition(barrier,p.cutResults.Get(),p.cutState,D3D12_RESOURCE_STATE_PREDICATION);
        list->ResourceBarrier(1,&barrier);p.cutState=D3D12_RESOURCE_STATE_PREDICATION;
    }
    if(onlyOnCut)list->SetPredication(p.cutResults.Get(),UINT64(parity)*8,D3D12_PREDICATION_OP_EQUAL_ZERO);   // skipped unless a cut
    list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    if(onlyOnCut)list->SetPredication(nullptr,0,D3D12_PREDICATION_OP_EQUAL_ZERO);
    return true;
#else
    (void)list;(void)texture;(void)parity;(void)onlyOnCut;return false;
#endif
}
ID3D12Resource* VfgBackend::inputBuffer(unsigned parity)const{
    if(test_)return test_->inputBuffer(parity);   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return impl_->ready&&parity<2?impl_->inputs[parity].resource.Get():nullptr;
#else
    (void)parity;return nullptr;
#endif
}
uint32_t VfgBackend::inputRowPitch()const{
    if(test_)return test_->inputRowPitch();   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return impl_->ready?impl_->footprint.Footprint.RowPitch:0;
#else
    return 0;
#endif
}
ID3D12Resource* VfgBackend::shotChangeResultsForTest()const{
    if(test_)return test_->shotChangeResults();   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    return impl_->gpuShotChange?impl_->cutResults.Get():nullptr;
#else
    return nullptr;
#endif
}
void VfgBackend::shutdown(){
    if(test_){test_->shutdown();test_.reset();}   // TEST ONLY
#ifdef VEYRA_HAVE_CUDA_DRIVER_HEADERS
    auto& p=*impl_;p.ready=false;p.stopWorker();
    if(p.cudaContext&&p.cuCtxPushCurrentFn&&p.cuCtxPopCurrentFn){
        Impl::Current current(p);
        if(current.active){
            // This is teardown, not per-frame synchronization. The graph owner
            // drains its direct queue before destroying shared staging buffers.
            if(p.stream)p.cu(p.cuStreamSynchronizeFn(p.stream),"teardown cuStreamSynchronize");
            for(auto& e:p.effects)if(e.handle){p.destroy(e.handle);e.handle=nullptr;log::info("vfg","NvVFX_DestroyEffect completed (void API)");}
            for(auto& b:p.outputs)p.releaseBuffer(b);for(auto& b:p.inputs)p.releaseBuffer(b);p.releaseBuffer(p.alignedInput);p.releaseBuffer(p.alignedPending);
            for(auto event:p.events)if(event)p.cu(p.cuEventDestroyFn(event),"cuEventDestroy profile");
            if(p.outputSemaphore)p.cu(p.cuDestroyExternalSemaphoreFn(p.outputSemaphore),"destroy output semaphore");
            if(p.inputSemaphore)p.cu(p.cuDestroyExternalSemaphoreFn(p.inputSemaphore),"destroy input semaphore");
            if(p.stream)p.cu(p.cuStreamDestroyFn(p.stream),"cuStreamDestroy");
        }
    }
    if(p.retained)p.cu(p.cuDevicePrimaryCtxReleaseFn(p.device),"cuDevicePrimaryCtxRelease");
    if(!p.ampereCompat.reset())log::error("vfg-ampere","cannot prove restoration; compatibility modules retained until process exit");
    p.producer.Reset();p.completion.Reset();
    for(auto i=p.libraries.rbegin();i!=p.libraries.rend();++i)FreeLibrary(*i);
    impl_=std::make_unique<Impl>();
#endif
}
}
